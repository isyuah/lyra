import std.sync.{Mutex, withLock}

extern fn lyraTimeMonotonic(): UInt;
extern fn lyraMonotonicAdd(ticks: UInt, seconds: Int, nanoseconds: Int): ManagedHandle;
extern fn lyraMonotonicTicks(value: ManagedHandle): UInt;
extern fn lyraMonotonicDifference(ticks: UInt, earlier: UInt): ManagedHandle;
extern fn lyraMonotonicDeadlineMs(ticks: UInt): Int;

/// A point on a clock's monotonic timeline. Use points from the same clock for
/// comparison or subtraction. Only system clock points can be task deadlines.
pub struct MonotonicInstant(val ticks: UInt) {
    /// Check that the shifted point stays within the clock's representable timeline.
    pub fn add(duration: Duration): Result<MonotonicInstant, TimeError> {
        val advanced = lyraMonotonicAdd(ticks, duration.seconds, duration.nanosecond)
        if advanced.isNull() { Err(TimeError.InvalidInstant) }
        else { Ok(MonotonicInstant(lyraMonotonicTicks(advanced))) }
    }

    /// Signed elapsed time from a point on the same clock.
    pub fn durationSince(earlier: MonotonicInstant): Duration {
        durationResult(lyraMonotonicDifference(ticks, earlier.ticks)).unwrap()
    }

    /// Compare points on the same clock.
    pub fn compareTo(other: Self): Int { ticks.compareTo(other.ticks) }

    /// Milliseconds in the same monotonic epoch, rounded up for a system deadline.
    pub fn deadlineMilliseconds(): Int { lyraMonotonicDeadlineMs(ticks) }
}

/// Clock contract for libraries to accept either the system or an injected clock.
pub trait ClockSource {
    /// Read the clock's wall time as a UTC instant.
    fn now(): Instant
    /// Read a point for elapsed-time measurements within this clock's timeline.
    fn monotonic(): MonotonicInstant
}

/// The UTC wall clock and process monotonic clock provided by the system.
pub struct SystemClock() {
    /// Read the host's UTC wall clock. Throws if the host clock is unavailable.
    pub fn now(): Instant { Clock.now().instant() }
    /// Read the system monotonic timeline used by task deadlines.
    pub fn monotonic(): MonotonicInstant { Clock.monotonic() }
}

/// A controllable clock for deterministic application code and tests.
pub class ManualClock {
    val mutex: Mutex = Mutex()
    var wall: Instant
    var steady: MonotonicInstant = MonotonicInstant(0)

    /// Set the starting wall time. The independent monotonic timeline starts at zero.
    pub init(start: Instant) { wall = start }

    /// Read the currently configured wall time.
    pub fn now(): Instant { withLock(mutex) { wall } }

    /// Read the independently advancing monotonic time.
    pub fn monotonic(): MonotonicInstant { withLock(mutex) { steady } }

    /// Set wall time without changing the monotonic timeline.
    pub fn setWall(value: Instant): Unit { withLock(mutex) { wall = value } }

    /// Advance both clocks by a nonnegative amount. An out-of-range value changes neither.
    pub fn advance(duration: Duration): Result<Unit, TimeError> {
        if duration.seconds < 0 { return Err(TimeError.InvalidDuration) }
        withLock(mutex) {
            val nextWall = wall.add(duration)?
            val nextSteady = steady.add(duration)?
            wall = nextWall
            steady = nextSteady
            Ok({})
        }
    }
}
