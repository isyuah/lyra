# `std.sql`

应用通过 `withDatabase` 传入驱动和连接池配置。查询包接收 `dyn Executor`，可以在连接池、显式连接和事务中使用同一入口。`Query` 分开传递 SQL 文本和绑定参数，应用使用所选数据库的占位符规则。

- `withRows` 在读取回调及其子任务结束后关闭游标。`Rows.next()` 逐行返回可以独立保留的 `Row`，同名列可按位置读取，按名称读取时报告歧义。
- `SqlCodec<T>` 用于绑定应用类型及读取列，可组合整数、文本、精确小数、可空值等基础 codec。`Row.read` 和 `Row.readAt` 分别按名称与位置解码。
- `Executor.describe(text)` 在执行前读取单条 SQL 的参数与结果列。连接池、连接和事务均可调用，由驱动提供可确定的类型、列名和可空性。驱动不支持时返回 `Unsupported`。
- `Query(multipleResults: true)` 请求保留游标，以便在当前结果集读完后通过 `Rows.nextResult()` 读取下一组列信息。支持多结果的驱动由同名游标方法推进。
- `Database.prepare` 创建池级语句，每条物理连接按需准备。`Connection.prepare` 和 `Transaction.prepare` 将语句限定在对应会话内。
- `Database.transaction` 为回调独占一条物理连接。可以提前保留 `TransactionReceipt`，在 Task 收尾后查询提交、回滚或结果未知。
- `TransactionOptions` 可以请求指定隔离级别或只读事务。驱动通过 `beginTransaction` 应用选项。`Database.stats()` 提供连接池当前的占用及等待计数。
- 驱动实现 `Driver`、`DriverConnection`、`DriverRows` 和 `DriverStatement`。阻塞驱动在取得原生资源的 `blocking` 块内调用 `Acquisition.publish`，作用域负责回收。

驱动包可以调用 `checkDriver(DriverAcceptanceFixture(...))` 运行公共契约测试。夹具提供驱动、初始化空测试表的回调，以及使用当前方言占位符的插入和查询语句。插入绑定整数键和文本值，查询按键返回单列文本。测试数据需要在重连后可见，夹具负责回收。可选 `loseCommit` 在事务写入后注入下一次 COMMIT 回执丢失，用于检查未知结果、连接淘汰和重连后查询。

[SQL 契约](../../rfc/standard-library.md#sql-公共接口) · [独立查询包和驱动验收示例](../../tests/sql_cli.py)
