import std.task.{ResourceScope, withResources}

/// Operations within one transaction use the same physical database session.
pub class Transaction {
    val session: Session
    init(session: Session) { this.session = session }

    /// Execute inside this transaction on its current physical connection.
    pub async fn execute(query: Query): Result<ExecResult, SqlError> { await session.execute(query) }
    /// Open a cursor that ends before the transaction commits or rolls back.
    pub async fn query(scope: ResourceScope, query: Query): Result<Rows, SqlError> { await session.query(scope, query) }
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
    var failure: SqlError? = None

    init(parent: Session, receipt: TransactionReceipt) {
        this.parent = parent
        this.receipt = receipt
        this.permit = Permit(parent.gate)
    }

    async fn finish(permission: CommitPermit): Unit {
        if !permit.held { return }
        defer permit.finish()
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
    receipt: TransactionReceipt): Result<T, SqlError> {
    receipt.start()
    val work = TransactionWork(parent, receipt)
    val completed = await withResources<Result<T, SqlError>>(async (scope: ResourceScope): Result<T, SqlError> => {
        val permission = CommitPermit(scope)
        val _ = scope.adopt(work, (item: TransactionWork) => { item.finish(permission) })
        parent.gate.enter(work.permit, "begin")?
        val begun = await parent.entry.run(() => { parent.native.begin() })
        work.reusable = isReusable(begun)
        begun?
        val session = Session(parent.entry, async (reusable: Bool): Unit => { work.reusable = work.reusable && reusable })
        val _ = scope.adopt(session, (value: Session) => { value.close() })
        val result = await body(Transaction(session))
        if let Ok(_) = result { work.commit = true }
        result
    })
    if let Some(error) = work.failure { Err(error) } else { completed }
}
