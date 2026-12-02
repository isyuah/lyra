import std.sync.{Mutex, withLock}
import std.task.{ResourceScope, withResources}
import std.time.{Clock}

/// Zero idle or lifetime limits disable the respective timeout.
pub struct PoolOptions(
    /// Maximum number of physical connections, including opening and borrowed connections.
    pub val capacity: Int = 8,
    /// Maximum idle time in milliseconds before the pool reclaims a connection.
    pub val idleMs: Int = 60000,
    /// Maximum lifetime in milliseconds. In-use connections retire when returned.
    pub val lifetimeMs: Int = 0,
)

/// A consistent snapshot of connections and pending requests in a SQL pool.
pub struct PoolStats(
    /// Configured maximum physical connection count.
    pub val capacity: Int,
    /// Connections and reserved slots, including opening or closing handles.
    pub val reserved: Int,
    /// Physical connections currently available for another checkout.
    pub val idle: Int,
    /// Checkout requests currently in the queue.
    pub val waiting: Int,
    /// Whether pool shutdown has begun and new checkouts are rejected.
    pub val closing: Bool,
)

class Entry {
    val native: dyn DriverConnection
    val openedAt: Int = Clock.monotonicMs()
    var idleAt: Int = Clock.monotonicMs()
    val cache: Mutex = Mutex()
    val operations: Gate = Gate()
    val statements: List<PreparedBinding> = []
    init(native: dyn DriverConnection) { this.native = native }

    // Cached statements may retire while a different checkout uses the same connection.
    async fn run<T>(work: () -> Task<T>): T {
        val permit = Permit(operations)
        defer permit.finish()
        while let Some(signal) = operations.enterWhenIdle(permit) { val _ = await signal.receive() }
        await work()
    }

    async fn close(): Unit {
        val snapshot = withLock(cache) { FrozenList(statements) }
        await withResources<Unit>(async (scope: ResourceScope): Unit => {
            val _ = scope.adopt(this, (entry: Entry) => { entry.run(() => { entry.native.close() }) })
            for binding in snapshot { val _ = scope.adopt(binding, (value: PreparedBinding) => { value.retire() }) }
        })
    }
}

class Checkout {
    val database: Database
    val acquired: Acquisition<dyn DriverConnection> = Acquisition<dyn DriverConnection>()
    var reserved: Bool = false
    var moved: Bool = false
    var entry: Entry? = None
    init(database: Database) { this.database = database }

    async fn abort(): Unit {
        if moved { return }
        database.removeWaiter(this)
        if !reserved { return }
        defer database.released()
        if let Some(value) = entry { await value.close() }
        else if let Some(value) = acquired.take() { await value.close() }
    }
}

enum BorrowPlan { New, Reuse, Wait(Channel<Unit>), Closed }
enum SweepPlan { Removed, Wait(Channel<Unit>, Int), Done }

class Disposal {
    val database: Database
    var entry: Entry? = None
    init(database: Database) { this.database = database }

    async fn finish(): Unit {
        if let Some(value) = entry {
            defer database.released()
            await value.close()
        }
    }
}

/// A SQL connection pool. `withDatabase` owns its maintenance and shutdown.
pub class Database {
    val driver: dyn Driver
    val options: PoolOptions
    val mutex: Mutex = Mutex()
    val pulse: Pulse = Pulse()
    val idle: List<Entry> = []
    val waiting: List<Checkout> = []
    var active: Int = 0
    var closing: Bool = false

    init(driver: dyn Driver, options: PoolOptions) { this.driver = driver; this.options = options }

    /// Read pool usage under the same lock used for checkout and cleanup.
    pub fn stats(): PoolStats {
        withLock(mutex) { PoolStats(options.capacity, active, idle.size, waiting.size, closing) }
    }

    fn removeWaiter(ticket: Checkout): Unit {
        withLock(mutex) {
            for index in 0..<waiting.size {
                if waiting[index] == ticket {
                    val _ = waiting.removeAt(index)
                    if index == 0 { pulse.announce() }
                    break
                }
            }
        }
    }

    fn released(): Unit {
        withLock(mutex) { active -= 1; pulse.announce() }
    }

    fn beginBorrow(ticket: Checkout): Unit { withLock(mutex) { waiting.add(ticket) } }

    fn planBorrow(ticket: Checkout): BorrowPlan {
        withLock(mutex) {
            if closing { return BorrowPlan.Closed }
            if waiting[0] != ticket { return BorrowPlan.Wait(pulse.wait) }
            val now = Clock.monotonicMs()
            var cursor = 0
            while cursor < idle.size {
                if delay(idle[cursor], now) != 0 {
                    ticket.entry = Some(idle.removeAt(cursor))
                    ticket.reserved = true
                    val _ = waiting.removeAt(0)
                    pulse.announce()
                    return BorrowPlan.Reuse
                }
                cursor += 1
            }
            if active == options.capacity { return BorrowPlan.Wait(pulse.wait) }
            val _ = waiting.removeAt(0)
            active += 1
            ticket.reserved = true
            pulse.announce()
            BorrowPlan.New
        }
    }

    fn delay(entry: Entry, now: Int): Int {
        val idleDelay = if options.idleMs == 0 { -1 } else { options.idleMs - (now - entry.idleAt) }
        val lifeDelay = if options.lifetimeMs == 0 { -1 } else { options.lifetimeMs - (now - entry.openedAt) }
        if (options.idleMs > 0 && idleDelay <= 0) || (options.lifetimeMs > 0 && lifeDelay <= 0) { return 0 }
        if idleDelay < 0 || (lifeDelay >= 0 && lifeDelay < idleDelay) { lifeDelay } else { idleDelay }
    }

    fn planSweep(disposal: Disposal, closing: Bool): SweepPlan {
        withLock(mutex) {
            if this.closing && !closing { return SweepPlan.Done }
            val now = Clock.monotonicMs()
            var earliest = -1
            for index in 0..<idle.size {
                val remaining = delay(idle[index], now)
                if closing || remaining == 0 {
                    disposal.entry = Some(idle.removeAt(index))
                    return SweepPlan.Removed
                }
                if remaining >= 0 && (earliest < 0 || remaining < earliest) { earliest = remaining }
            }
            if closing && active == 0 { SweepPlan.Done } else { SweepPlan.Wait(pulse.wait, earliest) }
        }
    }

    async fn sweep(closing: Bool): Unit {
        var failure: Exception? = None
        while true {
            val plan = try {
                await withResources<SweepPlan>(async (scope: ResourceScope): SweepPlan => {
                    val disposal = scope.adopt(Disposal(this), (value: Disposal) => { value.finish() })
                    planSweep(disposal, closing)
                })
            } catch error: Exception {
                if !closing { throw error }
                if failure == None { failure = Some(error) }
                SweepPlan.Removed
            }
            match plan {
                Done => {
                    if let Some(error) = failure { throw error }
                    return
                },
                Removed => {},
                Wait(signal, milliseconds) => {
                    if milliseconds < 0 { val _ = await signal.receive() }
                    else { await select { signal.receive() => {}, sleepMs(milliseconds) => {} }; }
                },
            }
        }
    }

    async fn restore(entry: Entry, reusable: Bool): Unit {
        await withResources<Unit>(async (scope: ResourceScope): Unit => {
            val disposal = scope.adopt(Disposal(this), (value: Disposal) => { value.finish() })
            disposal.entry = Some(entry)
            if !reusable { return }
            if let Err(error) = await entry.run(() => { entry.native.reset() }) { throw Exception(error.message()) }
            withLock(mutex) {
                val now = Clock.monotonicMs()
                entry.idleAt = now
                if !closing && delay(entry, now) != 0 {
                    idle.add(entry)
                    disposal.entry = None
                    pulse.announce()
                }
                {}
            };
        })
    }

    /// Borrow a connection for a series of operations on the same SQL session.
    pub async fn connection(owner: ResourceScope): Result<Connection, SqlError> {
        await withResources<Result<Connection, SqlError>>(async (scope: ResourceScope): Result<Connection, SqlError> => {
            val ticket = scope.adopt(Checkout(this), (value: Checkout) => { value.abort() })
            beginBorrow(ticket)
            var plan = planBorrow(ticket)
            while let Wait(signal) = plan {
                val _ = await signal.receive()
                plan = planBorrow(ticket)
            }
            if let Closed = plan { return Err(closed("database.connection")) }
            if let New = plan {
                (await driver.connect(ticket.acquired))?
                ticket.entry = Some(Entry(ticket.acquired.take().unwrap()))
            }
            val entry = ticket.entry.unwrap()
            val session = Session(entry, (reusable: Bool) => { restore(entry, reusable) })
            val _ = owner.adopt(session, (value: Session) => { value.close() })
            ticket.moved = true
            Ok(Connection(session))
        })
    }

    async fn executeOnce(query: Query): Result<ExecResult, SqlError> {
        await withResources<Result<ExecResult, SqlError>>(async (scope: ResourceScope): Result<ExecResult, SqlError> => {
            val connection = await this.connection(scope)?
            await connection.execute(query)
        })
    }

    /// Execute with an implicit checkout. Retry once if the driver confirms the command was never sent.
    pub async fn execute(query: Query): Result<ExecResult, SqlError> {
        val result = await executeOnce(query)
        if let Err(error) = result {
            if error.disposition == ConnectionDisposition.NotSent { return await executeOnce(query) }
        }
        result
    }

    async fn queryOnce(scope: ResourceScope, query: Query): Result<Rows, SqlError> {
        val connection = await this.connection(scope)?
        await connection.session.query(scope, query, giveBack: true)
    }

    /// Open a cursor whose implicit checkout ends on EOF, close or scope exit.
    pub async fn query(scope: ResourceScope, query: Query): Result<Rows, SqlError> {
        val result = await queryOnce(scope, query)
        if let Err(error) = result {
            if error.disposition == ConnectionDisposition.NotSent { return await queryOnce(scope, query) }
        }
        result
    }

    async fn describeOnce(text: String): Result<QueryDescription, SqlError> {
        await withResources<Result<QueryDescription, SqlError>>(async (scope: ResourceScope): Result<QueryDescription, SqlError> => {
            val connection = await this.connection(scope)?
            await connection.describe(text)
        })
    }

    /// Describe a statement with an implicit checkout. Retry once on `NotSent`.
    pub async fn describe(text: String): Result<QueryDescription, SqlError> {
        val result = await describeOnce(text)
        if let Err(error) = result {
            if error.disposition == ConnectionDisposition.NotSent { return await describeOnce(text) }
        }
        result
    }

    /// Prepare on demand on each physical connection used by this logical statement.
    pub fn prepare(scope: ResourceScope, text: String): PoolStatement {
        scope.adopt(PoolStatement(this, text), (value: PoolStatement) => { value.close() })
    }

    /// Borrow a single connection for the full transaction and release it after cleanup.
    pub async fn transaction<T>(body: (Transaction) -> Task<Result<T, SqlError>>,
        receipt: TransactionReceipt = TransactionReceipt(), options: TransactionOptions = TransactionOptions()): Result<T, SqlError> {
        await withResources<Result<T, SqlError>>(async (scope: ResourceScope): Result<T, SqlError> => {
            val connection = await this.connection(scope)?
            await connection.transaction(body, receipt, options)
        })
    }

    /// End waiters and close all connections after borrowers finish using them.
    pub async fn close(): Unit {
        await withResources<Unit>(async (scope: ResourceScope): Unit => {
            val _ = scope.adopt(this, (value: Database) => { value.drain() })
        })
    }

    async fn drain(): Unit {
        withLock(mutex) { closing = true; pulse.announce() }
        await sweep(true)
    }
}

/// Run a callback with a pool and await connection cleanup when the callback's scope ends.
pub async fn withDatabase<T>(driver: dyn Driver, body: (Database) -> Task<Result<T, SqlError>>,
    options: PoolOptions = PoolOptions()): Result<T, SqlError> {
    if options.capacity < 1 || options.idleMs < 0 || options.lifetimeMs < 0 {
        return Err(SqlError(SqlErrorKind.Invalid, "database.open", "invalid pool capacity or lifetime"))
    }
    await withResources<Result<T, SqlError>>(async (scope: ResourceScope): Result<T, SqlError> => {
        val database = scope.adopt(Database(driver, options), (value: Database) => { value.close() })
        taskGroup {
            val maintenance = spawn database.sweep(false)
            val result = await body(database)
            maintenance.cancel()
            result
        }
    })
}
