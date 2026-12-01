import std.sync.{Mutex, withLock}
import std.task.{ResourceScope, withResources}

class PreparedBinding {
    val acquired: Acquisition<dyn DriverStatement> = Acquisition<dyn DriverStatement>()
    val gate: Gate = Gate()
    val logical: PoolStatement?
    val entry: Entry
    var native: Option<dyn DriverStatement> = None
    var published: Bool = false
    init(entry: Entry, logical: PoolStatement? = None) { this.entry = entry; this.logical = logical }

    async fn retire(): Unit {
        await gate.closeWith(async (reusable: Bool): Unit => {
            defer {
                if let Some(owner) = logical {
                    owner.remove(this)
                    withLock(entry.cache) { removeBinding(entry.statements, this) };
                }
            }
            val remaining = acquired.take()
            val statement = if let Some(value) = native { Some(value) } else { remaining }
            native = None
            if let Some(value) = statement { await entry.run(() => { value.close() }) }
        })
    }
}

fn removeBinding(list: List<PreparedBinding>, binding: PreparedBinding): Unit {
    for index in 0..<list.size {
        if list[index] == binding { val _ = list.removeAt(index); return }
    }
}

async fn retireUnpublished(binding: PreparedBinding): Unit { if !binding.published { await binding.retire() } }

async fn loadBinding(session: Session, text: String, binding: PreparedBinding, pin: Permit): Result<Unit, SqlError> {
    val operation = Permit(session.gate)
    defer operation.finish()
    session.gate.enter(operation, "prepare")?
    val result = await session.entry.run(() => { session.native.prepare(text, binding.acquired) })
    operation.reusable = isReusable(result)
    result?
    binding.native = Some(binding.acquired.take().unwrap())
    pin.reusable = true
    Ok({})
}

async fn prepareSession(owner: ResourceScope, session: Session, text: String): Result<Statement, SqlError> {
    await withResources<Result<Statement, SqlError>>(async (scope: ResourceScope): Result<Statement, SqlError> => {
        val binding = scope.adopt(PreparedBinding(session.entry), (value: PreparedBinding) => { retireUnpublished(value) })
        val pin = Permit(binding.gate)
        defer pin.finish()
        binding.gate.enter(pin, "prepare")?
        val work = Permit(session.gate)
        defer work.finish()
        session.gate.enter(work, "prepare")?
        val result = await session.entry.run(() => { session.native.prepare(text, binding.acquired) })
        work.reusable = isReusable(result)
        result?
        binding.native = Some(binding.acquired.take().unwrap())
        session.statements.add(binding)
        val _ = owner.adopt(binding, (value: PreparedBinding) => { value.retire() })
        binding.published = true
        pin.reusable = true
        Ok(Statement(session, binding))
    })
}

/// A prepared statement confined to one explicit connection or transaction.
pub class Statement {
    val session: Session
    val binding: PreparedBinding
    init(session: Session, binding: PreparedBinding) { this.session = session; this.binding = binding }

    /// Execute on the original connection with a new set of bindings.
    pub async fn execute(parameters: FrozenList<Value> = FrozenList<Value>([])): Result<ExecResult, SqlError> {
        val pin = Permit(binding.gate)
        defer pin.finish()
        binding.gate.enter(pin, "statement.execute")?
        pin.reusable = true
        val operation = Permit(session.gate)
        defer operation.finish()
        session.gate.enter(operation, "statement.execute")?
        val result = await session.entry.run(() => { binding.native.unwrap().execute(parameters) })
        operation.reusable = isReusable(result)
        result
    }

    async fn open(scope: ResourceScope, parameters: FrozenList<Value>, giveBack: Bool, multipleResults: Bool = false): Result<Rows, SqlError> {
        await openRows(scope, session, giveBack, (acquired: Acquisition<dyn DriverRows>) => {
            binding.native.unwrap().query(parameters, acquired)
        }, statement: Some(binding), multipleResults: multipleResults)
    }

    /// Open a cursor. Either scope exit or statement close ends the cursor.
    pub async fn query(scope: ResourceScope, parameters: FrozenList<Value> = FrozenList<Value>([]), multipleResults: Bool = false): Result<Rows, SqlError> {
        await open(scope, parameters, false, multipleResults)
    }

    /// Close any live cursor and release the physical statement.
    pub async fn close(): Unit { await binding.retire() }
}

/// A logical statement with one cached preparation per physical connection.
pub class PoolStatement {
    val database: Database
    val text: String
    val mutex: Mutex = Mutex()
    val bindings: List<PreparedBinding> = []
    var ended: Bool = false
    init(database: Database, text: String) { this.database = database; this.text = text }

    fn remove(binding: PreparedBinding): Unit { withLock(mutex) { removeBinding(bindings, binding) } }

    fn reserve(candidate: PreparedBinding, pin: Permit): Result<PreparedBinding, SqlError> {
        withLock(mutex) {
            if ended { return Err(closed("statement.prepare")) }
            val entry = candidate.entry
            for binding in bindings {
                if binding.entry == candidate.entry { return Ok(binding) }
            }
            candidate.gate.enter(pin, "statement.prepare")?
            bindings.add(candidate)
            withLock(entry.cache) { entry.statements.add(candidate) };
            Ok(candidate)
        }
    }

    async fn resolve(connection: Connection): Result<Statement, SqlError> {
        await withResources<Result<Statement, SqlError>>(async (scope: ResourceScope): Result<Statement, SqlError> => {
            val candidate = scope.adopt(PreparedBinding(connection.session.entry, Some(this)), (value: PreparedBinding) => { retireUnpublished(value) })
            val pin = Permit(candidate.gate)
            defer pin.finish()
            val found = reserve(candidate, pin)?
            if found == candidate {
                await loadBinding(connection.session, text, candidate, pin)?
                candidate.published = true
            }
            Ok(Statement(connection.session, found))
        })
    }

    async fn executeOnce(parameters: FrozenList<Value>): Result<ExecResult, SqlError> {
        await withResources<Result<ExecResult, SqlError>>(async (scope: ResourceScope): Result<ExecResult, SqlError> => {
            val connection = await database.connection(scope)?
            val statement = await resolve(connection)?
            await statement.execute(parameters)
        })
    }

    /// Borrow a connection and execute using its cached preparation.
    pub async fn execute(parameters: FrozenList<Value> = FrozenList<Value>([])): Result<ExecResult, SqlError> {
        val result = await executeOnce(parameters)
        if let Err(error) = result {
            if error.disposition == ConnectionDisposition.NotSent { return await executeOnce(parameters) }
        }
        result
    }

    async fn queryOnce(scope: ResourceScope, parameters: FrozenList<Value>, multipleResults: Bool): Result<Rows, SqlError> {
        val connection = await database.connection(scope)?
        match await resolve(connection) {
            Ok(statement) => await statement.open(scope, parameters, true, multipleResults),
            Err(error) => { await connection.close(); Err(error) },
        }
    }

    /// Borrow a connection and hold it until the returned cursor closes.
    pub async fn query(scope: ResourceScope, parameters: FrozenList<Value> = FrozenList<Value>([]), multipleResults: Bool = false): Result<Rows, SqlError> {
        val result = await queryOnce(scope, parameters, multipleResults)
        if let Err(error) = result {
            if error.disposition == ConnectionDisposition.NotSent { return await queryOnce(scope, parameters, multipleResults) }
        }
        result
    }

    /// End the logical statement and release its physical preparations and their native cursors.
    pub async fn close(): Unit {
        await withResources<Unit>(async (scope: ResourceScope): Unit => {
            withLock(mutex) {
                ended = true
                for binding in bindings { val _ = scope.adopt(binding, (value: PreparedBinding) => { value.retire() }) }
            };
        })
    }
}
