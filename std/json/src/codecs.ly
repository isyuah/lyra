import std.collections.{HashMap, stringMap}
import std.decimal.{Decimal}

/// 由类型提供的默认 JSON 映射。需要预设映射的泛型方法可用它约束类型实参。
pub trait JsonMapped {
    /// 返回类型的默认 JSON 映射。
    static fn jsonCodec(): JsonCodec<Self>
}

attached String {
    /// 默认使用 JSON 字符串表示文本。
    pub static fn jsonCodec(): JsonCodec<String> { jsonCodecString() }
}

attached Char {
    /// 默认使用含一个 Unicode 标量的 JSON 字符串。
    pub static fn jsonCodec(): JsonCodec<Char> { jsonCodecChar() }
}

attached Bool {
    /// 默认使用 JSON 布尔值。
    pub static fn jsonCodec(): JsonCodec<Bool> { jsonCodecBool() }
}

attached Unit {
    /// 默认使用 JSON `null`。
    pub static fn jsonCodec(): JsonCodec<Unit> { jsonCodecUnit() }
}

attached Int {
    /// 默认使用有符号 64 位 JSON 整数。
    pub static fn jsonCodec(): JsonCodec<Int> { jsonCodecInt() }
}

attached Int8 {
    /// 使用带 `Int8` 范围检查的默认整数映射。
    pub static fn jsonCodec(): JsonCodec<Int8> { jsonCodecInt8() }
}

attached Int16 {
    /// 使用带 `Int16` 范围检查的默认整数映射。
    pub static fn jsonCodec(): JsonCodec<Int16> { jsonCodecInt16() }
}

attached Int32 {
    /// 使用带 `Int32` 范围检查的默认整数映射。
    pub static fn jsonCodec(): JsonCodec<Int32> { jsonCodecInt32() }
}

attached UInt8 {
    /// 使用带 `UInt8` 范围检查的默认整数映射。
    pub static fn jsonCodec(): JsonCodec<UInt8> { jsonCodecUInt8() }
}

attached UInt16 {
    /// 使用带 `UInt16` 范围检查的默认整数映射。
    pub static fn jsonCodec(): JsonCodec<UInt16> { jsonCodecUInt16() }
}

attached UInt32 {
    /// 使用带 `UInt32` 范围检查的默认整数映射。
    pub static fn jsonCodec(): JsonCodec<UInt32> { jsonCodecUInt32() }
}

attached UInt {
    /// 使用能保留完整 `UInt64` 范围的默认整数映射。
    pub static fn jsonCodec(): JsonCodec<UInt64> { jsonCodecUInt64() }
}

attached Float32 {
    /// 默认将有限单精度浮点值映射为 JSON 数字。
    pub static fn jsonCodec(): JsonCodec<Float32> { jsonCodecFloat32() }
}

attached Float64 {
    /// 默认将有限双精度浮点值映射为 JSON 数字。
    pub static fn jsonCodec(): JsonCodec<Float64> { jsonCodecFloat64() }
}

attached List<T: JsonMapped> {
    /// 默认按顺序写出 JSON 数组，每项使用元素类型的默认映射。
    pub static fn jsonCodec(): JsonCodec<List<T>> { jsonCodecList(T.jsonCodec()) }
}

/// 可组合的静态 JSON 映射，用于在 Lyra 值与 JSON 节点之间转换。
pub struct JsonCodec<T>(val writeValue: (T, String) -> Result<JsonValue,String>, val readValue: (JsonValue, String) -> Result<T,String>) {
    /// 将应用值构造成 JSON 节点，写入失败时返回带路径的错误。
    pub fn write(value: T, path: String = "$"): Result<JsonValue,String> {
        val node = writeValue(value, path)?
        if node.missing() { Err(path + ": missing value") } else { Ok(node) }
    }

    /// 从根路径构造并编码一个完整 JSON 值；写入失败时抛出 `Exception`。
    pub fn encode(value: T): String {
        match write(value) { Ok(node) => node.encode(), Err(error) => throw Exception(error) }
    }
    /// 解码一个已解析节点，使用 `path` 标记诊断位置，并保留节点的未知字段策略。
    pub fn read(value: JsonValue, path: String = "$"): Result<T,String> { readValue(value, path) }

    /// 解析完整 JSON 并从根路径 `$` 解码；默认拒绝未知字段。
    pub fn decode(text: String): Result<T,String> { read(parseJson(text)?, "$") }
    /// 解析完整 JSON，组合解码时忽略未知字段，已知字段仍照常检查。
    pub fn decodeIgnoringUnknownFields(text: String): Result<T,String> {
        read((parseJson(text)?).ignoringUnknownFields(), "$")
    }
}

/// 从节点写入和读取闭包构造映射。两个闭包都接收当前诊断路径。
pub fn jsonCodec<T>(write: (T, String) -> Result<JsonValue,String>, read: (JsonValue, String) -> Result<T,String>): JsonCodec<T> {
    JsonCodec(write, read)
}

/// JSON 字符串映射，自动转义，不接受其他节点种类。
pub fn jsonCodecString(): JsonCodec<String> { jsonCodec<String>((value, _) => { Ok(jsonString(value)) }, (node, path) => { node.readString(path) }) }
/// 把 `Char` 编码为恰含一个 Unicode 标量的 JSON 字符串。
pub fn jsonCodecChar(): JsonCodec<Char> { jsonCodec<Char>((value, _) => { Ok(jsonString(value.toString())) }, (node, path) => { node.readChar(path) }) }
/// 映射有符号 64 位 JSON 整数，不接受小数或字符串。
pub fn jsonCodecInt(): JsonCodec<Int> { jsonCodec<Int>((value, _) => { Ok(jsonInt(value)) }, (node, path) => { node.readInt(path) }) }
/// 同 `Int` 的整数表示，在解码错误中使用 `Int64` 名称。
pub fn jsonCodecInt64(): JsonCodec<Int64> { jsonCodec<Int64>((value, _) => { Ok(jsonInt(value)) }, (node, path) => { node.readInt64(path) }) }
/// 编码为 JSON 整数；解码检查 `Int8` 范围。
pub fn jsonCodecInt8(): JsonCodec<Int8> { jsonCodec<Int8>((value, _) => { Ok(jsonInt(value)) }, (node, path) => { node.readInt8(path) }) }
/// 编码为 JSON 整数；解码检查 `Int16` 范围。
pub fn jsonCodecInt16(): JsonCodec<Int16> { jsonCodec<Int16>((value, _) => { Ok(jsonInt(value)) }, (node, path) => { node.readInt16(path) }) }
/// 编码为 JSON 整数；解码检查 `Int32` 范围。
pub fn jsonCodecInt32(): JsonCodec<Int32> { jsonCodec<Int32>((value, _) => { Ok(jsonInt(value)) }, (node, path) => { node.readInt32(path) }) }
/// 编码为非负 JSON 整数；解码检查 `UInt8` 范围。
pub fn jsonCodecUInt8(): JsonCodec<UInt8> { jsonCodec<UInt8>((value, _) => { Ok(jsonInt(value)) }, (node, path) => { node.readUInt8(path) }) }
/// 编码为非负 JSON 整数；解码检查 `UInt16` 范围。
pub fn jsonCodecUInt16(): JsonCodec<UInt16> { jsonCodec<UInt16>((value, _) => { Ok(jsonInt(value)) }, (node, path) => { node.readUInt16(path) }) }
/// 编码为非负 JSON 整数；解码检查 `UInt32` 范围。
pub fn jsonCodecUInt32(): JsonCodec<UInt32> { jsonCodec<UInt32>((value, _) => { Ok(jsonInt(value)) }, (node, path) => { node.readUInt32(path) }) }
/// 映射完整范围的无符号 64 位整数，数字以十进制字面量写出。
pub fn jsonCodecUInt64(): JsonCodec<UInt64> { jsonCodec<UInt64>((value, _) => { Ok(jsonUInt(value)) }, (node, path) => { node.readUInt64(path) }) }
/// 在 `Decimal` 和精确 JSON 数字之间转换。
pub fn jsonCodecDecimal(): JsonCodec<Decimal> { jsonCodec<Decimal>((value, _) => { Ok(jsonDecimal(value)) }, (node, path) => { node.readDecimal(path) }) }
/// 映射 JSON 原生布尔值，不做数字或字符串转换。
pub fn jsonCodecBool(): JsonCodec<Bool> { jsonCodec<Bool>((value, _) => { Ok(jsonBool(value)) }, (node, path) => { node.readBool(path) }) }
/// 映射有限单精度浮点值；读取整数或小数，检查是否溢出为无穷大。
pub fn jsonCodecFloat32(): JsonCodec<Float32> {
    jsonCodec<Float32>((value, path) => {
        if !lyraJsonIsFinite(value) { return Err(path + ": cannot encode a non-finite Float32") }
        Ok(JsonValue(lyraJsonFloat32(value), true))
    }, (node, path) => { node.readFloat32(path) })
}
/// 映射有限双精度浮点值；读取整数或小数，编码拒绝 NaN 和无穷大。
pub fn jsonCodecFloat64(): JsonCodec<Float64> {
    jsonCodec<Float64>((value, path) => {
        if !lyraJsonIsFinite(value) { return Err(path + ": cannot encode a non-finite Float64") }
        Ok(JsonValue(lyraJsonFloat(value), true))
    }, (node, path) => { node.readFloat64(path) })
}
/// 把 `Unit` 映射为 JSON `null`；缺失节点和其他值都不是 `Unit`。
pub fn jsonCodecUnit(): JsonCodec<Unit> {
    jsonCodec<Unit>((value, _) => { Ok(jsonNull()) }, (node, path) => { if node.isNull() { Ok({}) } else { Err(path + ": expected null") } })
}

/// 用显式 `null` 表示 `None`，非空节点交给元素映射；缺失不是 `null`。
pub fn jsonCodecNullable<T>(element: JsonCodec<T>): JsonCodec<Option<T>> {
    jsonCodec<Option<T>>((value, path) => { match value { None => Ok(jsonNull()), Some(item) => element.write(item, path) } },
                         (node, path) => { if node.isNull() { Ok(None) } else { Ok(Some(element.read(node, path)?)) } })
}

/// 将缺失字段解码成 `None`，有值的字段（含 `null`）交给元素映射。直接编码 `None` 会输出 `null`，不会删除字段。
pub fn jsonCodecOptionalField<T>(element: JsonCodec<T>): JsonCodec<Option<T>> {
    jsonCodec<Option<T>>((value, path) => { match value { None => Ok(jsonNull()), Some(item) => element.write(item, path) } },
                         (node, path) => { if node.missing() { Ok(None) } else { Ok(Some(element.read(node, path)?)) } })
}

/// 按顺序把列表映射为 JSON 数组；元素错误路径包含零基数组下标。
pub fn jsonCodecList<T>(element: JsonCodec<T>): JsonCodec<List<T>> {
    jsonCodec<List<T>>((items, path) => {
        val output = jsonArray()
        for index in 0..<items.size {
            output.add(element.write(items[index], path + "[" + intText(index) + "]")?);
        }
        Ok(output.build())
    }, (node, path) => {
        if !node.isArray() { return Err(path + ": expected array") }
        val items: List<T> = []
        for index in 0..<node.size() { items.add(element.read(node.item(index), path + "[" + intText(index) + "]")?) }
        Ok(items)
    })
}

fn taggedJson(tag: String, value: JsonValue): JsonValue {
    jsonObject().put("tag", jsonString(tag)).put("value", value).build()
}

/// 以 `tag` 区分 `None` 和 `Some`；`Some` 用 `value` 保存载荷，可保留多层可选值的状态。
pub fn jsonCodecOption<T>(element: JsonCodec<T>): JsonCodec<Option<T>> {
    jsonCodec<Option<T>>((value, path) => {
        match value {
            None => Ok(jsonObject().put("tag", jsonString("None")).build()),
            Some(item) => Ok(taggedJson("Some", element.write(item, path + ".value")?)),
        }
    }, (node, path) => {
        val tag = readTag(node, path)?
        match tag {
            "None" => { checkFields(node, ["tag"], path)?; Ok(None) },
            "Some" => Ok(Some(element.read(readTaggedValue(node, path)?, path + ".value")?)),
            _ => Err(path + ".tag: unknown Option tag " + quoteJson(tag)),
        }
    })
}

/// 用对象的 `tag` 标记 `Ok` 或 `Err`，用各自的映射读写 `value` 载荷。
pub fn jsonCodecResult<T,E>(success: JsonCodec<T>, failure: JsonCodec<E>): JsonCodec<Result<T,E>> {
    jsonCodec<Result<T,E>>((value, path) => {
        match value {
            Ok(item) => Ok(taggedJson("Ok", success.write(item, path + ".value")?)),
            Err(error) => Ok(taggedJson("Err", failure.write(error, path + ".value")?)),
        }
    }, (node, path) => {
        val tag = readTag(node, path)?
        val itemPath = path + ".value"
        match tag {
            "Ok" => Ok(Ok(success.read(readTaggedValue(node, path)?, itemPath)?)),
            "Err" => Ok(Err(failure.read(readTaggedValue(node, path)?, itemPath)?)),
            _ => Err(path + ".tag: unknown Result tag " + quoteJson(tag)),
        }
    })
}

/// 把字符串键映射为 JSON 对象的字面键；字段值使用元素映射，不保证输出字段顺序。
pub fn jsonCodecStringMap<T>(element: JsonCodec<T>): JsonCodec<HashMap<String,T>> {
    jsonCodec<HashMap<String,T>>((map, path) => {
        val object = jsonObject()
        for entry in map.entries() {
            object.put(entry.key, element.write(entry.value, path + keyPath(entry.key))?);
        }
        Ok(object.build())
    }, (node, path) => {
        if !node.isObject() { return Err(path + ": expected object") }
        val map = stringMap<T>()
        for index in 0..<node.size() {
            val key = node.key(index)
            map.put(key, element.read(node.fieldAt(index), path + keyPath(key))?);
        }
        Ok(map)
    })
}
