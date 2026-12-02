import std.sync.{Mutex, withLock}
import std.task.{ResourceScope, withResources}

/// Common query and execution interface for pools, connections and transactions.
pub trait Executor {
    /// Execute a command with separately bound parameters.
    async fn execute(query: Query): Result<ExecResult, SqlError>
    /// Open a cursor owned by `scope` and bounded by the lifetime of this executor.
    async fn query(scope: ResourceScope, query: Query): Result<Rows, SqlError>
    /// Inspect one statement's bind slots and result columns without executing it.
    async fn describe(text: String): Result<QueryDescription, SqlError> {
        Err(SqlError(SqlErrorKind.Unsupported, "describe", "query description unsupported by executor"))
    }
}

/// Call `read` with a streaming cursor and await its cleanup before returning.
pub async fn withRows<T>(executor: dyn Executor, query: Query, read: (Rows) -> Task<Result<T, SqlError>>): Result<T, SqlError> {
    await withResources<Result<T, SqlError>>(async (scope: ResourceScope): Result<T, SqlError> => {
        val rows = await executor.query(scope, query)?
        await read(rows)
    })
}

class Pulse {
    var wait: Channel<Unit> = Channel<Unit>(0)

    fn announce(): Unit {
        val previous = wait
        wait = Channel<Unit>(0)
        previous.close()
    }
}

enum GateState { Open, Closing, Closed }

class Permit {
    val gate: Gate
    val stop: (() -> Task<Unit>)?
    var held: Bool = false
    var reusable: Bool = false
    init(gate: Gate, stop: (() -> Task<Unit>)? = None) { this.gate = gate; this.stop = stop }

    fn finish(): Unit { gate.release(this) }
}

class CloseClaim {
    val gate: Gate
    val close: (Bool) -> Task<Unit>
    var owns: Bool = false
    var stop: (() -> Task<Unit>)? = None
    init(gate: Gate, close: (Bool) -> Task<Unit>) { this.gate = gate; this.close = close }

    async fn finish(): Unit {
        if !owns { return }
        if let Some(stopActive) = stop {
            await withResources<Unit>(async (scope: ResourceScope): Unit => {
                val _ = scope.adopt(this, (claim: CloseClaim) => { claim.finishAfterIdle() })
                await stopActive()
            })
        } else { await finishAfterIdle() }
    }

    async fn finishAfterIdle(): Unit {
        while let Some(signal) = gate.untilIdle() { val _ = await signal.receive() }
        defer gate.markClosed()
        await close(gate.reusable)
    }
}

/// Serializes native use without holding a worker lock across a suspension.
class Gate {
    val mutex: Mutex = Mutex()
    val pulse: Pulse = Pulse()
    var state: GateState = GateState.Open
    var active: Permit? = None
    var reusable: Bool = true

    fn enter(permit: Permit, operation: String): Result<Unit, SqlError> {
        withLock(mutex) {
            if state != GateState.Open || !reusable { return Err(closed(operation)) }
            if active != None { return Err(busy(operation)) }
            active = Some(permit)
            permit.held = true
            Ok({})
        }
    }

    fn enterWhenIdle(permit: Permit): Channel<Unit>? {
        withLock(mutex) {
            if active != None { return Some(pulse.wait) }
            active = Some(permit)
            permit.held = true
            permit.reusable = true
            None
        }
    }

    fn release(permit: Permit): Unit {
        if !permit.held { return }
        withLock(mutex) {
            permit.held = false
            reusable = reusable && permit.reusable
            active = None
            pulse.announce()
        }
    }

    fn untilIdle(): Channel<Unit>? {
        withLock(mutex) { if active != None { Some(pulse.wait) } else { None } }
    }

    fn markClosed(): Unit {
        withLock(mutex) { state = GateState.Closed; pulse.announce() }
    }

    fn startClose(claim: CloseClaim): Channel<Unit>? {
        withLock(mutex) {
            match state {
                Closed => None,
                Closing => Some(pulse.wait),
                Open => {
                    state = GateState.Closing
                    claim.owns = true
                    if let Some(permit) = active { claim.stop = permit.stop }
                    None
                },
            }
        }
    }

    async fn closeWith(close: (Bool) -> Task<Unit>): Unit {
        await withResources<Unit>(async (scope: ResourceScope): Unit => {
            val claim = scope.adopt(CloseClaim(this, close), (item: CloseClaim) => { item.finish() })
            while let Some(signal) = startClose(claim) { val _ = await signal.receive() }
        })
    }
}

fn isReusable<T>(result: Result<T, SqlError>): Bool {
    match result { Ok(_) => true, Err(error) => error.disposition == ConnectionDisposition.Reusable }
}

class Session {
    val entry: Entry
    val native: dyn DriverConnection
    val gate: Gate = Gate()
    val giveBack: (Bool) -> Task<Unit>
    val statements: List<PreparedBinding> = []

    init(entry: Entry, giveBack: (Bool) -> Task<Unit>) {
        this.entry = entry
        this.native = entry.native
        this.giveBack = giveBack
    }

    async fn close(): Unit {
        await gate.closeWith(async (reusable: Bool): Unit => {
            await withResources<Unit>(async (scope: ResourceScope): Unit => {
                // Each close runs even if a different statement's cleanup fails.
                val _ = scope.adopt(reusable, giveBack)
                for statement in statements {
                    val _ = scope.adopt(statement, (item: PreparedBinding) => { item.retire() })
                }
            })
        })
    }

    async fn execute(query: Query): Result<ExecResult, SqlError> {
        val permit = Permit(gate)
        defer permit.finish()
        gate.enter(permit, "execute")?
        val result = await entry.run(() => { native.execute(query) })
        permit.reusable = isReusable(result)
        result
    }

    async fn query(scope: ResourceScope, query: Query, giveBack: Bool = false): Result<Rows, SqlError> {
        await openRows(scope, this, giveBack, (acquired: Acquisition<dyn DriverRows>) => { native.query(query, acquired) },
            multipleResults: query.multipleResults)
    }

    async fn describe(text: String): Result<QueryDescription, SqlError> {
        val permit = Permit(gate)
        defer permit.finish()
        gate.enter(permit, "describe")?
        val result = await entry.run(() => { native.describe(text) })
        permit.reusable = isReusable(result)
        result
    }
}

class CursorLease {
    val acquired: Acquisition<dyn DriverRows> = Acquisition<dyn DriverRows>()
    val gate: Gate = Gate()
    val session: Session
    val giveBack: Bool
    var permit: Permit? = None
    var statement: Permit? = None
    var published: Bool = false
    var native: Option<dyn DriverRows> = None
    val multipleResults: Bool
    var columns: FrozenList<Column> = FrozenList<Column>([])
    var exhausted: Bool = false

    init(session: Session, giveBack: Bool, multipleResults: Bool) {
        this.session = session
        this.giveBack = giveBack
        this.multipleResults = multipleResults
    }

    async fn closeNative(reusable: Bool): Unit {
        var failure: Exception? = None
        val remaining = acquired.take()
        val cursor = if let Some(value) = native { Some(value) } else { remaining }
        native = None
        if let Some(value) = cursor {
            try { await session.entry.run(() => { value.close() }) } catch error: Exception { failure = Some(error) }
        }
        if let Some(use) = permit {
            use.reusable = use.reusable && reusable && failure == None
            use.finish()
        }
        if let Some(value) = statement { value.finish() }
        if let Some(error) = failure { throw error }
    }

    async fn close(): Unit { await gate.closeWith((reusable: Bool) => { closeNative(reusable) }) }

    async fn finish(): Unit {
        await withResources<Unit>(async (scope: ResourceScope): Unit => {
            if giveBack { val _ = scope.adopt(session, (connection: Session) => { connection.close() }) }
            await close()
        })
    }

    async fn step(): Result<Row?, SqlError> {
        val reading = Permit(gate)
        defer reading.finish()
        gate.enter(reading, "rows.next")?
        if exhausted { reading.reusable = true; return Ok(None) }
        val cursor = native.unwrap()
        val result = await session.entry.run(() => { cursor.next() })
        reading.reusable = isReusable(result)
        match result {
            Ok(Some(values)) => {
                if values.size != columns.size { throw Exception("driver row width does not match its columns") }
                Ok(Some(Row(columns, values)))
            },
            Ok(None) => { exhausted = true; Ok(None) },
            Err(error) => Err(error),
        }
    }

    async fn advance(): Result<FrozenList<Column>?, SqlError> {
        val advancing = Permit(gate)
        defer advancing.finish()
        gate.enter(advancing, "rows.nextResult")?
        advancing.reusable = true
        if !multipleResults { return Err(SqlError(SqlErrorKind.Unsupported, "rows.nextResult", "query did not request multiple results")) }
        if !exhausted { return Err(busy("rows.nextResult")) }
        val cursor = native.unwrap()
        val result = await session.entry.run(() => { cursor.nextResult() })
        advancing.reusable = isReusable(result)
        if let Ok(Some(fields)) = result { columns = fields; exhausted = false }
        result
    }
}

async fn closeUnpublished(cursor: CursorLease): Unit { if !cursor.published { await cursor.finish() } }

async fn openRows(owner: ResourceScope, session: Session, giveBack: Bool,
    start: (Acquisition<dyn DriverRows>) -> Task<Result<Unit, SqlError>>, statement: PreparedBinding? = None,
    multipleResults: Bool = false): Result<Rows, SqlError> {
    await withResources<Result<Rows, SqlError>>(async (scope: ResourceScope): Result<Rows, SqlError> => {
        val lease = scope.adopt(CursorLease(session, giveBack, multipleResults), (cursor: CursorLease) => { closeUnpublished(cursor) })
        val opening = Permit(lease.gate)
        defer opening.finish()
        lease.gate.enter(opening, "query")?
        opening.reusable = true
        val stop = Some(() => { lease.close() })
        if let Some(handle) = statement {
            val pin = Permit(handle.gate, stop)
            lease.statement = Some(pin)
            handle.gate.enter(pin, "statement.query")?
            pin.reusable = true
        }
        val permit = Permit(session.gate, stop)
        lease.permit = Some(permit)
        session.gate.enter(permit, "query")?
        val result = await session.entry.run(() => { start(lease.acquired) })
        permit.reusable = isReusable(result)
        result?
        val native = lease.acquired.take().unwrap()
        lease.native = Some(native)
        lease.columns = native.columns()
        val rows = Rows(lease)
        val _ = owner.adopt(lease, (cursor: CursorLease) => { cursor.finish() })
        lease.published = true
        Ok(rows)
    })
}

/// A sequential cursor. Returned rows own immutable values and remain valid
/// after the cursor advances or closes.
pub class Rows {
    val lease: CursorLease
    /// Column metadata in the driver's result order, with duplicate names intact.
    pub val columns: FrozenList<Column> get() { lease.columns }
    init(lease: CursorLease) { this.lease = lease }

    /// Fetch one independent row. In a multiple-result query, EOF ends the current result only.
    pub async fn next(): Result<Row?, SqlError> {
        val result = await lease.step()
        match result {
            Ok(None) => { if !lease.multipleResults { await close() } },
            Err(error) => {
                if error.kind != SqlErrorKind.Busy { await close() }
            },
            _ => {},
        }
        result
    }

    /// After exhausting the current result, return the next result's column metadata.
    /// `None` ends the cursor and releases any implicit pool checkout.
    pub async fn nextResult(): Result<FrozenList<Column>?, SqlError> {
        val result = await lease.advance()
        match result {
            Ok(None) => { await close() },
            Err(error) => {
                if error.kind != SqlErrorKind.Busy && error.kind != SqlErrorKind.Unsupported { await close() }
            },
            _ => {},
        }
        result
    }

    /// Close the cursor and return its implicit pool checkout, if any.
    pub async fn close(): Unit { await lease.finish() }
}

/// Exclusive checkout of a physical SQL session until the caller's scope exits.
pub class Connection {
    val session: Session
    init(session: Session) { this.session = session }

    /// Execute on this session without retrying on a different connection.
    pub async fn execute(query: Query): Result<ExecResult, SqlError> { await session.execute(query) }
    /// Open a cursor on this session. Closing the connection also ends the cursor.
    pub async fn query(scope: ResourceScope, query: Query): Result<Rows, SqlError> { await session.query(scope, query) }
    /// Describe a statement using this connection's current session.
    pub async fn describe(text: String): Result<QueryDescription, SqlError> { await session.describe(text) }
    /// Close live cursors and statements, then return this checkout to its pool.
    pub async fn close(): Unit { await session.close() }

    /// Prepare privately on this connection and register early cleanup with `scope`.
    pub async fn prepare(scope: ResourceScope, text: String): Result<Statement, SqlError> {
        await prepareSession(scope, session, text)
    }

    /// Run one transaction on this physical session and optionally record its final outcome.
    pub async fn transaction<T>(body: (Transaction) -> Task<Result<T, SqlError>>,
        receipt: TransactionReceipt = TransactionReceipt(), options: TransactionOptions = TransactionOptions()): Result<T, SqlError> {
        await runTransaction(session, body, receipt, options)
    }
}
