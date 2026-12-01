import std.collections.{HashMap, stringMap}

/// CBOR 数据项与业务类型间的可组合映射，读取和构造都可报告字段路径。
pub struct CborCodec<T>(val toValue: (T, String) -> Result<CborValue,CborError>, val fromValue: (CborValue, String) -> Result<T,CborError>) {
    /// 将应用值映射为 CBOR 数据项，使用 `path` 标明失败位置。
    pub fn write(value: T, path: String = "$"): Result<CborValue,CborError> { toValue(value, path) }
    /// 从已解析的数据项读取应用值，使用 `path` 标明失败位置。
    pub fn read(value: CborValue, path: String = "$"): Result<T,CborError> { fromValue(value, path) }

    /// 从根路径映射应用值并编码到字节串，应用指定的资源上限和键排序选项。
    pub fn encode(value: T, limits: CborLimits = CborLimits(), deterministic: Bool = true): Result<Bytes,CborError> {
        encodeCbor(write(value)?, limits, deterministic)
    }

    /// 按指定上限解析一个完整数据项，再从根路径解码应用值。
    pub fn decode(value: Bytes, limits: CborLimits = CborLimits()): Result<T,CborError> { read(parseCbor(value, limits)?) }
}

/// 用自定义读写函数创建 codec。两个函数都接收用于诊断的当前路径。
pub fn cborCodec<T>(write: (T, String) -> Result<CborValue,CborError>, read: (CborValue, String) -> Result<T,CborError>): CborCodec<T> {
    CborCodec(write, read)
}

fn expected(path: String, name: String): CborError { CborError(CborErrorKind.TypeMismatch, "expected " + name, path: Some(path)) }
fn outOfRange(path: String, name: String): CborError { CborError(CborErrorKind.OutOfRange, "out of range for " + name, path: Some(path)) }

/// 映射有符号 64 位整数，读取时要求是原生 CBOR 整数且检查 `Int` 范围。
pub fn cborCodecInt(): CborCodec<Int> {
    cborCodec<Int>((value, _) => { Ok(cborInt(value)) }, (node, path) => {
        if node.kind() != CborKind.Unsigned && node.kind() != CborKind.Negative { return Err(expected(path, "Int")) }
        node.integer().toResult(() => { outOfRange(path, "Int") })
    })
}

/// 映射完整范围的 `UInt64`，读取时要求是原生非负整数。
pub fn cborCodecUInt(): CborCodec<UInt64> {
    cborCodec<UInt64>((value, _) => { Ok(cborUInt(value)) }, (node, path) => {
        node.unsigned().toResult(() => {
            if node.kind() == CborKind.Negative { outOfRange(path, "UInt64") } else { expected(path, "UInt64") }
        })
    })
}

/// 将 `String` 映射为 CBOR 文本字符串。
pub fn cborCodecText(): CborCodec<String> {
    cborCodec<String>((value, _) => { Ok(cborText(value)) }, (node, path) => { node.text().toResult(() => { expected(path, "String") }) })
}

/// 将 `Bytes` 映射为 CBOR 字节字符串。
pub fn cborCodecBytes(): CborCodec<Bytes> {
    cborCodec<Bytes>((value, _) => { Ok(cborBytes(value)) }, (node, path) => { node.bytes().toResult(() => { expected(path, "Bytes") }) })
}

/// 将 `Float64` 映射为 IEEE 754 浮点数据项，读取时要求是 CBOR 浮点数。
pub fn cborCodecFloat(): CborCodec<Float64> {
    cborCodec<Float64>((value, _) => { Ok(cborFloat(value)) }, (node, path) => { node.float().toResult(() => { expected(path, "Float64") }) })
}

/// 将 `Bool` 映射为 CBOR 的布尔简单值。
pub fn cborCodecBool(): CborCodec<Bool> {
    cborCodec<Bool>((value, _) => { Ok(cborBool(value)) }, (node, path) => { node.bool().toResult(() => { expected(path, "Bool") }) })
}

/// 将 `Unit` 映射为 CBOR `null`。
pub fn cborCodecUnit(): CborCodec<Unit> {
    cborCodec<Unit>((value, _) => { Ok(cborNull()) }, (node, path) => { if node.isNull() { Ok({}) } else { Err(expected(path, "null")) } })
}

/// 按顺序将列表映射为 CBOR 数组。元素错误带零基数组索引。
pub fn cborCodecList<T>(element: CborCodec<T>): CborCodec<List<T>> {
    cborCodec<List<T>>((items, path) => {
        val result: List<CborValue> = []
        for index in 0..<items.size { result.add(element.write(items[index], "${path}[${index}]")?) }
        Ok(cborArray(result))
    }, (node, path) => {
        if node.kind() != CborKind.Array { return Err(expected(path, "array")) }
        val result: List<T> = []
        for index in 0..<node.size() { result.add(element.read(node.item(index).unwrap(), "${path}[${index}]")?) }
        Ok(result)
    })
}

/// 用空数组和单元素数组区分 None 与 Some，保留嵌套可选值的状态。
pub fn cborCodecOption<T>(element: CborCodec<T>): CborCodec<Option<T>> {
    cborCodec<Option<T>>((value, path) => {
        match value {
            None => Ok(cborArray([])),
            Some(item) => Ok(cborArray([element.write(item, path + "[0]")?])),
        }
    }, (node, path) => {
        if node.kind() != CborKind.Array || node.size() > 1 { return Err(expected(path, "empty or single-element array")) }
        if node.size() == 0 { Ok(None) } else { Ok(Some(element.read(node.item(0).unwrap(), path + "[0]")?)) }
    })
}

/// 将字符串键的 `HashMap` 映射为 CBOR 映射。错误用 `[index].key` 或 `[index].value` 指向对应项。
pub fn cborCodecStringMap<T>(element: CborCodec<T>): CborCodec<HashMap<String,T>> {
    cborCodec<HashMap<String,T>>((values, path) => {
        val entries: List<CborEntry> = []
        val items = values.entries()
        for index in 0..<items.size {
            val item = items[index]
            entries.add(CborEntry(cborText(item.key), element.write(item.value, "${path}[${index}].value")?));
        }
        cborMap(entries)
    }, (node, path) => {
        if node.kind() != CborKind.Map { return Err(expected(path, "map")) }
        val result = stringMap<T>()
        for index in 0..<node.size() {
            val entry = node.entry(index).unwrap()
            val key = entry.key.text().toResult(() => { expected("${path}[${index}].key", "String") })?
            result.put(key, element.read(entry.value, "${path}[${index}].value")?);
        }
        Ok(result)
    })
}
