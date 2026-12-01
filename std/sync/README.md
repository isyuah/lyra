# std.sync

`Mutex()` 创建可重入互斥锁，`withLock(mutex) { ... }` 执行一个同步临界区。正常完成或抛异常都会释放锁，返回值就是块的结果。锁内不能 `await` 或 `spawn`；不要持锁做长时间同步阻塞，也不应等待自己的逻辑域推进。

`AtomicInt(value)` 创建顺序一致的 64 位原子整数，默认值为零。`load()` 读取、`store(value)` 写入、`fetchAdd(amount)` 加法返回旧值（溢出按二补码回绕）、`compareExchange(expected, replacement)` 返回是否替换成功。

Class 字段、捕获绑定及 List 的单次访问不会因跨域读写而读出撕裂的引用。复合操作不是原子的；多个域共同操作 Map/Set 时，用同一把锁保护查找、更新与遍历。

`Locked<T>(initial)` 把共享状态和锁放在一起。`counter.update { it + 1 }` 在锁内读取、计算和替换一次，`counter.snapshot()` 同步读取当前值。如果 `T` 是 Class，快照仍是同一对象引用；对象内部的可变状态不会自动被保护或深拷贝。

`Once.run` 使调用者等待第一次成功的同步初始化。闭包抛异常时，下一次调用可重试。`RwLock` 允许多个同步读者或一个独占写者，回调退出时释放锁，同一回调只获取一次。

`AsyncSemaphore(capacity)` 按等待顺序分配许可，`withPermit` 和 `withPermits` 接受可挂起的任务体。`acquire(scope, permits)` 把释放责任登记到显式 `ResourceScope`。取消等待会移除排队请求。已授予的许可等作用域内的子任务收尾后归还。`AsyncMutex` 提供单许可的互斥访问。`AsyncRwLock` 允许并发读取，已排队的写者会挡住后来读者。
