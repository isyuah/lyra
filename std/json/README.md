# `std.json` 与 `#derive(Json)`

在有 `lyra.json` 的包中，用 `#derive(Json)` 为结构体或枚举生成 `toJson()`、`fromJson(text)`、`fromJsonIgnoringUnknownFields(text)` 和 `jsonCodec()`。生成的成员默认在定义模块可见。

```lyra
#derive(Json)
struct User(pub val id: Int, [jsonName("display-name")] pub val name: String)

fn main(): Unit {
    val text = User(7, "Ada").toJson()
    match User.fromJson(text) {
        Ok(user) => print(user.name),
        Err(reason) => print(reason),
    }
}
```

这里编码得到 `{"id":7,"display-name":"Ada"}`。解码只认 `display-name`，Lyra 代码仍访问 `user.name`。两个字段最终映射到同一个键（无论是否都写了标记）会在 `#derive(Json)` 处报错，不等收到数据才发现。

- 支持下表的数值类型、`String`、`Char`、`Bool`、有可见 `jsonCodec` 的嵌套类型、`List<T>` 及可空字段。字符串值和对象键中的多字节字符、引号和 NUL 都保留。派生的键名要求非空，会按 JSON 字符串规则编码。
- `Char` 在 JSON 中是恰含一个 Unicode 标量的字符串：`"🙂"`、`"\ud83d\ude42"`、`"\u0000"` 都能解码；`""`、`"ab"`、数字 `65` 和由 `e` 加组合重音构成的 `"e\u0301"` 会报字段路径错误。解码不做 Unicode 归一化。
- `User.fromJson(text)` 默认拒绝未知键。`User.fromJsonIgnoringUnknownFields(text)` 在整个对象树中忽略额外键，包括列表里的嵌套对象。已知字段按类型和必填要求校验，重复键和无效 JSON 均报错。
- 错误路径使用输入中的键名：普通标识符用点号，其余键用方括号包住 JSON 字符串，如 `$.users[2]["display-name"]: expected String`。`$["user.name"]` 指一个带点的键，而 `$.user.name` 指两层对象。
- 对每个 `struct`，解码器先读取公开字段，再按声明顺序求缺键字段的构造默认值。默认表达式可引用前面已确定的字段，各执行一次。显式 `null` 只由字段类型解释，例如必填 `Int` 收到 `null` 会报字段路径错误。
- 若声明 `pub val name: String? = "guest"`，`{}` 解为 `"guest"`，`{"name":null}` 解为 `None`。编码这个 `None` 会写 `null`。单层可空字段没有默认值，或默认值直接写 `None` / `null` 时，编码 `None` 会省略键。其他默认表达式一律按可能产生非空值处理，编码不执行该表达式。
- `Option<T?>` 在没有默认值或默认值直接写 `None` / `null` 时区分三种状态：缺键得到 `None`，显式 `null` 得到 `Some(None)`，非空值得到 `Some(Some(value))`。这种字段若使用其他默认表达式，或字段有第三层可空类型，须手写映射。
- 私有字段必须有显式默认值。解码时由默认值初始化，编码时省略，类型可以没有 JSON 编解码实现。输入中的私有字段名按未知键处理。自动派生面向 `struct` 和 `enum`，`class` 身份图需手写映射。
- 处理结构不固定的 JSON 时，可导入 `std.json.{JsonKind, parseJson}`。`parseJson(text)` 返回 `Result<JsonValue,String>`，用 `value.kind()` 按 `JsonKind` 分派节点。`Missing` 表示缺键或数组越界，`Null` 表示显式空值，整数、小数和指数表示统一归为 `Number`。`isObject()`、`isArray()`、`missing()` 和 `isNull()` 可用于单项判断。
- 用 `size()`、`key(index)` 和 `fieldAt(index)` 按插入顺序遍历对象，或用 `field(name)` 通过键索引查找。用 `size()` 和 `item(index)` 遍历数组。用 `readString(path)`、`readChar(path)`、`readBool(path)` 或 `read` 加数值类型名（如 `readUInt16(path)`、`readFloat32(path)`）读取标量。
- `==` 和 `equals` 按 JSON 内容比较，忽略对象键的顺序和解码视图的未知字段策略。数组按顺序比较，数字按精确数值比较。`hashCode` 遵循相同语义，可将 `JsonValue` 用作 `HashMap` 的键或 `HashSet` 的元素。
- 手写 codec 的 `read` 回调可以把 `value.field(name)`、`value.item(index)` 交给其他解码器。子节点继承当前视图的策略。若手动遍历未知键，按 `value.rejectsUnknownFields` 决定是否报错。`value.ignoringUnknownFields()` 返回采用宽松策略的视图。

### 构造动态 JSON

```lyra
import std.json.{jsonArray}
import std.json.{jsonInt}
import std.json.{jsonNull}
import std.json.{jsonObject}
import std.json.{jsonString}

fn main(): Unit {
    val rows = jsonArray().add(jsonInt(7)).add(jsonNull()).build()
    val report = jsonObject().put("title", jsonString("统计")).put("rows", rows).build()
    print(report.encode(pretty: true))
}
```

- `put(key, value)` 和 `add(value)` 修改构造器并返回自身；`build()` 返回独立的不可变 `JsonValue` 快照。后续修改同一个构造器时，已有快照保持原样。对象保持插入顺序，写入同一键时替换原位置的值。
- `jsonString`、`jsonInt`、`jsonUInt`、`jsonFloat`、`jsonBool`、`jsonNull` 创建标量，可与 `parseJson` 得到的节点混用。`jsonInt` 和 `jsonUInt` 分别保留有符号和无符号 64 位整数的精度。空字符串和含 NUL 的字符串均可作键，编码时 NUL 写作 `\u0000`。
- `JsonValue.encode()` 默认紧凑输出，`pretty: true` 用两个空格缩进。读取缺失字段或越界数组项得到的是 Missing，不是 `jsonNull()`；把 Missing 插入容器或直接编码会抛出 `Exception`。`jsonFloat` 拒绝 NaN 和无穷；编码拒绝超过解析器的 128 层嵌套上限。

### 通过流读写 JSON

`readJson(reader)` 和 `readJsonAsync(reader)` 逐块读取一个 UTF-8 文档，检查根值之后的内容直到 EOF，然后返回 `JsonValue`。通过 `maxBytes` 控制输入总字节数，空白计入上限，默认 16 MiB。`buffer` 可传入调用方的非空 `ByteBuffer`，该次读取独占暂存区。需要类型化解码时，用 `codec.read(node, "$")` 读取返回的节点。

`writeJson(writer, node)` 和 `writeJsonAsync(writer, node)` 逐块编码并写入，支持同样的 `maxBytes`、`buffer` 和 `pretty`。成功返回写入总字节数。发生错误时 `TransferFailure.count` 是目标确认收到的前缀长度，`uncertain` 表示目标可能额外收到字节。输出超过限额时，写到限额即返回失败。读写过程都由调用方管理流的生命周期。

### 跨包复用编解码器

用 `#derive(Json, public)` 公开派生成员，或用 `#derive(Json, export toJson, fromJson, jsonCodec)` 公开指定的成员。消费方导入类型即可调用这些方法。公开工厂也可以提供命名的线格式。

```lyra
import std.json.{JsonCodec}

#derive(Json, public)
pub struct User(pub val name: String)

pub fn userWire(): JsonCodec<User> { User.jsonCodec() }
```

嵌套派生按字段实际类型查找 codec，支持类型别名和重导出。这里的 `Article` 默认使用 `Author.jsonCodec()`。字段标记 `[jsonCodec("userFormat")]` 可以为每个 `Author` 元素选用命名工厂。

```lyra
import models.{User as Author}

#derive(Json)
struct Article(pub val authors: List<Author?>)
```

`JsonCodec<T>.write(value, path)` 返回 `Result<JsonValue,String>`，可将节点直接交给构造器或 `writeJson`。`encode(value)` 在根路径构造节点并转成 JSON 文本，写入失败会抛出 `Exception`。`read(node, path)` 直接解码已有节点，继承它的未知键策略。`write` 和 `read` 的默认路径都是 `$`，嵌套字段或数组项会补上各自的路径，例如 `$.authors[1]`。`decode(text)` 从 `$` 开始严格解码，`decodeIgnoringUnknownFields(text)` 允许未知键。

手写格式用 `std.json.jsonCodec<T>(write, read)` 创建编解码器。`write` 的签名为 `(T, String) -> Result<JsonValue,String>`，`read` 的签名为 `(JsonValue, String) -> Result<T,String>`。两个回调都接收诊断路径。字段标记指定的工厂须按零参数调用并返回该字段最内层元素的 `JsonCodec<T>`，编译时检查类型。

派生类型可以直接声明 `JsonValue` 字段或枚举载荷。`JsonValue.jsonCodec()` 会传递节点本身，允许显式 `null`，缺失值会返回带路径的错误。派生类型也可以声明 `std.decimal.Decimal` 字段，或通过 `jsonCodecDecimal()` 显式组合精确数字的 codec。

### 组合编解码器

`jsonCodecList(User.jsonCodec())` 处理 `List<User>`，`jsonCodecStringMap(User.jsonCodec())` 处理 `HashMap<String,User>`。`jsonCodecString()`、`jsonCodecInt()` 等可充当叶子 codec。`jsonCodecResult(jsonCodecInt(), jsonCodecString())` 使用带 `tag` 和 `value` 的对象区分 `Ok` 与 `Err`。

显式 `jsonCodecOption(element)` 使用 `{"tag":"None"}` 或 `{"tag":"Some","value":…}`。这样即使 `element` 自己可空，也能无损区分 `None` 和 `Some(None)`；它与 Struct 派生中省略字段／使用 `null` 的约定不同。列表路径使用 `[index]`，Map 路径使用键，标签载荷路径使用 `.value`。Map 不限制输入键集合，严格/宽松策略会传给每个值。

泛型派生按声明顺序接收各类型实参的 codec，例如 `Page<String>.jsonCodec(jsonCodecString())`。当所有类型实参都满足 `JsonMapped` 时，可用零参 `Page<User>.jsonCodec()`，也可省略其他派生成员的 codec 实参。`JsonMapped` 要求可见的 `static fn jsonCodec(): JsonCodec<Self>`。`std.json` 为 `String`、`Char`、`Bool`、`Unit`、定宽整数和浮点数提供默认工厂。`List<T>` 在 `T` 满足 `JsonMapped` 时也满足该约束，可以写 `Page<List<Int>>.jsonCodec()`。`Page<T>` 自身可存放任意 `T`。

派生枚举 `enum Status { Active, Banned(String), Retry(Int, String) }` 分别编码为 `{"tag":"Active"}`、`{"tag":"Banned","value":"…"}` 或 `{"tag":"Retry","value":[3,"…"]}`。枚举载荷、`Result` 和字符串键 `HashMap` 可组合带标签的 Option codec。

### 数值怎样映射

| Lyra 字段类型 | 接受的 JSON 输入与失败行为 |
|---|---|
| `Int8`、`Int16`、`Int32`、`Int`/`Int64`、`UInt8`、`UInt16`、`UInt32`、`UInt`/`UInt64` | 只接受不带小数点或指数的 JSON 整数，不把 `1.0`、`1e0` 或字符串 `"1"` 当成整数。落在目标类型范围外返回带路径的 `Err`，如 `$.rows[0]: out of range for UInt8`。 |
| `Float`/`Float64`、`Float32` | 接受 JSON 数字，直接按目标精度舍入。过大而舍入成无穷时返回带路径的 `Err`，很小的数可舍入成次正规数或带符号的零。 |
| `std.decimal.Decimal` | 保留 JSON 数字的精确十进制系数和标度。 |

完整文本和流式解析均保留精确十进制数，可读写超出机器整数和浮点范围的 JSON 数字。`node.readDecimal(path)` 返回 `std.decimal.Decimal`，可用 `compareNumeric` 比较数值、用 `isMultipleOf` 判断精确倍数。用 `jsonDecimal(value)` 将 `Decimal` 构造成节点。解析时要求小数位数减去字面量指数后的标度能用 `Int` 表示，定宽数值类型的范围在读取时检查。

`node.isInteger()` 按数学值判断整数，因此 `1.0`、`1e0` 和 `1` 都返回 `true`。`readInt` 等定宽整数入口继续要求整数字面量。

有限浮点按其自身精度写出可往返的十进制，整数值的浮点保留小数或指数语法，`-0.0` 保留符号。`toJson()` 遇到 NaN 或正负无穷会抛可捕获的 `Exception`。手写编码时用 `float32Text(value)`、`float64Text(value)` 遵守同一规则。解码失败返回 `Result.Err`。

从文本解析后重新编码时，小数、指数和超出定宽整数范围的数保留输入字面量。`jsonFloat` 则使用生成的可往返十进制值参与精确比较。

[标准派生器](../meta/macros/derive.ly)本身用 Lyra 编写，根据实际声明生成代码，与手写函数一起做名称解析和静态检查。运行时静态链接 Jansson，用于浮点数的十进制转换。
