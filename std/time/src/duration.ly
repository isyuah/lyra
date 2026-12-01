pub import std.math.{RoundingMode}

extern fn lyraDurationFromParts(seconds: Int, nanoseconds: Int): ManagedHandle;
extern fn lyraDurationCombine(seconds: Int, nanoseconds: Int, otherSeconds: Int, otherNanoseconds: Int, subtract: Bool): ManagedHandle;
extern fn lyraDurationScale(seconds: Int, nanoseconds: Int, factor: Int): ManagedHandle;
extern fn lyraDurationDivide(seconds: Int, nanoseconds: Int, divisor: Int): ManagedHandle;
extern fn lyraDurationRound(seconds: Int, nanoseconds: Int, stepSeconds: Int, stepNanosecond: Int, rounding: Int): ManagedHandle;
extern fn lyraDurationParse(value: String): ManagedHandle;
extern fn lyraDurationText(seconds: Int, nanoseconds: Int): String;
extern fn lyraDurationWhole(seconds: Int, nanoseconds: Int, unit: Int): ManagedHandle;
extern fn lyraDurationTimerMs(seconds: Int, nanoseconds: Int): Int;

/// A signed elapsed time with nanosecond precision and a whole-second range of `Int`.
pub struct Duration(val wholeSeconds: Int, val fraction: Int) {
    /// Whole seconds rounded toward the earlier second.
    pub val seconds: Int get() { wholeSeconds }
    /// Nanoseconds within that second, in `0..<1000000000`.
    pub val nanosecond: Int get() { fraction }

    /// Normalize signed seconds and nanoseconds, reporting overflow.
    pub static fn fromParts(seconds: Int, nanoseconds: Int = 0): Result<Duration, TimeError> {
        durationResult(lyraDurationFromParts(seconds, nanoseconds))
    }

    /// Construct a duration from a whole number of seconds.
    pub static fn fromSeconds(seconds: Int): Duration { Duration(seconds, 0) }

    /// Convert whole minutes, reporting overflow.
    pub static fn fromMinutes(minutes: Int): Result<Duration, TimeError> { Duration(60, 0).multiply(minutes) }

    /// Convert whole hours, reporting overflow.
    pub static fn fromHours(hours: Int): Result<Duration, TimeError> { Duration(3600, 0).multiply(hours) }

    /// Construct a duration from a whole number of milliseconds.
    pub static fn fromMilliseconds(milliseconds: Int): Duration {
        Duration.fromParts(milliseconds / 1000, milliseconds % 1000 * 1000000).unwrap()
    }

    /// Construct a duration from whole microseconds.
    pub static fn fromMicroseconds(microseconds: Int): Duration {
        Duration.fromParts(microseconds / 1000000, microseconds % 1000000 * 1000).unwrap()
    }

    /// Construct a duration from a whole number of nanoseconds.
    pub static fn fromNanoseconds(nanoseconds: Int): Duration { Duration.fromParts(0, nanoseconds).unwrap() }

    /// Parse a signed sequence such as `-1h30m`, `250ms` or `.5s`.
    /// Units are `h`, `m`, `s`, `ms`, `us`, `µs`, `μs`, and `ns`; fractional precision beyond nanoseconds is truncated.
    pub static fn parse(value: String): Result<Duration, TimeError> { durationResult(lyraDurationParse(value)) }

    /// Format for exact round trips as a signed decimal number of seconds with an `s` suffix.
    pub fn toString(): String { lyraDurationText(seconds, nanosecond) }

    fn whole(unit: Int): Result<Int, TimeError> {
        val result = lyraDurationWhole(seconds, nanosecond, unit)
        if result.isNull() { Err(TimeError.InvalidDuration) } else { Ok(lyraTimeSeconds(result)) }
    }

    /// Convert to nanoseconds with an overflow check.
    pub fn totalNanoseconds(): Result<Int, TimeError> { whole(1) }
    /// Convert to whole microseconds, truncating toward zero and checking overflow.
    pub fn totalMicroseconds(): Result<Int, TimeError> { whole(1000) }
    /// Convert to whole milliseconds, truncating toward zero and checking overflow.
    pub fn totalMilliseconds(): Result<Int, TimeError> { whole(1000000) }

    /// Convert to whole seconds, truncating toward zero.
    pub fn totalSeconds(): Int { if seconds < 0 && nanosecond != 0 { seconds + 1 } else { seconds } }

    /// Convert to whole minutes, truncating toward zero.
    pub fn totalMinutes(): Int { totalSeconds() / 60 }

    /// Convert to whole hours, truncating toward zero.
    pub fn totalHours(): Int { totalSeconds() / 3600 }

    /// Return the nonnegative magnitude, reporting overflow at the minimum duration.
    pub fn abs(): Result<Duration, TimeError> {
        if seconds < 0 { Duration.fromSeconds(0).subtract(this) } else { Ok(this) }
    }

    /// Checked addition.
    pub fn add(other: Duration): Result<Duration, TimeError> {
        durationResult(lyraDurationCombine(seconds, nanosecond, other.seconds, other.nanosecond, false))
    }

    /// Checked subtraction.
    pub fn subtract(other: Duration): Result<Duration, TimeError> {
        durationResult(lyraDurationCombine(seconds, nanosecond, other.seconds, other.nanosecond, true))
    }

    /// Multiply by a signed integer, reporting overflow.
    pub fn multiply(factor: Int): Result<Duration, TimeError> {
        durationResult(lyraDurationScale(seconds, nanosecond, factor))
    }

    /// Divide by a nonzero signed integer, rounding toward zero at nanosecond precision.
    pub fn divide(divisor: Int): Result<Duration, TimeError> {
        durationResult(lyraDurationDivide(seconds, nanosecond, divisor))
    }

    /// Round to a multiple of a positive `step`, measured from zero.
    /// Nonpositive steps, overflow and inexact results in `Exact` mode return `InvalidDuration`.
    pub fn round(step: Duration, rounding: RoundingMode = RoundingMode.HalfUp): Result<Duration, TimeError> {
        val mode = match rounding { Exact => 0, TowardZero => 1, Floor => 2, Ceiling => 3, HalfUp => 4, HalfEven => 5, AwayFromZero => 6 }
        durationResult(lyraDurationRound(seconds, nanosecond, step.seconds, step.nanosecond, mode))
    }

    /// Compare signed durations with nanosecond precision.
    pub fn compareTo(other: Self): Int {
        if seconds != other.seconds { return seconds.compareTo(other.seconds) }
        nanosecond.compareTo(other.nanosecond)
    }

    /// Milliseconds for an OS timer. Positive intervals round up, negatives become zero,
    /// and intervals exceeding `Int` milliseconds saturate at its maximum.
    pub fn timerMilliseconds(): Int { lyraDurationTimerMs(seconds, nanosecond) }
}

fn durationResult(value: ManagedHandle): Result<Duration, TimeError> {
    if value.isNull() { Err(TimeError.InvalidDuration) }
    else { Ok(Duration(lyraTimeSeconds(value), lyraTimeNanoseconds(value))) }
}
