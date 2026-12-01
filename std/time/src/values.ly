import std.text.{StringOps}

extern fn lyraTimeOfDayParse(value: String): Int;
extern fn lyraTimeOfDayValid(nanoseconds: Int): Bool;
extern fn lyraInstantValid(seconds: Int, nanosecond: Int): Bool;

/// Civil time since midnight, with no date or offset.
pub struct TimeOfDay(val nanos: Int) {
    /// Nanoseconds elapsed since midnight.
    pub val nanoseconds: Int get() { nanos }
    /// Hour in `0..<24`.
    pub val hour: Int get() { nanos / 3600000000000 }
    /// Minute within the hour.
    pub val minute: Int get() { nanos / 60000000000 % 60 }
    /// Second within the minute.
    pub val second: Int get() { nanos / 1000000000 % 60 }
    /// Nanosecond within the second.
    pub val nanosecond: Int get() { nanos % 1000000000 }

    /// Construct a time from a nanosecond count within one civil day.
    pub static fn fromNanoseconds(value: Int): Result<TimeOfDay, TimeError> {
        if lyraTimeOfDayValid(value) { Ok(TimeOfDay(value)) } else { Err(TimeError.InvalidTimeOfDay) }
    }

    /// Parse `HH:MM:SS` with up to nine fractional digits.
    pub static fn parse(value: String): Result<TimeOfDay, TimeError> {
        TimeOfDay.fromNanoseconds(lyraTimeOfDayParse(value))
    }

    /// Format `HH:MM:SS` with fractional digits when needed to preserve precision.
    pub fn toString(): String {
        val seconds = "${pad(hour, 2)}:${pad(minute, 2)}:${pad(second, 2)}"
        if nanosecond == 0 { return seconds }
        val fractional = pad(nanosecond, 9)
        var end = fractional.size
        while fractional[end - 1] == '0' { end -= 1 }
        seconds + "." + fractional.substring(0, end)
    }
}

/// A calendar date and wall-clock time without a UTC offset or time zone.
pub struct LocalDateTime(
    /// Calendar component of the local value.
    pub val date: Date,
    /// Wall time of the local value.
    pub val time: TimeOfDay,
) {
    /// Parse a date and time joined by `T`.
    pub static fn parse(value: String): Result<LocalDateTime, TimeError> {
        if value.size < 19 || value[10] != 'T' { return Err(TimeError.InvalidDateTime) }
        Ok(LocalDateTime(Date.parse(value.substring(0, 10))?, TimeOfDay.parse(value.substring(11))?))
    }

    /// Format a date and time joined by `T`.
    pub fn toString(): String { "${date}T${time}" }
}

/// A UTC timeline point with nanosecond precision and no display offset.
pub struct Instant(val seconds: Int, val nanos: Int) {
    /// Whole seconds since the Unix epoch, rounded toward the earlier second.
    pub val unixSeconds: Int get() { seconds }
    /// Nanosecond offset within that second.
    pub val nanosecond: Int get() { nanos }

    /// Construct a timeline point from whole Unix seconds and a nanosecond offset.
    pub static fn fromUnix(seconds: Int, nanosecond: Int = 0): Result<Instant, TimeError> {
        if lyraInstantValid(seconds, nanosecond) { Ok(Instant(seconds, nanosecond)) }
        else { Err(TimeError.InvalidInstant) }
    }

    /// Parse an RFC 3339 timestamp and apply its UTC offset.
    pub static fn parse(value: String): Result<Instant, TimeError> { Ok((DateTime.parse(value)?).instant()) }

    /// Advance along the UTC timeline and report a result outside the supported range.
    pub fn add(duration: Duration): Result<Instant, TimeError> {
        val shifted = match Duration(seconds, nanos).add(duration) {
            Ok(value) => value,
            Err(_) => { return Err(TimeError.InvalidInstant) },
        }
        Instant.fromUnix(shifted.seconds, shifted.nanosecond)
    }

    /// Signed elapsed time from `earlier` to this instant.
    pub fn durationSince(earlier: Instant): Duration {
        Duration.fromParts(seconds - earlier.seconds, nanos - earlier.nanos).unwrap()
    }

    /// Compare points on the UTC timeline.
    pub fn compareTo(other: Self): Int { Duration(seconds, nanos).compareTo(Duration(other.seconds, other.nanos)) }

    /// Format the instant as an RFC 3339 timestamp in UTC.
    pub fn toString(): String { lyraTimeFormat(seconds, nanos, 0) }
}
