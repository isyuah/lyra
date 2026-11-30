# `std.sql`

应用通过 `withDatabase` 传入驱动和连接池配置。查询包接收 `dyn Executor`，可以在连接池、显式连接和事务中使用同一入口。`Query` 分开传递 SQL 文本和绑定参数，应用使用所选数据库的占位符规则。

- `withRows` 在读取回调及其子任务结束后关闭游标。`Rows.next()` 逐行返回可以独立保留的 `Row`，同名列可按位置读取，按名称读取时报告歧义。
- `Database.prepare` 创建池级语句，每条物理连接按需准备。`Connection.prepare` 和 `Transaction.prepare` 将语句限定在对应会话内。
- `Database.transaction` 为回调独占一条物理连接。可以提前保留 `TransactionReceipt`，在 Task 收尾后查询提交、回滚或结果未知。
- 驱动实现 `Driver`、`DriverConnection`、`DriverRows` 和 `DriverStatement`。阻塞驱动在取得原生资源的 `blocking` 块内调用 `Acquisition.publish`，作用域负责回收。

[SQL 契约](../../rfc/standard-library.md#sql-公共接口) · [独立查询包和驱动验收](../../tests/sql_cli.py)
