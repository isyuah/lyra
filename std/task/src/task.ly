import std.time.{Duration, MonotonicInstant}

extern fn lyraContextCurrent(): ManagedHandle;
extern fn lyraContextWithTrace(context: ManagedHandle, trace: String): ManagedHandle;
extern fn lyraContextWithTimeout(context: ManagedHandle, milliseconds: Int): ManagedHandle;
extern fn lyraContextWithDeadline(context: ManagedHandle, milliseconds: Int): ManagedHandle;
extern fn lyraContextTrace(context: ManagedHandle): String;
extern fn lyraContextRemaining(context: ManagedHandle): Int;
extern fn lyraContextEnter(context: ManagedHandle): Bool;
extern fn lyraTaskParallelism(): Int;

/// 读取当前任务作用域的追踪标识；根作用域未设置时返回空字符串。
pub fn trace(): String { lyraContextTrace(lyraContextCurrent()) }
/// 返回有效截止时间剩余的单调时钟毫秒数；无截止时间返回 `-1`，已到期返回 `0`。
pub fn remainingMs(): Int { lyraContextRemaining(lyraContextCurrent()) }
/// 返回并行工作线程池容量，不含根执行线程。默认取可用逻辑 CPU 数并限制在 `1..64`，可用 `LYRA_PARALLEL_WORKERS` 覆盖。
pub fn parallelism(): Int { lyraTaskParallelism() }

/// 在带有 `label` 的子上下文中等待 `body`；返回冷任务，不改写调用方的追踪标识。
pub async fn withTrace<T>(label: String, body: Task<T>): T {
    lyraContextEnter(lyraContextWithTrace(lyraContextCurrent(), label))
    await body
}

/// 在不晚于父作用域截止时间的期限内等待 `body`。非正超时立即请求取消；已在别处启动的任务只会停止本次等待。
pub async fn withTimeout<T>(milliseconds: Int, body: Task<T>): T {
    lyraContextEnter(lyraContextWithTimeout(lyraContextCurrent(), milliseconds))
    await body
}

/// Return the remaining effective task deadline, or `None` for an unbounded scope.
pub fn remaining(): Duration? {
    val milliseconds = remainingMs()
    if milliseconds < 0 { None } else { Some(Duration.fromMilliseconds(milliseconds)) }
}

/// A cold, cancellable sleep using the scheduler's monotonic clock.
pub fn sleep(duration: Duration): Task<Unit> { sleepMs(duration.timerMilliseconds()) }

/// Limit waiting by a typed duration. An enclosing deadline still takes precedence.
pub fn withTimeout<T>(duration: Duration, body: Task<T>): Task<T> { withTimeout(duration.timerMilliseconds(), body) }

/// Set an absolute deadline using a point from the system monotonic clock.
pub async fn withDeadline<T>(deadline: MonotonicInstant, body: Task<T>): T {
    lyraContextEnter(lyraContextWithDeadline(lyraContextCurrent(), deadline.deadlineMilliseconds()))
    await body
}
