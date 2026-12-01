import std.time.{Clock, Duration}

/// Timing of the measured calls after any warmup, on the system monotonic clock.
pub struct BenchmarkResult(
    /// Number of calls included in `elapsed`.
    pub val iterations: Int,
    /// Total duration of the measured calls.
    pub val elapsed: Duration,
) {
    /// Mean time per iteration, rounded down to a whole nanosecond.
    pub fn perIteration(): Duration { elapsed.divide(iterations).unwrap() }
}

fn validateBenchmark(iterations: Int, warmup: Int): Unit {
    if iterations < 1 || warmup < 0 { throw BoundsError("benchmark requires positive iterations and nonnegative warmup") }
}

/// Run the action `warmup` times, then measure `iterations` serial calls.
pub fn benchmark(iterations: Int, warmup: Int = 1, action: () -> Unit): BenchmarkResult {
    validateBenchmark(iterations, warmup)
    for iteration in 0..<warmup { action() }
    val start = Clock.monotonic()
    for iteration in 0..<iterations { action() }
    BenchmarkResult(iterations, Clock.monotonic().durationSince(start))
}

/// Time asynchronous work, including all waits performed by the action.
pub async fn benchmarkAsync(iterations: Int, action: () -> Task<Unit>, warmup: Int = 1): BenchmarkResult {
    validateBenchmark(iterations, warmup)
    for iteration in 0..<warmup { await action() }
    val start = Clock.monotonic()
    for iteration in 0..<iterations { await action() }
    BenchmarkResult(iterations, Clock.monotonic().durationSince(start))
}
