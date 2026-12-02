import std.decimal.{Decimal}
import std.time.{Date, TimeOfDay, LocalDateTime, Instant}

/// Names a SQL type within the selected driver's type system.
pub struct TypeId(
    /// Type name supplied by the driver.
    pub val name: String,
    /// Optional namespace identifying the database or type system.
    pub val vendor: String = "",
)

/// A driver-specific value that independent codecs can decode.
pub struct ExtensionValue(
    /// Type identity in the driver's namespace.
    pub val type: TypeId,
    /// Identifier for the representation understood by the codec.
    pub val format: String,
    /// Immutable bytes in the named format.
    pub val representation: Bytes,
)

/// An immutable SQL value. `Null` can retain the type of a bound or returned NULL.
pub enum Value {
    /// SQL NULL, with a type identifier when one is known.
    Null(TypeId?),
    /// Boolean value.
    Boolean(Bool),
    /// Signed 64-bit integer.
    Integer(Int),
    /// Double-precision floating-point value.
    Real(Float64),
    /// Exact decimal with its scale preserved.
    Numeric(Decimal),
    /// UTF-8 text.
    Text(String),
    /// An arbitrary sequence of bytes.
    Binary(Bytes),
    /// Calendar date.
    Date(Date),
    /// Time of day without a date or offset.
    Time(TimeOfDay),
    /// Local date and time without a UTC offset.
    LocalDateTime(LocalDateTime),
    /// A point on the UTC timeline.
    Instant(Instant),
    /// Bytes identified by a driver-specific type and format.
    Extension(ExtensionValue),
}

/// Metadata for a single result column. Optional attributes reflect what the driver can report.
pub struct Column(
    /// Name or alias returned for this column.
    pub val name: String,
    /// Declared SQL type when known.
    pub val type: TypeId? = None,
    /// Declared numeric precision when known.
    pub val precision: Int? = None,
    /// Declared numeric scale when known.
    pub val scale: Int? = None,
    /// Whether the declared type and query permit NULL, when known.
    pub val nullable: Bool? = None,
)

/// Metadata for a bind slot in a described query.
pub struct Parameter(
    /// Native placeholder name, when the driver reports one.
    pub val name: String? = None,
    /// SQL type inferred or declared by the database, when known.
    pub val type: TypeId? = None,
)

/// Metadata obtained from one SQL statement before execution.
pub struct QueryDescription(
    /// Slots in binding order. An empty list means no parameters. `None` means the driver cannot report the slots.
    pub val parameters: FrozenList<Parameter>?,
    /// Columns in result order, including duplicate names. Use an empty list for a statement with no result set.
    pub val columns: FrozenList<Column>,
)

/// A row snapshot. Column names can repeat and positions are zero based.
pub struct Row(
    /// Column metadata in result order.
    pub val columns: FrozenList<Column>,
    /// Immutable values in the same order as `columns`.
    pub val values: FrozenList<Value>,
) {
    /// Return the value at the zero-based column position.
    pub fn at(index: Int): Value { values[index] }

    /// Look up the exact column name. Missing names return `None` and duplicates report `AmbiguousColumn`.
    pub fn get(name: String): Result<Value?, SqlError> {
        var found: Value? = None
        for index in 0..<columns.size {
            if columns[index].name == name {
                if let Some(_) = found { return Err(SqlError(SqlErrorKind.AmbiguousColumn, "row.get", name)) }
                found = Some(values[index])
            }
        }
        Ok(found)
    }

    /// Decode the unique column with this name. A missing column differs from SQL NULL.
    pub fn read<T>(name: String, codec: SqlCodec<T>): Result<T, SqlError> {
        match get(name)? {
            Some(value) => codec.decode(value),
            None => Err(SqlError(SqlErrorKind.MissingColumn, "row.read", name)),
        }
    }

    /// Decode a zero-based column, including when names are repeated.
    pub fn readAt<T>(index: Int, codec: SqlCodec<T>): Result<T, SqlError> {
        match values.getOrNone(index) {
            Some(value) => codec.decode(value),
            None => Err(SqlError(SqlErrorKind.MissingColumn, "row.readAt", "column ${index}")),
        }
    }
}

/// Text and bound inputs are handled independently by the driver's SQL dialect.
pub struct Query(
    /// SQL text with placeholders appropriate for the database.
    pub val text: String,
    /// Values to bind separately from the SQL text.
    pub val parameters: FrozenList<Value> = FrozenList<Value>([]),
    /// Retain the cursor across result-set boundaries for explicit `Rows.nextResult` calls.
    pub val multipleResults: Bool = false,
)

/// Completion information reported by a driver's execution operation.
pub struct ExecResult(
    /// Affected row count, when the driver can determine it.
    pub val affected: Int?,
    /// Driver-reported generated identifier, when available.
    pub val generatedId: Value? = None,
)
