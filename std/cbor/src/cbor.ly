extern fn lyraCborScalar(kind: Int, argument: UInt64): ManagedHandle;
extern fn lyraCborFloat(value: Float64): ManagedHandle;
extern fn lyraCborBytes(value: Bytes): ManagedHandle;
extern fn lyraCborText(value: String): ManagedHandle;
extern fn lyraCborCompound(kind: Int, argument: UInt64, size: Int): ManagedHandle;
extern fn lyraCborSet(container: ManagedHandle, index: Int, value: ManagedHandle): Unit;
extern fn lyraCborCheckMap(map: ManagedHandle): ManagedHandle;
extern fn lyraCborKind(value: ManagedHandle): Int;
extern fn lyraCborSize(value: ManagedHandle): Int;
extern fn lyraCborArgument(value: ManagedHandle): UInt64;
extern fn lyraCborNumber(value: ManagedHandle): Float64;
extern fn lyraCborContent(value: ManagedHandle): Bytes;
extern fn lyraCborStringContent(value: ManagedHandle): String;
extern fn lyraCborChild(value: ManagedHandle, index: Int): ManagedHandle;
extern fn lyraCborParse(value: Bytes, maxBytes: Int, maxItems: Int, maxDepth: Int): ManagedHandle;
extern fn lyraCborEncode(value: ManagedHandle, maxBytes: Int, maxItems: Int, maxDepth: Int, deterministic: Bool): ManagedHandle;

/// 单个 RFC 8949 数据项的资源上限。根级的深度为零，标签也占一层。
pub struct CborLimits(
    /// 一个完整数据项的最大编码字节数，包含头部和不定长结束字节。
    pub val maxBytes: Int = 16777216,
    /// 最大数据项数，包含根、容器、映射的键和值及标签。不定长字符串的分块合计为一个数据项。
    pub val maxItems: Int = 1048576,
    /// 允许的最大零基深度，范围为 `0` 至 `128`。数组、映射和标签内容的深度比其所在项多一层。
    pub val maxDepth: Int = 128,
) {}

fn checkLimits(limits: CborLimits): Unit {
    if limits.maxBytes < 1 || limits.maxItems < 1 || limits.maxDepth < 0 || limits.maxDepth > 128 {
        throw BoundsError("invalid CBOR resource limits")
    }
}

/// CBOR 语法、资源限制、缓冲区或类型映射错误的分类。
pub enum CborErrorKind {
    /// 数据项的编码结构无效，或根数据项之后仍有字节。
    Malformed,
    /// 输入已结束，仍缺少完整的数据项或结束字节。
    Truncated,
    /// 文本字符串或不定长文本中的某个分块含无效 UTF-8。
    InvalidUtf8,
    /// 映射包含按 CBOR 泛型数据模型等价的键。
    DuplicateKey,
    /// 输入或输出超过字节数或数据项数上限。
    Limit,
    /// 数据项超过允许的嵌套深度。
    Depth,
    /// 暂存区中的字节范围正被其他操作占用。
    Busy,
    /// 数据项的种类与 codec 预期的类型不符。
    TypeMismatch,
    /// 数据项的值超出目标类型或格式允许的范围。
    OutOfRange,
}

/// 解析错误携带零基字节位置，类型映射错误携带字段路径。
pub struct CborError(
    /// 可用于程序分支的错误分类。
    pub val kind: CborErrorKind,
    /// 具体的失败原因。
    pub val detail: String,
    /// 从数据项开头计算的零基字节位置。截断时指向输入末尾；编码时表示已生成的前缀长度。
    pub val byteOffset: Int? = None,
    /// 类型映射内的字段或数据项路径，默认根路径为 `$`。
    pub val path: String? = None,
) {
    /// 格式化失败原因，并在有位置时附上字节偏移或字段路径。
    pub fn message(): String {
        if let Some(offset) = byteOffset { return "CBOR byte ${offset}: ${detail}" }
        if let Some(location) = path { return "${location}: ${detail}" }
        "CBOR: ${detail}"
    }
}

fn failure(value: ManagedHandle): CborError {
    val kind = match lyraCborArgument(value) {
        1 => CborErrorKind.Truncated, 2 => CborErrorKind.InvalidUtf8, 3 => CborErrorKind.DuplicateKey,
        4 => CborErrorKind.Limit, 5 => CborErrorKind.Depth, 6 => CborErrorKind.Busy,
        _ => CborErrorKind.Malformed,
    }
    val offset = lyraCborSize(value)
    CborError(kind, lyraCborStringContent(value), if offset < 0 { None } else { Some(offset) })
}

/// CBOR 泛型数据模型的值种类。布尔、null 和 undefined 是 Simple 的预定义取值。
pub enum CborKind {
    /// `0` 至 `2^64 - 1` 的原生非负整数。
    Unsigned,
    /// `-2^64` 至 `-1` 的原生负整数，编码参数为 `-1 - 值`。
    Negative,
    /// 任意字节组成的二进制字符串。
    Bytes,
    /// 用 UTF-8 编码的 Unicode 文本。
    Text,
    /// 按顺序排列的 CBOR 数据项。
    Array,
    /// 键唯一的 CBOR 键值对集合。
    Map,
    /// 由无符号标签编号及一个内容项组成的值。
    Tag,
    /// CBOR 简单值，包括布尔、`null` 和 `undefined`。
    Simple,
    /// IEEE 754 浮点数据项，读取时可取得 `Float64`。
    Float,
}

/// 一个不可变 CBOR 值。读取保留整数精度、字符串种类和标签内容。
pub struct CborValue(val handle: ManagedHandle) {
    /// 返回该数据项在 CBOR 泛型数据模型中的种类。
    pub fn kind(): CborKind {
        match lyraCborKind(handle) {
            1 => CborKind.Unsigned, 2 => CborKind.Negative, 3 => CborKind.Bytes, 4 => CborKind.Text,
            5 => CborKind.Array, 6 => CborKind.Map, 7 => CborKind.Tag, 8 => CborKind.Simple, _ => CborKind.Float,
        }
    }

    /// 取原生非负整数，范围为 `0` 到 `UInt64` 的最大值。
    pub fn unsigned(): UInt64? { if kind() == CborKind.Unsigned { Some(lyraCborArgument(handle)) } else { None } }
    /// 取负整数的原始幅值 `n`，数学值为 `-1 - n`，最小可表示 `-2^64`。
    pub fn negativeArgument(): UInt64? { if kind() == CborKind.Negative { Some(lyraCborArgument(handle)) } else { None } }
    /// 当原生整数可表示为有符号 64 位整数时返回转换结果。
    pub fn integer(): Int? {
        match kind() {
            Unsigned => lyraCborArgument(handle).toInt64Checked(),
            Negative => match lyraCborArgument(handle).toInt64Checked() { Some(value) => Some(-1 - value), None => None },
            _ => None,
        }
    }

    /// 取得字节串；其他种类返回 `None`。
    pub fn bytes(): Bytes? { if kind() == CborKind.Bytes { Some(lyraCborContent(handle)) } else { None } }
    /// 取得文本串；其他种类返回 `None`。
    pub fn text(): String? { if kind() == CborKind.Text { Some(lyraCborStringContent(handle)) } else { None } }
    /// 取得以 `Float64` 表示的浮点值，含无穷、NaN 和带符号的零；其他种类返回 `None`。
    pub fn float(): Float64? { if kind() == CborKind.Float { Some(lyraCborNumber(handle)) } else { None } }
    /// 取得简单值的原始编号；其他种类返回 `None`。
    pub fn simple(): UInt8? { if kind() == CborKind.Simple { lyraCborArgument(handle).toUInt8Checked() } else { None } }
    /// 将简单值 `20` 和 `21` 分别读为 `false` 和 `true`；其他值返回 `None`。
    pub fn bool(): Bool? { match simple() { Some(20) => Some(false), Some(21) => Some(true), _ => None } }
    /// 判断数据项是否为 CBOR `null`（简单值 `22`）。
    pub fn isNull(): Bool { simple() == Some(22) }
    /// 判断数据项是否为 CBOR `undefined`（简单值 `23`）。
    pub fn isUndefined(): Bool { simple() == Some(23) }

    /// 返回数组项数或映射中的键值对数，其他种类返回零。
    pub fn size(): Int {
        match kind() { Array => lyraCborSize(handle), Map => lyraCborSize(handle) / 2, _ => 0 }
    }

    /// 按零基索引取数组元素；越界或值为其他种类时返回 `None`。
    pub fn item(index: Int): CborValue? {
        if kind() != CborKind.Array || index < 0 || index >= size() { return None }
        Some(CborValue(lyraCborChild(handle, index)))
    }

    /// 按源顺序取得零基键值对；键和值都可以是任意 CBOR 数据项。
    pub fn entry(index: Int): CborEntry? {
        if kind() != CborKind.Map || index < 0 || index >= size() { return None }
        Some(CborEntry(CborValue(lyraCborChild(handle, index * 2)), CborValue(lyraCborChild(handle, index * 2 + 1))))
    }

    /// 取得标签编号；其他种类返回 `None`。
    pub fn tag(): UInt64? { if kind() == CborKind.Tag { Some(lyraCborArgument(handle)) } else { None } }
    /// 取得标签包裹的内容项；其他种类返回 `None`。
    pub fn taggedValue(): CborValue? { if kind() == CborKind.Tag { Some(CborValue(lyraCborChild(handle, 0))) } else { None } }
}

/// 一个 CBOR 键值对。组装映射时由 `cborMap` 检查键的唯一性。
pub struct CborEntry(
    /// 映射中的键，可以是任何 CBOR 数据项。
    pub val key: CborValue,
    /// 与键关联的数据项。
    pub val value: CborValue,
) {}

/// 从整个 `UInt64` 范围构造原生非负整数。
pub fn cborUInt(value: UInt64): CborValue { CborValue(lyraCborScalar(1, value)) }
/// 用原始参数 `n` 构造数学值 `-1 - n`，可表示到 `-2^64`。
pub fn cborNegative(argument: UInt64): CborValue { CborValue(lyraCborScalar(2, argument)) }
/// 将 `Int` 转成精确的原生整数，按符号选择 CBOR 整数种类。
pub fn cborInt(value: Int): CborValue {
    if value < 0 { cborNegative((-1 - value).toUInt64Checked().unwrap()) }
    else { cborUInt(value.toUInt64Checked().unwrap()) }
}

/// 构造字节串，保留输入的所有字节。
pub fn cborBytes(value: Bytes): CborValue { CborValue(lyraCborBytes(value)) }
/// 构造 CBOR 文本串，保留字符串的 UTF-8 字节。
pub fn cborText(value: String): CborValue { CborValue(lyraCborText(value)) }
/// 构造浮点数据项，保留 `Float64` 的符号和有效载荷。
pub fn cborFloat(value: Float64): CborValue { CborValue(lyraCborFloat(value)) }
/// 构造 CBOR `null`（简单值 `22`）。
pub fn cborNull(): CborValue { CborValue(lyraCborScalar(8, 22)) }
/// 构造 CBOR `undefined`（简单值 `23`）。
pub fn cborUndefined(): CborValue { CborValue(lyraCborScalar(8, 23)) }
/// 构造对应布尔值的 CBOR 简单值，`false` 为 `20`，`true` 为 `21`。
pub fn cborBool(value: Bool): CborValue { CborValue(lyraCborScalar(8, if value { 21 } else { 20 })) }

/// 构造任意有效简单值，包括尚未登记的编号；24 至 31 为保留值。
pub fn cborSimple(value: UInt8): Result<CborValue, CborError> {
    if value >= 24 && value <= 31 { return Err(CborError(CborErrorKind.OutOfRange, "simple value is reserved")) }
    Ok(CborValue(lyraCborScalar(8, value)))
}

/// 用指定编号包裹一个数据项。调用方负责遵守该标签的内容格式。
pub fn cborTag(tag: UInt64, value: CborValue): CborValue {
    val result = lyraCborCompound(7, tag, 1)
    lyraCborSet(result, 0, value.handle)
    CborValue(result)
}

/// 按列表当前顺序构造数组快照，允许空数组。
pub fn cborArray(values: List<CborValue>): CborValue {
    val result = lyraCborCompound(5, 0, values.size)
    for index in 0..<values.size { lyraCborSet(result, index, values[index].handle) }
    CborValue(result)
}

/// 保留键值对顺序并拒绝 CBOR 泛型数据模型中等价的重复键。
pub fn cborMap(entries: List<CborEntry>): Result<CborValue, CborError> {
    val result = lyraCborCompound(6, 0, entries.size * 2)
    for index in 0..<entries.size {
        lyraCborSet(result, index * 2, entries[index].key.handle)
        lyraCborSet(result, index * 2 + 1, entries[index].value.handle)
    }
    val problem = lyraCborCheckMap(result)
    if problem.isNull() { Ok(CborValue(result)) } else { Err(failure(problem)) }
}

/// 解析正好一个 RFC 8949 数据项，接受合法的不定长表示，检查 UTF-8 和重复键。
pub fn parseCbor(input: Bytes, limits: CborLimits = CborLimits()): Result<CborValue, CborError> {
    checkLimits(limits)
    val result = lyraCborParse(input, limits.maxBytes, limits.maxItems, limits.maxDepth)
    if lyraCborKind(result) == 10 { Err(failure(result)) } else { Ok(CborValue(result)) }
}

/// 按最短宽度和定长形式编码。默认用完整确定性编码的字节顺序排列每个映射的键。
pub fn encodeCbor(value: CborValue, limits: CborLimits = CborLimits(), deterministic: Bool = true): Result<Bytes, CborError> {
    checkLimits(limits)
    val result = lyraCborEncode(value.handle, limits.maxBytes, limits.maxItems, limits.maxDepth, deterministic)
    if lyraCborKind(result) == 10 { Err(failure(result)) } else { Ok(lyraCborContent(result)) }
}
