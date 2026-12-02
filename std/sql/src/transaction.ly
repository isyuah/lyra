import std.task.{ResourceScope, withResources}

/// SQL transaction isolation. `Default` uses the selected database's configuration.
pub enum IsolationLevel {
    /// Use the database's configured transaction isolation.
    Default,
    /// Request read-uncommitted isolation, which may expose uncommitted writes.
    ReadUncommitted,
    /// Request reads of committed data. Successive statements can observe newly committed changes.
    ReadCommitted,
    /// Request stable re-reads of data already observed by this transaction.
    RepeatableRead,
    /// Require the effect of transactions executing in some serial order.
    Serializable,
    /// Request a consistent database snapshot for reads throughout the transaction.
    Snapshot,
}

/// Settings a database must apply before handing off a transaction.
pub struct TransactionOptions(
    /// Required isolation. The driver reports `Unsupported` when it cannot apply the requested level.
    pub val isolation: IsolationLevel = IsolationLevel.Default,
    /// Require a transaction in which the database prohibits writes.
    pub val readOnly: Bool = false,
)

/// Operations within one transaction use the same physical database session.
pub class Transaction {
    val session: Session
    init(session: Session) { this.session = session }

    /// Execute inside this transaction on its current physical connection.
    pub async fn execute(query: Query): Result<ExecResult, SqlError> { await session.execute(query) }
    /// Open a cursor that ends before the transaction commits or rolls back.
    pub async fn query(scope: ResourceScope, query: Query): Result<Rows, SqlError> { await session.query(scope, query) }
    /// Describe a statement in the current transaction.
    pub async fn describe(text: String): Result<QueryDescription, SqlError> { await session.describe(text) }
    /// Prepare a statement confined to this transaction.
    pub async fn prepare(scope: ResourceScope, text: String): Result<Statement, SqlError> {
        await prepareSession(scope, session, text)
    }
}

class TransactionWork {
    val parent: Session
    val receipt: TransactionReceipt
    val permit: Permit
    var commit: Bool = false
    var reusable: Bool = false
    var rollbackNeeded: Bool = false
    var failure: SqlError? = None

    init(parent: Session, receipt: TransactionReceipt) {
        this.parent = parent
        this.receipt = receipt
        this.permit = Permit(parent.gate)
    }

    async fn finish(permission: CommitPermit): Unit {
        if !permit.held { receipt.finish(TransactionOutcome.NotStarted); return }
        defer permit.finish()
        if !rollbackNeeded { receipt.finish(TransactionOutcome.NotStarted); permit.reusable = reusable; return }
        if commit && !reusable {
            failure = Some(SqlError(SqlErrorKind.Driver, "commit", "transaction connection became unusable", ConnectionDisposition.Discard))
        }
        if commit && reusable && !permission.cancelled() {
            match await parent.entry.run(() => { parent.native.commit(permission) }) {
                Committed => { receipt.finish(TransactionOutcome.Committed); permit.reusable = true; return },
                Unknown(error) => {
                    receipt.finish(TransactionOutcome.Unknown)
                    failure = Some(SqlError(SqlErrorKind.TransactionUnknown, "commit", error.message(), ConnectionDisposition.Discard, error.code))
                    return
                },
                NotCommitted(error) => { failure = Some(error); reusable = reusable && error.disposition == ConnectionDisposition.Reusable },
            }
        }
        match await parent.entry.run(() => { parent.native.rollback() }) {
            Ok(_) => { receipt.finish(TransactionOutcome.RolledBack); permit.reusable = reusable },
            Err(error) => { receipt.finish(TransactionOutcome.Unknown); throw Exception(error.message()) },
        }
    }
}

async fn runTransaction<T>(parent: Session, body: (Transaction) -> Task<Result<T, SqlError>>,
    receipt: TransactionReceipt, options: TransactionOptions): Result<T, SqlError> {
    receipt.start()
    val work = TransactionWork(parent, receipt)
    val completed = await withResources<Result<T, SqlError>>(async (scope: ResourceScope): Result<T, SqlError> => {
        val permission = CommitPermit(scope)
        val _ = scope.adopt(work, (item: TransactionWork) => { item.finish(permission) })
        parent.gate.enter(work.permit, "begin")?
        work.rollbackNeeded = true
        val begun = await parent.entry.run(() => { parent.native.beginTransaction(options) })
        work.reusable = isReusable(begun)
        if let Err(error) = begun {
            if error.kind == SqlErrorKind.Unsupported { work.rollbackNeeded = false }
        }
        begun?
        val session = Session(parent.entry, async (reusable: Bool): Unit => { work.reusable = work.reusable && reusable })
        val _ = scope.adopt(session, (value: Session) => { value.close() })
        val result = await body(Transaction(session))
        if let Ok(_) = result { work.commit = true }
        result
    })
    if let Some(error) = work.failure { Err(error) } else { completed }
}
