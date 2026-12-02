from pathlib import Path
import json
import subprocess
import sys
import tempfile
import unittest

from platform_cli import assert_linkage, executable


COMPILER = Path(sys.argv.pop(1)).resolve()

LOOKUP = r'''
import std.sql.{Executor, Query, QueryDescription, Rows, SqlError, SqlErrorKind, Value, withRows}

pub struct User(pub val id: Int, pub val name: String)

pub async fn inspectQuery(db: dyn Executor, text: String): Result<QueryDescription, SqlError> {
    await db.describe(text)
}

pub async fn findUser(db: dyn Executor, id: Int): Result<User?, SqlError> {
    val query = Query("SELECT name FROM users WHERE id=?", FrozenList([Value.Integer(id)]))
    await withRows<User?>(db, query, async (rows: Rows): Result<User?, SqlError> => {
        val row = match await rows.next()? { Some(value) => value, None => { return Ok(None) } }
        match row.at(0) {
            Text(name) => Ok(Some(User(id, name))),
            _ => Err(SqlError(SqlErrorKind.Invalid, "users.find", "users.name must contain text")),
        }
    })
}
'''


CONTRACTS = r'''
import lookup.{findUser, inspectQuery}
import std.collections.{HashMap, intMap}
import std.decimal.{Decimal}
import std.sql.{Acquisition, Column, CommitPermit, CommitResult, Connection, ConnectionDisposition, Database, Driver, DriverAcceptanceFixture, DriverConnection}
import std.sql.{DriverRows, DriverStatement, ExecResult, Executor, IsolationLevel, Parameter, PoolOptions, Query, QueryDescription, Row, Rows, SqlError, SqlErrorKind, Transaction, TransactionOptions, TransactionOutcome, TransactionReceipt, TypeId, Value, checkDriver, sqlInt, sqlNullable, sqlNumeric, sqlText, withDatabase, withRows}
import std.sync.{AtomicInt}
import std.task.{ResourceScope, withResources, withTimeout}
import std.time.{Instant, LocalDateTime, TimeOfDay}

class Counters {
    val opened: AtomicInt = AtomicInt()
    val closed: AtomicInt = AtomicInt()
    val prepares: AtomicInt = AtomicInt()
    val finalized: AtomicInt = AtomicInt()
    val executions: AtomicInt = AtomicInt()
    val commits: AtomicInt = AtomicInt()
    val rollbacks: AtomicInt = AtomicInt()
    val executing: AtomicInt = AtomicInt()
    val started: Channel<Unit> = Channel<Unit>(0)
    val reply: Channel<Unit> = Channel<Unit>(0)
    val records: HashMap<Int, String> = intMap<String>()
    var forceCommitLoss: Bool = true
    var waitCommit: Bool = false
    var loseDescription: Bool = false
    init() {}
}

class FixtureRows(pub val metadata: FrozenList<Column>, val value: FrozenList<Value>?) {
    var done: Bool = false
    pub fn columns(): FrozenList<Column> { metadata }
    pub async fn next(): Result<Option<FrozenList<Value>>, SqlError> {
        if done { return Ok(None) }
        done = true
        Ok(value)
    }
    pub async fn close(): Unit { done = true }
}

class TwoResults {
    var second: Bool = false
    var done: Bool = false
    init() {}
    pub fn columns(): FrozenList<Column> { FrozenList([Column(if second { "other" } else { "first" })]) }
    pub async fn next(): Result<Option<FrozenList<Value>>, SqlError> {
        if done { return Ok(None) }
        done = true
        Ok(Some(FrozenList([Value.Integer(if second { 2 } else { 1 })])))
    }
    pub async fn nextResult(): Result<FrozenList<Column>?, SqlError> {
        if second { return Ok(None) }
        second = true
        done = false
        Ok(Some(columns()))
    }
    pub async fn close(): Unit {}
}

class FixtureStatement(val owner: FixtureConnection, val text: String) {
    pub async fn execute(parameters: FrozenList<Value>): Result<ExecResult, SqlError> {
        await owner.execute(Query(text, parameters))
    }
    pub async fn query(parameters: FrozenList<Value>, acquired: Acquisition<dyn DriverRows>): Result<Unit, SqlError> {
        await owner.query(Query(text, parameters), acquired)
    }
    pub async fn close(): Unit {
        #assert(owner.counters.executing.load() == 0)
        val _ = owner.counters.finalized.fetchAdd(1)
    }
}

struct FixtureRecord(val key: Int, val label: String)

class FixtureConnection(pub val counters: Counters) {
    var pending: List<FixtureRecord> = []
    var transactionOpen: Bool = false

    pub async fn execute(query: Query): Result<ExecResult, SqlError> {
        val attempt = counters.executions.fetchAdd(1)
        if query.text == "hold" {
            counters.executing.store(1)
            defer counters.executing.store(0)
            await counters.started.send({})
            val _ = await counters.reply.receive()
        }
        if query.text == "retry" && attempt == 0 { return Err(problem(ConnectionDisposition.NotSent)) }
        if query.text == "sent" { return Err(problem(ConnectionDisposition.Discard)) }
        if query.text == "INSERT fixture VALUES (?, ?)" {
            val key = match query.parameters[0] { Integer(value) => value, _ => throw Exception("expected bound key") }
            val label = match query.parameters[1] { Text(value) => value, _ => throw Exception("expected bound text") }
            if transactionOpen { pending.add(FixtureRecord(key, label)) }
            else { val _ = counters.records.put(key, label) }
        }
        Ok(ExecResult(Some(1)))
    }
    pub async fn query(query: Query, acquired: Acquisition<dyn DriverRows>): Result<Unit, SqlError> {
        if query.text == "two results" {
            acquired.publish(TwoResults() as dyn DriverRows)
            return Ok({})
        }
        val rows = if query.text == "typed" {
            val decimal = Decimal.parse("123456789012345678901234567890.0100").unwrap()
            FixtureRows(FrozenList([Column("n", Some(TypeId("numeric")), Some(35), Some(4)), Column("n")]),
                Some(FrozenList([Value.Numeric(decimal), Value.Null(Some(TypeId("uuid", "test")))])))
        } else if query.text == "SELECT label FROM fixture WHERE id = ?" {
            val key = match query.parameters[0] { Integer(value) => value, _ => throw Exception("expected bound key") }
            FixtureRows(FrozenList([Column("label")]), counters.records.get(key).map { FrozenList([Value.Text(it)]) })
        } else {
            FixtureRows(FrozenList([Column("name")]), Some(FrozenList([Value.Text("Ada")])))
        }
        acquired.publish(rows as dyn DriverRows)
        Ok({})
    }
    pub async fn describe(text: String): Result<QueryDescription, SqlError> {
        if counters.loseDescription {
            counters.loseDescription = false
            return Err(problem(ConnectionDisposition.NotSent))
        }
        match text {
            "UPDATE fixture SET label = :label WHERE id = ? RETURNING label, label" => {
                val parameters = FrozenList([Parameter(Some(":label"), Some(TypeId("text"))), Parameter()])
                val columns = FrozenList([Column("label", Some(TypeId("text")), nullable: Some(false)), Column("label")])
                Ok(QueryDescription(Some(parameters), columns))
            },
            "DELETE FROM fixture" => Ok(QueryDescription(Some(FrozenList<Parameter>([])), FrozenList<Column>([]))),
            "SELECT label FROM temporary_fixture" => {
                if !transactionOpen { return Err(SqlError(SqlErrorKind.Driver, "describe", "missing temporary table")) }
                Ok(QueryDescription(None, FrozenList([Column("label")])))
            },
            "SELECT label FROM slow_fixture" => {
                await counters.started.send({})
                val _ = await counters.reply.receive()
                Ok(QueryDescription(None, FrozenList([Column("label")])))
            },
            _ => Err(SqlError(SqlErrorKind.Unsupported, "describe", "result shape is unavailable")),
        }
    }
    pub async fn prepare(text: String, acquired: Acquisition<dyn DriverStatement>): Result<Unit, SqlError> {
        val _ = counters.prepares.fetchAdd(1)
        acquired.publish(FixtureStatement(this, text) as dyn DriverStatement)
        Ok({})
    }
    pub async fn begin(): Result<Unit, SqlError> { transactionOpen = true; Ok({}) }
    pub async fn commit(permit: CommitPermit): CommitResult {
        if permit.cancelled() { return CommitResult.NotCommitted(problem(ConnectionDisposition.Reusable)) }
        val _ = counters.commits.fetchAdd(1)
        if counters.waitCommit {
            await counters.started.send({})
            val _ = await counters.reply.receive()
        }
        for row in pending { val _ = counters.records.put(row.key, row.label) }
        pending = []
        transactionOpen = false
        if counters.forceCommitLoss { CommitResult.Unknown(problem(ConnectionDisposition.Discard)) }
        else { CommitResult.Committed }
    }
    pub async fn rollback(): Result<Unit, SqlError> {
        pending = []
        transactionOpen = false
        val _ = counters.rollbacks.fetchAdd(1)
        Ok({})
    }
    pub async fn reset(): Result<Unit, SqlError> { Ok({}) }
    pub async fn close(): Unit { val _ = counters.closed.fetchAdd(1) }
}

fn problem(disposition: ConnectionDisposition): SqlError { SqlError(SqlErrorKind.Driver, "fixture", "connection lost", disposition) }

class Fixture(val counters: Counters) {
    pub async fn connect(acquired: Acquisition<dyn DriverConnection>): Result<Unit, SqlError> {
        val _ = counters.opened.fetchAdd(1)
        acquired.publish(FixtureConnection(counters) as dyn DriverConnection)
        Ok({})
    }
}

async fn useTransaction(tx: Transaction): Result<Unit, SqlError> {
    val _ = await tx.execute(Query("write"))?
    Ok({})
}

async fn common(executor: dyn Executor): Result<Unit, SqlError> {
    val user = (await findUser(executor, 7))?
    #assert(user.unwrap().name == "Ada")
    Ok({})
}

async fn checkDescriptions(counters: Counters, db: Database): Result<Unit, SqlError> {
    val text = "UPDATE fixture SET label = :label WHERE id = ? RETURNING label, label"
    val description = await inspectQuery(db as dyn Executor, text)?
    val parameters = description.parameters.unwrap()
    #assert(parameters.size == 2 && parameters[0].name == Some(":label"))
    #assert(parameters[0].type.unwrap().name == "text" && parameters[1].name == None && parameters[1].type == None)
    #assert(description.columns.size == 2 && description.columns[0].name == "label" && description.columns[1].name == "label")
    #assert(description.columns[0].nullable == Some(false) && description.columns[1].nullable == None)
    val command = await db.describe("DELETE FROM fixture")?
    #assert(command.parameters.unwrap().size == 0 && command.columns.size == 0)
    #assert(counters.executions.load() == 0 && db.stats().idle == 1)
    #assert(match await db.describe("unknown") { Err(error) => error.kind == SqlErrorKind.Unsupported, _ => false })
    #assert(db.stats().idle == 1)

    counters.loseDescription = true
    val _ = await db.describe(text)?
    #assert(counters.opened.load() == 2 && counters.closed.load() == 1 && db.stats().idle == 1)
    await withResources<Result<Unit, SqlError>>(async (scope: ResourceScope): Result<Unit, SqlError> => {
        val connection = await db.connection(scope)?
        val cursor = await connection.query(scope, Query("typed"))?
        #assert(match await connection.describe(text) { Err(error) => error.kind == SqlErrorKind.Busy, _ => false })
        await cursor.close()
        val local = await connection.transaction<QueryDescription>(async (tx: Transaction): Result<QueryDescription, SqlError> => {
            await inspectQuery(tx as dyn Executor, "SELECT label FROM temporary_fixture")
        })?
        #assert(local.parameters == None && local.columns[0].name == "label")
        await connection.close()
        #assert(match await connection.describe(text) { Err(error) => error.kind == SqlErrorKind.Closed, _ => false })
        Ok({})
    })?

    val describing = spawn db.describe("SELECT label FROM slow_fixture")
    val _ = await counters.started.receive()
    describing.cancel()
    #assert(match awaitOutcome(describing) { Cancelled(_) => true, _ => false })
    #assert(db.stats().reserved == db.stats().idle)
    val _ = await db.describe(text)?
    Ok({})
}

async fn fixture(counters: Counters, db: Database): Result<Unit, SqlError> {
    val _ = await db.execute(Query("retry"))?
    #assert(counters.executions.load() == 2 && counters.opened.load() == 2 && counters.closed.load() == 1)
    #assert(match await db.execute(Query("sent")) { Err(error) => error.disposition == ConnectionDisposition.Discard, _ => false })
    #assert(counters.executions.load() == 3)
    await common(db as dyn Executor)?
    val saved = (await withRows<Row>(db as dyn Executor, Query("typed"), async (rows: Rows): Result<Row, SqlError> => {
        val row = ((await rows.next())?).unwrap()
        #assert(match row.get("n") { Err(error) => error.kind == SqlErrorKind.AmbiguousColumn, _ => false })
        #assert(match await rows.next()? { None => true, _ => false })
        Ok(row)
    }))?
    #assert(saved.columns[0].scale == Some(4))
    #assert(match saved.at(0) { Numeric(value) => value.toString() == "123456789012345678901234567890.0100", _ => false })
    #assert(match saved.at(1) { Null(Some(id)) => id.name == "uuid" && id.vendor == "test", _ => false })
    #assert((saved.readAt(0, sqlNumeric())?).scale == 4)
    #assert(saved.readAt(1, sqlNullable(sqlText()))? == None)
    #assert(match saved.read("missing", sqlText()) { Err(error) => error.kind == SqlErrorKind.MissingColumn, _ => false })
    val unsupported = TransactionReceipt()
    #assert(match await db.transaction<Unit>(useTransaction, unsupported, TransactionOptions(IsolationLevel.Serializable, true)) {
        Err(error) => error.kind == SqlErrorKind.Unsupported,
        _ => false,
    })
    #assert(unsupported.outcome() == TransactionOutcome.NotStarted && counters.rollbacks.load() == 0)
    await withRows<Unit>(db as dyn Executor, Query("two results", multipleResults: true), async (rows: Rows): Result<Unit, SqlError> => {
        #assert(db.stats().reserved > db.stats().idle)
        val first = ((await rows.next())?).unwrap()
        #assert(first.read("first", sqlInt())? == 1)
        #assert(match await rows.nextResult() { Err(error) => error.kind == SqlErrorKind.Busy, _ => false })
        #assert(match await rows.next()? { None => true, _ => false })
        #assert(((await rows.nextResult())?).unwrap()[0].name == "other")
        #assert(rows.columns[0].name == "other" && first.columns[0].name == "first")
        #assert(((await rows.next())?).unwrap().readAt(0, sqlInt())? == 2)
        #assert(match await rows.next()? { None => true, _ => false })
        #assert(match await rows.nextResult()? { None => true, _ => false })
        #assert(db.stats().reserved == db.stats().idle)
        Ok({})
    })?

    await withResources<Result<Unit, SqlError>>(async (scope: ResourceScope): Result<Unit, SqlError> => {
        val prepared = db.prepare(scope, "cached")
        val _ = await prepared.execute()?
        val _ = await prepared.execute()?
        #assert(counters.prepares.load() == 1)
        val connection = await db.connection(scope)?
        val bound = await connection.prepare(scope, "session")?
        val _ = await bound.execute()?
        val waiting = awaitOutcome(withTimeout(20, db.execute(Query("waiting"))))
        #assert(match waiting { Cancelled(_) => true, _ => false })
        await connection.close()
        #assert(match await bound.execute() { Err(error) => error.kind == SqlErrorKind.Closed, _ => false })
        val _ = await prepared.execute()?
        await prepared.close()
        #assert(counters.prepares.load() == 2 && counters.finalized.load() == 2)
        Ok({})
    })?

    await withResources<Result<Unit, SqlError>>(async (outer: ResourceScope): Result<Unit, SqlError> => {
        val cursor = await db.transaction<Rows>(async (tx: Transaction): Result<Rows, SqlError> => {
            await tx.query(outer, Query("outer-scope cursor"))
        }, TransactionReceipt())
        // The fixture initially loses COMMIT replies. The cursor must close before COMMIT is attempted.
        #assert(match cursor { Err(error) => error.kind == SqlErrorKind.TransactionUnknown, _ => false })
        counters.forceCommitLoss = false
        val ended = (await db.transaction<Rows>((tx: Transaction) => { tx.query(outer, Query("successful cursor")) }))?
        #assert(match await ended.next() { Err(error) => error.kind == SqlErrorKind.Closed, _ => false })
        counters.forceCommitLoss = true

        val connection = await db.connection(outer)?
        val bound = await connection.prepare(outer, "bound")?
        val rows = await bound.query(outer)?
        await bound.close()
        #assert(match await rows.next() { Err(error) => error.kind == SqlErrorKind.Closed, _ => false })
        await connection.close()

        val cached = db.prepare(outer, "cached")
        val _ = await cached.execute()?
        val holding = spawn db.execute(Query("hold"))
        val _ = await counters.started.receive()
        val closing = spawn cached.close()
        #assert(match awaitOutcome(withTimeout(20, closing)) { Cancelled(_) => true, _ => false })
        await counters.reply.send({})
        val _ = await holding?
        await closing
        Ok({})
    })?

    val lost = TransactionReceipt()
    val before = counters.closed.load()
    #assert(match await db.transaction<Unit>(useTransaction, lost) { Err(error) => error.kind == SqlErrorKind.TransactionUnknown, _ => false })
    #assert(lost.outcome() == TransactionOutcome.Unknown && counters.closed.load() == before + 1)
    val cancelled = TransactionReceipt()
    val entered = Channel<Unit>(0)
    val job = spawn db.transaction<Unit>(async (tx: Transaction): Result<Unit, SqlError> => {
        await useTransaction(tx)?
        await entered.send({})
        await sleepMs(30000)
        Ok({})
    }, cancelled)
    val _ = await entered.receive()
    job.cancel()
    #assert(match awaitOutcome(job) { Cancelled(_) => true, _ => false })
    #assert(cancelled.outcome() == TransactionOutcome.RolledBack && counters.rollbacks.load() == 1)

    counters.forceCommitLoss = false
    counters.waitCommit = true
    val committed = TransactionReceipt()
    val writing = spawn db.transaction<Unit>(useTransaction, committed)
    val _ = await counters.started.receive()
    writing.cancel()
    await counters.reply.send({})
    #assert(match awaitOutcome(writing) { Cancelled(_) => true, _ => false })
    #assert(committed.outcome() == TransactionOutcome.Committed)
    Ok({})
}

async fn main(): Result<Unit, Error> {
    for inject in [false, true] {
        val driver = Counters()
        driver.forceCommitLoss = false
        val loseCommit: (() -> Task<Result<Unit, SqlError>>)? = if inject {
            Some(async (): Result<Unit, SqlError> => { driver.forceCommitLoss = true; Ok({}) })
        } else { None }
        await checkDriver(DriverAcceptanceFixture(Fixture(driver) as dyn Driver, async (executor: dyn Executor): Result<Unit, SqlError> => {
            val _ = await executor.execute(Query("CREATE fixture"))?
            Ok({})
        }, "INSERT fixture VALUES (?, ?)", "SELECT label FROM fixture WHERE id = ?", loseCommit))?
        #assert(driver.rollbacks.load() == 1 && driver.opened.load() == driver.closed.load())
        #assert(driver.opened.load() == (if inject { 2 } else { 1 }))
    }
    val descriptions = Counters()
    descriptions.forceCommitLoss = false
    await withDatabase<Unit>(Fixture(descriptions) as dyn Driver,
        (db: Database) => { checkDescriptions(descriptions, db) }, options: PoolOptions(capacity: 1))?
    #assert(descriptions.opened.load() == descriptions.closed.load())
    val counters = Counters()
    (await withDatabase<Unit>(Fixture(counters) as dyn Driver,
        (db: Database) => { fixture(counters, db) }, options: PoolOptions(capacity: 1)))?
    #assert(counters.opened.load() == counters.closed.load())
    val clock = TimeOfDay.parse("03:02:01.000000003").unwrap()
    #assert(clock.nanosecond == 3 && clock.toString() == "03:02:01.000000003")
    #assert(LocalDateTime.parse("2000-02-29T03:02:01").unwrap().toString() == "2000-02-29T03:02:01")
    #assert(Instant.parse("2000-02-29T03:02:01+08:00").unwrap().toString() == "2000-02-28T19:02:01Z")
    val decimal = Decimal.fromParts("-0042", -9223372036854775808)?
    #assert((Decimal.parse(decimal.toString())?) == decimal)
    Ok({})
}
'''


class SqlContracts(unittest.TestCase):
    def test_pool_and_driver_contracts(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            (root / 'lyra.json').write_text(json.dumps({'name': 'test/sql-contracts', 'version': '1.0.0', 'dependencies': {
                'lookup': {'name': 'test/sql-lookup', 'version': '^1.0.0', 'path': 'lookup'},
            }}), encoding='utf-8')
            (root / 'lookup/src').mkdir(parents=True)
            (root / 'lookup/lyra.json').write_text('{"name":"test/sql-lookup","version":"1.0.0","kind":"lib"}')
            (root / 'lookup/src/find.ly').write_text(LOOKUP, encoding='utf-8')
            (root / 'src/main.ly').write_text(CONTRACTS, encoding='utf-8')
            for flags in ([], ['--release']):
                with self.subTest(flags=flags):
                    app = executable(root / 'app')
                    built = subprocess.run([COMPILER, 'build', root, '-o', app, *flags], capture_output=True, timeout=100)
                    self.assertEqual(built.returncode, 0, built.stderr.decode())
                    result = subprocess.run([app], cwd=root, capture_output=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stderr.decode())
                    assert_linkage(self, app)


if __name__ == '__main__':
    unittest.main()
