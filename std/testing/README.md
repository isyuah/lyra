# `std.testing`

`ManualClock` 和 `MemoryFileSystem` 分别实现 `std.time.ClockSource` 和 `std.fs.FileSystem`，可以直接传给接受这些接口的应用代码。`RecordingLogSink` 实现 `std.log.LogSink`，`snapshot()` 返回按接收顺序排列的只读日志集合，便于检查时间戳、级别、追踪标识和结构化字段。

用 `withTempDir(parent) { directory => … }` 为同步测试创建独占临时目录。异步测试用 `withTempDirAsync(parent, body)`，其结构化子任务收尾后才会删除目录。清理按目录树删除条目，符号链接作为独立条目移除。创建失败返回 `IoError`。清理失败抛出 `TempDirCleanupError`，原有异常或取消发生时，清理异常附在原有失败上。

用 `withHttpServer(handler, body)` 启动绑定 `127.0.0.1` 动态端口的服务器。回调通过 `server.baseUrl` 拼接目标路径，可以用标准 HTTP 客户端发送请求。回调返回后服务进入优雅停机。失败或取消时也会等待监听器及请求资源释放。

`benchmark(iterations, warmup:) { … }` 先执行预热，再用单调时钟测量指定次数的调用。`benchmarkAsync` 计入回调内的等待。结果包含 `elapsed`、`iterations` 和 `perIteration()`。让被测操作的结果可观察，Release 优化可能消除没有可观察结果的工作。

`fuzz { random, index => … }` 为每轮提供由种子和轮次共同确定的 `std.rand.Random`。回调自行生成输入并断言性质，异常会保留原始位置。`lyra test --fuzz` 可指定 `--seed`、`--iterations` 或单轮 `--iteration`。还可以将 `FuzzOptions` 直接传给同一函数。
