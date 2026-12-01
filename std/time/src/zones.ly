extern fn lyraTimeZoneParse(content: Bytes): ManagedHandle;
extern fn lyraTimeZoneLoad(name: String): ManagedHandle;
extern fn lyraTimeZoneFixed(offset: Int, label: String): ManagedHandle;
extern fn lyraTimeZoneStatus(zone: ManagedHandle): Int;
extern fn lyraTimeZoneAt(zone: ManagedHandle, seconds: Int, nanos: Int): ManagedHandle;
extern fn lyraTimeZoneResolve(zone: ManagedHandle, date: Int, time: Int): ManagedHandle;
extern fn lyraTimeZoneDate(time: ManagedHandle): Int;
extern fn lyraTimeZoneClock(time: ManagedHandle): Int;
extern fn lyraTimeZoneOffset(time: ManagedHandle): Int;
extern fn lyraTimeZoneDaylight(time: ManagedHandle): Bool;
extern fn lyraTimeZoneAbbreviation(time: ManagedHandle): String;
extern fn lyraTimeZoneCandidateCount(result: ManagedHandle): Int;
extern fn lyraTimeZoneResolutionStatus(result: ManagedHandle): Int;
extern fn lyraTimeZoneCandidate(result: ManagedHandle, index: Int): Int;

/// A failure loading a time zone or converting a timestamp using its rules.
pub enum TimeZoneError {
    /// The source TZif data is malformed or unsupported.
    InvalidData,
    /// The supplied zone name has invalid syntax.
    InvalidName,
    /// The requested zone is absent from the time zone database.
    NotFound,
    /// The offset or converted timestamp falls outside the supported range.
    OutOfRange,
    /// The host could not read the zone data. The payload is the native error code.
    System(Int),
}

/// A UTC instant paired with its civil representation in a time zone.
pub struct ZonedDateTime(
    /// UTC instant represented by this value.
    pub val instant: Instant,
    /// Civil date and clock time calculated using the zone's rules.
    pub val local: LocalDateTime,
    /// Zone identifier used for the conversion.
    pub val zone: String,
    /// Offset in seconds east of UTC at this instant.
    pub val offsetSeconds: Int,
    /// Short zone label supplied by the rules for this instant.
    pub val abbreviation: String,
    /// Whether the rule in effect marks this instant as daylight saving time.
    pub val daylightSaving: Bool,
) {}

/// Every interpretation of a civil clock value, ordered by instant when ambiguous.
pub enum LocalTimeResolution {
    /// Exactly one instant has the requested local date and time.
    Unique(ZonedDateTime),
    /// Multiple instants match, listed from earliest to latest.
    Ambiguous(FrozenList<ZonedDateTime>),
    /// The clock skipped this local time at an offset transition.
    Gap,
}

/// Immutable IANA-compatible time zone rules shared across execution domains.
pub class TimeZone {
    val handle: ManagedHandle
    /// Zone identifier supplied when loading or constructing the rules.
    pub val name: String

    init(handle: ManagedHandle, name: String) { this.handle = handle; this.name = name }

    /// Load an IANA zone from the Linux system database or the database bundled on Windows.
    pub static fn load(name: String): Result<TimeZone, TimeZoneError> { zoneResult(name, lyraTimeZoneLoad(name)) }

    /// Load time zone rules from one TZif v1 through v4 file without leap corrections.
    pub static fn fromTzif(name: String, data: Bytes): Result<TimeZone, TimeZoneError> {
        zoneResult(name, lyraTimeZoneParse(data))
    }

    /// Construct a fixed offset in seconds east of UTC, strictly within 24 hours.
    pub static fn fixed(name: String, offsetSeconds: Int = 0): Result<TimeZone, TimeZoneError> {
        if offsetSeconds <= -86400 || offsetSeconds >= 86400 { return Err(TimeZoneError.OutOfRange) }
        zoneResult(name, lyraTimeZoneFixed(offsetSeconds, name))
    }

    /// Resolve a UTC instant to its local date, time, offset and abbreviation.
    pub fn at(instant: Instant): Result<ZonedDateTime, TimeZoneError> {
        val result = lyraTimeZoneAt(handle, instant.unixSeconds, instant.nanosecond)
        if result.isNull() { return Err(TimeZoneError.OutOfRange) }
        val local = LocalDateTime(Date(lyraTimeZoneDate(result)), TimeOfDay(lyraTimeZoneClock(result)))
        Ok(ZonedDateTime(instant, local, name, lyraTimeZoneOffset(result), lyraTimeZoneAbbreviation(result), lyraTimeZoneDaylight(result)))
    }

    /// Interpret a civil time using the zone's rules. Gaps and repeated times are explicit.
    pub fn resolve(local: LocalDateTime): Result<LocalTimeResolution, TimeZoneError> {
        val matches = lyraTimeZoneResolve(handle, local.date.packed, local.time.nanoseconds)
        if lyraTimeZoneResolutionStatus(matches) != 0 { return Err(TimeZoneError.OutOfRange) }
        val count = lyraTimeZoneCandidateCount(matches)
        if count == 0 { return Ok(LocalTimeResolution.Gap) }
        val candidates: List<ZonedDateTime> = []
        for index in 0..<count {
            val instant = Instant(lyraTimeZoneCandidate(matches, index), local.time.nanosecond)
            candidates.add(at(instant)?)
        }
        if count == 1 { Ok(LocalTimeResolution.Unique(candidates[0])) }
        else { Ok(LocalTimeResolution.Ambiguous(FrozenList(candidates))) }
    }
}

fn zoneResult(name: String, result: ManagedHandle): Result<TimeZone, TimeZoneError> {
    match lyraTimeZoneStatus(result) {
        0 => Ok(TimeZone(result, name)),
        -1 => Err(TimeZoneError.InvalidData),
        -2 => Err(TimeZoneError.InvalidName),
        -4 => Err(TimeZoneError.NotFound),
        code => Err(TimeZoneError.System(code)),
    }
}
