import std.task.{ResourceScope, withResources}

/// Driver and dialect fixture for `checkDriver`. Use isolated storage that is visible across physical connections.
pub struct DriverAcceptanceFixture(
    /// Driver instance to test through the public SQL API.
    pub val driver: dyn Driver,
    /// Initialize empty fixture storage. The caller owns its cleanup after the check completes.
    pub val setup: (dyn Executor) -> Task<Result<Unit, SqlError>>,
    /// Insert one row, binding an integer key followed by a text value.
    pub val insert: String,
    /// Bind one integer key and return either zero rows or one row with a single text column.
    pub val lookup: String,
    /// Arm an optional failure after the suite's write, so the next COMMIT reports an unknown result.
    pub val loseCommit: (() -> Task<Result<Unit, SqlError>>)? = None,
)

fn acceptanceError(operation: String, detail: String): SqlError {
    SqlError(SqlErrorKind.Invalid, "driver.acceptance." + operation, detail)
}

fn acceptanceValues(key: Int, value: String): FrozenList<Value> { FrozenList([Value.Integer(key), Value.Text(value)]) }

async fn expectAcceptanceValue(db: Database, fixture: DriverAcceptanceFixture, key: Int, expected: String?): Result<Unit, SqlError> {
    val query = Query(fixture.lookup, FrozenList([Value.Integer(key)]))
    val found = (await withRows<Row?>(db as dyn Executor, query, async (rows: Rows): Result<Row?, SqlError> => {
        val first = (await rows.next())?
        if let Some(_) = first {
            if let Some(_) = (await rows.next())? {
                return Err(acceptanceError("lookup", "integer key ${key} matched multiple rows"))
            }
        }
        Ok(first)
    }))?
    val value = if let Some(row) = found {
        if row.columns.size != 1 { return Err(acceptanceError("lookup", "expected one text column")) }
        Some(row.readAt(0, sqlText())?)
    } else { None }
    if value != expected { return Err(acceptanceError("lookup", "unexpected stored value for integer key ${key}")) }
    Ok({})
}

async fn checkAcceptanceCancellation(db: Database, fixture: DriverAcceptanceFixture): Result<Unit, SqlError> {
    val receipt = TransactionReceipt()
    val written = Channel<Unit>(1)
    val hold = Channel<Unit>(0)
    val running = spawn async {
        defer written.close()
        await db.transaction<Unit>(async (tx: Transaction): Result<Unit, SqlError> => {
            val _ = await tx.execute(Query(fixture.insert, acceptanceValues(3, "cancelled")))?
            await written.send({})
            val _ = await hold.receive()
            Ok({})
        }, receipt)
    }
    if await written.receive() == None {
        (await running)?
        return Err(acceptanceError("cancel", "transaction ended before the cancellation point"))
    }
    running.cancel()
    match awaitOutcome(running) {
        Cancelled(_) => {},
        Completed(Err(error)) => { return Err(error) },
        Failed(error) => throw error,
        Completed(Ok(_)) => { return Err(acceptanceError("cancel", "transaction completed after cancellation")) },
    }
    if receipt.outcome() != TransactionOutcome.RolledBack {
        return Err(acceptanceError("cancel", "expected a confirmed rollback"))
    }
    await expectAcceptanceValue(db, fixture, 3, None)
}

async fn checkAcceptanceCommitLoss(db: Database, fixture: DriverAcceptanceFixture,
    loseCommit: () -> Task<Result<Unit, SqlError>>): Result<Unit, SqlError> {
    val receipt = TransactionReceipt()
    val result = await db.transaction<Unit>(async (tx: Transaction): Result<Unit, SqlError> => {
        val _ = await tx.execute(Query(fixture.insert, acceptanceValues(4, "unknown")))?
        await loseCommit()
    }, receipt)
    match result {
        Ok(_) => { return Err(acceptanceError("commit", "fault injection did not interrupt the commit reply")) },
        Err(error) => {
            if error.kind != SqlErrorKind.TransactionUnknown { return Err(error) }
            if error.disposition != ConnectionDisposition.Discard || receipt.outcome() != TransactionOutcome.Unknown {
                return Err(acceptanceError("commit", "an unknown commit must retire the connection and have an unknown receipt"))
            }
        },
    }
    if db.stats().reserved != 0 { return Err(acceptanceError("commit", "the pool retained the failed connection")) }
    await expectAcceptanceValue(db, fixture, 2, Some("committed"))
}

/// Run the driver contract through a single-connection pool and await its cleanup.
/// Checks prepared bindings, retained rows, confirmed commit, cancellation rollback and a subsequent write.
/// With fault injection, also checks the unknown receipt, connection retirement, and reuse of the database.
pub async fn checkDriver(fixture: DriverAcceptanceFixture): Result<Unit, SqlError> {
    await withDatabase<Unit>(fixture.driver, async (db: Database): Result<Unit, SqlError> => {
        await fixture.setup(db as dyn Executor)?
        await withResources<Result<Unit, SqlError>>(async (scope: ResourceScope): Result<Unit, SqlError> => {
            val stmt = db.prepare(scope, fixture.insert)
            val _ = await stmt.execute(acceptanceValues(1, "prepared"))?
            Ok({})
        })?
        await expectAcceptanceValue(db, fixture, 1, Some("prepared"))?

        val receipt = TransactionReceipt()
        await db.transaction<Unit>(async (tx: Transaction): Result<Unit, SqlError> => {
            val _ = await tx.execute(Query(fixture.insert, acceptanceValues(2, "committed")))?
            Ok({})
        }, receipt)?
        if receipt.outcome() != TransactionOutcome.Committed { return Err(acceptanceError("commit", "expected a confirmed commit")) }
        await expectAcceptanceValue(db, fixture, 2, Some("committed"))?

        await checkAcceptanceCancellation(db, fixture)?
        val _ = await db.execute(Query(fixture.insert, acceptanceValues(5, "recovered")))?
        await expectAcceptanceValue(db, fixture, 5, Some("recovered"))?
        if let Some(loseCommit) = fixture.loseCommit { await checkAcceptanceCommitLoss(db, fixture, loseCommit)? }
        Ok({})
    }, options: PoolOptions(capacity: 1, idleMs: 0))
}
