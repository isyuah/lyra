import std.decimal.{Decimal}
import std.time.{Date, Instant, LocalDateTime, TimeOfDay}

/// A driver-independent mapping between an application value and SQL bind or result data.
pub struct SqlCodec<T>(val encodeValue: (T) -> Result<Value, SqlError>, val decodeValue: (Value) -> Result<T, SqlError>) {
    /// Produce the immutable value a driver can bind to a query.
    pub fn encode(value: T): Result<Value, SqlError> { encodeValue(value) }
    /// Read a value in the representation supported by this codec.
    pub fn decode(value: Value): Result<T, SqlError> { decodeValue(value) }
}

/// Supply matching encode and decode functions for a portable or extension value.
pub fn sqlCodec<T>(encode: (T) -> Result<Value, SqlError>, decode: (Value) -> Result<T, SqlError>): SqlCodec<T> {
    SqlCodec<T>(encode, decode)
}

/// Represent absent application values as SQL NULL with the optional type label.
pub fn sqlNullable<T>(element: SqlCodec<T>, type: TypeId? = None): SqlCodec<T?> {
    sqlCodec<T?>((value) => {
        match value { Some(item) => element.encode(item), None => Ok(Value.Null(type)) }
    }, (value) => {
        match value { Null(_) => Ok(None), _ => Ok(Some(element.decode(value)?)) }
    })
}

fn expected(type: String): SqlError { SqlError(SqlErrorKind.ValueType, "sql.decode", "expected SQL " + type) }

/// A SQL boolean, with no integer coercion.
pub fn sqlBool(): SqlCodec<Bool> {
    sqlCodec<Bool>((value) => { Ok(Value.Boolean(value)) }, (value) => {
        match value { Boolean(item) => Ok(item), _ => Err(expected("boolean")) }
    })
}

/// A signed SQL integer.
pub fn sqlInt(): SqlCodec<Int> {
    sqlCodec<Int>((value) => { Ok(Value.Integer(value)) }, (value) => {
        match value { Integer(item) => Ok(item), _ => Err(expected("integer")) }
    })
}

/// A double-precision SQL floating-point value.
pub fn sqlReal(): SqlCodec<Float64> {
    sqlCodec<Float64>((value) => { Ok(Value.Real(value)) }, (value) => {
        match value { Real(item) => Ok(item), _ => Err(expected("real")) }
    })
}

/// An exact SQL numeric value, retaining its scale.
pub fn sqlNumeric(): SqlCodec<Decimal> {
    sqlCodec<Decimal>((value) => { Ok(Value.Numeric(value)) }, (value) => {
        match value { Numeric(item) => Ok(item), _ => Err(expected("numeric")) }
    })
}

/// A UTF-8 SQL text value.
pub fn sqlText(): SqlCodec<String> {
    sqlCodec<String>((value) => { Ok(Value.Text(value)) }, (value) => {
        match value { Text(item) => Ok(item), _ => Err(expected("text")) }
    })
}

/// A SQL binary value.
pub fn sqlBytes(): SqlCodec<Bytes> {
    sqlCodec<Bytes>((value) => { Ok(Value.Binary(value)) }, (value) => {
        match value { Binary(item) => Ok(item), _ => Err(expected("binary")) }
    })
}

/// A SQL calendar date.
pub fn sqlDate(): SqlCodec<Date> {
    sqlCodec<Date>((value) => { Ok(Value.Date(value)) }, (value) => {
        match value { Date(item) => Ok(item), _ => Err(expected("date")) }
    })
}

/// A SQL time of day.
pub fn sqlTime(): SqlCodec<TimeOfDay> {
    sqlCodec<TimeOfDay>((value) => { Ok(Value.Time(value)) }, (value) => {
        match value { Time(item) => Ok(item), _ => Err(expected("time")) }
    })
}

/// A SQL local date and time without an offset.
pub fn sqlLocalDateTime(): SqlCodec<LocalDateTime> {
    sqlCodec<LocalDateTime>((value) => { Ok(Value.LocalDateTime(value)) }, (value) => {
        match value { LocalDateTime(item) => Ok(item), _ => Err(expected("local date-time")) }
    })
}

/// A SQL point in time.
pub fn sqlInstant(): SqlCodec<Instant> {
    sqlCodec<Instant>((value) => { Ok(Value.Instant(value)) }, (value) => {
        match value { Instant(item) => Ok(item), _ => Err(expected("instant")) }
    })
}
