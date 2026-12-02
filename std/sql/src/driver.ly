import std.sync.{Mutex, withLock}
import std.task.{ResourceScope}

/// Category of a driver or SQL resource error.
pub enum SqlErrorKind {
    /// The database or driver reported a failure.
    Driver,
    /// An argument or operation is invalid.
    Invalid,
    /// The target resource has closed or its session is unusable.
    Closed,
    /// Another operation is using the resource.
    Busy,
    /// More than one result column has the requested name.
    AmbiguousColumn,
    /// The database's final transaction state could not be confirmed.
    TransactionUnknown,
    /// The driver does not implement a requested optional database operation.
    Unsupported,
    /// A named or indexed column requested by a decoder was absent.
    MissingColumn,
    /// A value does not match the SQL codec's declared type.
    ValueType,
}

/// Classification supplied by the driver at the point of failure.
pub enum ConnectionDisposition {
    /// The connection can be reused after normal cleanup.
    Reusable,
    /// The connection must be retired. The failed operation may have been sent.
    Discard,
    /// The connection is unusable and this statement was definitely not sent.
    NotSent,
}

/// A structured failure that includes connection disposition and optional driver diagnostics.
pub struct SqlError(
    /// Category of the reported failure.
    pub val kind: SqlErrorKind,
    /// Operation that encountered the error.
    pub val operation: String,
    /// Human-readable detail from the driver or library.
    pub val detail: String,
    /// Whether the connection can be reused and whether retry is safe.
    pub val disposition: ConnectionDisposition = ConnectionDisposition.Reusable,
    /// Original driver-specific code such as a SQLSTATE, when available.
    pub val code: String? = None,
) {
    /// Describe the operation and failure in one message.
    pub fn message(): String { "${operation}: ${detail}" }
}

/// An acquisition is offered to its owner immediately after creation. A driver
/// using `blocking` calls `publish` inside the same block as the native open.
pub class Acquisition<T> {
    var value: T? = None
    init() {}

    /// Offer a newly opened resource exactly once so cancellation can close it before delivery.
    pub fn publish(resource: T): Unit {
        if let Some(_) = value { throw Exception("driver published a resource twice") }
        value = Some(resource)
    }

    fn take(): T? {
        val resource = value
        value = None
        resource
    }
}

/// Factory for independent physical database connections.
pub trait Driver {
    /// Open one connection and publish it as soon as the driver owns it.
    async fn connect(acquired: Acquisition<dyn DriverConnection>): Result<Unit, SqlError>
}

/// Operations on a single physical database session. The pool serializes driver calls for that session.
pub trait DriverConnection {
    /// Execute text with bound values and return the reported command result.
    async fn execute(query: Query): Result<ExecResult, SqlError>
    /// Start a query and publish the cursor used to read successive rows.
    async fn query(query: Query, acquired: Acquisition<dyn DriverRows>): Result<Unit, SqlError>
    /// Inspect one statement's bind slots and result shape without executing it.
    /// Finish any temporary preparation's cleanup before this operation ends, including on cancellation.
    /// Return `Unsupported` if the driver cannot determine the result columns before execution.
    async fn describe(text: String): Result<QueryDescription, SqlError> {
        Err(SqlError(SqlErrorKind.Unsupported, "describe", "query description unsupported by driver"))
    }
    /// Create and publish a prepared handle tied to this session.
    async fn prepare(text: String, acquired: Acquisition<dyn DriverStatement>): Result<Unit, SqlError>
    /// Begin a transaction on this physical session.
    async fn begin(): Result<Unit, SqlError>
    /// Begin with explicit settings, or report `Unsupported` before sending a statement.
    async fn beginTransaction(options: TransactionOptions): Result<Unit, SqlError> {
        if options.isolation != IsolationLevel.Default || options.readOnly {
            return Err(SqlError(SqlErrorKind.Unsupported, "begin", "transaction settings unsupported by driver"))
        }
        await this.begin()
    }
    /// Check the permit before sending COMMIT and report the resulting database outcome.
    async fn commit(permit: CommitPermit): CommitResult
    /// Also valid after an interrupted BEGIN, when no transaction may be open.
    async fn rollback(): Result<Unit, SqlError>
    /// Restore the session to a reusable state after all cursors have closed.
    async fn reset(): Result<Unit, SqlError>
    /// Release the physical connection after its cursors and statements have closed.
    async fn close(): Unit
}

/// A driver-owned prepared handle on one physical connection.
pub trait DriverStatement {
    /// Bind a fresh parameter set and execute the prepared command.
    async fn execute(parameters: FrozenList<Value>): Result<ExecResult, SqlError>
    /// Bind a fresh parameter set and publish the resulting cursor.
    async fn query(parameters: FrozenList<Value>, acquired: Acquisition<dyn DriverRows>): Result<Unit, SqlError>
    /// Release the prepared handle after its cursor has ended.
    async fn close(): Unit
}

/// Sequential result stream supplied by a driver.
pub trait DriverRows {
    /// Describe the result columns in wire or query order.
    fn columns(): FrozenList<Column>
    /// Return values of one independent row in column order, or `None` at EOF.
    async fn next(): Result<Option<FrozenList<Value>>, SqlError>
    /// Advance after the current result is exhausted. The default has only one result.
    async fn nextResult(): Result<FrozenList<Column>?, SqlError> { Ok(None) }
    /// End the cursor and finish restoring its physical session.
    async fn close(): Unit
}

/// A driver checks the permit immediately before submitting COMMIT. After that
/// point it reports the database's reply, including an unknown outcome on loss.
pub class CommitPermit {
    val owner: ResourceScope
    init(owner: ResourceScope) { this.owner = owner }
    /// Check whether the transaction scope requested cancellation before COMMIT submission.
    pub fn cancelled(): Bool { owner.cancelled() }
}

/// Database outcome after the driver is asked to commit a transaction.
pub enum CommitResult {
    /// The database confirmed COMMIT.
    Committed,
    /// The transaction is still open and can be rolled back.
    NotCommitted(SqlError),
    /// COMMIT may have been applied, but its outcome could not be confirmed.
    Unknown(SqlError),
}

/// State observed through a transaction receipt.
pub enum TransactionOutcome {
    /// A transaction has yet to report a terminal outcome.
    Pending,
    /// The transaction could not start and no BEGIN was sent.
    NotStarted,
    /// The database confirmed COMMIT.
    Committed,
    /// The database confirmed rollback.
    RolledBack,
    /// Neither commit nor rollback could be confirmed.
    Unknown,
}

/// Kept by the caller to inspect the outcome after transaction scope cleanup.
pub class TransactionReceipt {
    val mutex: Mutex = Mutex()
    var current: TransactionOutcome = TransactionOutcome.Pending
    var started: Bool = false
    /// Create an unused receipt for one transaction invocation.
    pub init() {}

    /// Read the current outcome, including after scope cleanup and cancellation.
    pub fn outcome(): TransactionOutcome { withLock(mutex) { current } }

    fn start(): Unit {
        withLock(mutex) {
            if started { throw Exception("a transaction receipt can only be used once") }
            started = true
        }
    }

    fn finish(outcome: TransactionOutcome): Unit { withLock(mutex) { current = outcome } }
}

fn closed(operation: String): SqlError { SqlError(SqlErrorKind.Closed, operation, "resource is closed") }
fn busy(operation: String): SqlError { SqlError(SqlErrorKind.Busy, operation, "physical connection is in use") }
