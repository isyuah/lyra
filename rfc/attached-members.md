# Lyra RFC：attached 成员与静态 trait 方法

**状态：已实现。**

**范围：** 类型装饰器生成 inherent 成员、trait 静态方法、声明宏的 `export` / `public` 授权，以及 `#derive(Json)` / `#derive(Toml)` 的派生入口迁移。下游 SQL 查询层的 `FromRow` 作为验收样例，不属于 Lyra 标准库。

## 摘要

当前 `#derive(Json)` 和 `#derive(Toml)` 生成模块私有的自由函数，例如 `encodeUser`、`decodeUser`、`jsonCodecUser()`。这些函数不是类型的成员，跨模块使用时必须额外导入生成的符号；类型也无法因为派生而满足 trait，因为 Lyra 的结构约束只检查类型已有的成员，而类型装饰器不能修改目标类型。

本 RFC 增加两项语言能力，并用它们统一标准派生：

1. **`attached` 声明**：在类型定义模块内给类型附加 inherent 成员。它不是 trait impl，不声明实现关系；只让类型拥有成员，因而参与结构约束。不能加字段、`var` 存储或 `init`。
2. **trait 静态方法**：trait 可以声明 `static fn`，泛型代码通过 `T.fromRow(...)` 一类调用静态分派，不需要运行时字典。

声明宏的公开 API 授权同时扩展为：

- `export name, name, ...`：最小授权，只放行点名的生成物；
- `public` 一次性授权本次宏展开为被标注类型生成的 `pub` attached 成员。内置和第三方声明宏适用同一条规则。模块级生成物需用 `export` 点名。

随后把 `#derive(Json)` / `#derive(Toml)` 迁移到 attached 成员，删除旧的生成自由函数，并更新标准库、示例、文档和测试。

## 动机

### 现在的派生形态

```lyra
#derive(Json)
pub struct User {
    pub id: Int
    pub name: String
}
```

当前在类型所在模块生成：

```lyra
fn encodeUser(value: User): String { ... }
fn decodeUser(text: String): Result<User, String> { ... }
fn decodeUserIgnoringUnknownFields(text: String): Result<User, String> { ... }
fn jsonCodecUser(): JsonCodec<User> { ... }
```

这些名字默认模块私有。跨模块使用时，文档建议再包一层公开工厂：

```lyra
pub fn userWire(): JsonCodec<User> { jsonCodecUser() }
```

### 问题

- 自由函数不是 `User` 的成员，`User` 不会因为派生而满足任何 trait；
- `extension` 可以加方法，但扩展是按组导入的，且明确不改变类型能满足的结构约束；
- 类型装饰器不能修改目标类型的成员集合；
- 跨模块调用方导入 `User` 之后还要导入生成物或公开工厂；
- 下游像 SQL 行映射这样的库，无法用同一套结构约束把“类型自己知道怎么从行解码”表达出来。

这不是 Shuttle 独有的问题，而是 derive 生成物与类型系统脱节的问题。

## 目标与非目标

**目标：**

- 给类型附加 inherent 成员，不改变类型布局、身份和构造方式；
- 让 trait 可以要求静态成员，泛型代码静态分派；
- 让内置和第三方 derive 都能生成 attached 成员，并获得同等的公开授权能力；
- 用 attached 成员重写 JSON / TOML 派生；
- 为下游 `#deriveRow` 和 `FromRow` 提供语言基础。

**非目标：**

- 不实现完整的 `impl Trait for Type` 体系，不改变 Lyra 的结构约束模型；
- 不允许 attached 块声明字段、`var` 存储、`init` 或构造器；
- 不引入运行时反射、codec 注册表或隐式全局状态；
- 不为旧生成函数保留兼容包装；
- 首版不实现 trait 静态方法的默认体或 `static async fn`；
- 不改变普通 `extension` 的导入语义。

## 设计

### 1. attached 声明

语法：

```lyra
attached User {
    pub fn toJson(): String { ... }

    pub static fn fromJson(text: String): Result<User, String> { ... }
}
```

泛型类型在块头声明接收者的类型形参：

```lyra
attached Page<T> {
    pub fn toJson(codec: JsonCodec<T>): String { ... }

    pub static fn fromJson(text: String, codec: JsonCodec<T>): Result<Page<T>, String> { ... }
}
```

规则：

- 只能出现在类型定义所在模块；接收者必须是本模块定义的 `struct`、`class` 或 `enum`，不能是类型别名或导入的外部类型。
- SDK 标准库可以为内置标量和泛型类型附加静态方法。加载对应标准库模块后，这些方法和其他 `attached` 静态方法一样参与结构约束。
- 块内可声明实例方法、静态方法、运算符和只读计算属性。字段、`var` 存储和 `init` 只能在类型声明内定义。
- 不改变类型的布局、对象身份、复制语义或 GC 布局。
- 可以写多个 `attached` 块。合并时按普通成员的重载键检查重复签名。枚举的静态方法与分支共用名称空间。
- 成员可见性按成员自己的 `pub` 判断；`pub` 成员随类型可见，私有成员只在定义模块可见。
- 成员是 inherent 成员，不需要导入任何组；它们参与结构约束，实例成员也参与 `dyn` 转换。
- 声明顺序不影响解析；类型体内的成员和所有 attached 块在类型检查前合并。
- attached 块可以由宏生成；生成物仍经过普通解析、名称解析、可见性和类型检查。
- 块头可按原类型顺序重新命名类型形参，自动继承原类型的约束。附加约束只作用于这个块的成员，如 `attached Page<T: JsonMapped>`。`attached User satisfies FromRow` 在类型成员合并后检查结构约束，派生失败时定位到模型声明。

和普通扩展的区别：

| | `extension` | `attached` |
|---|---|---|
| 归属 | 独立的具名方法组 | 类型自身 |
| 使用 | 显式导入组 | 不导入，随类型可见 |
| 结构约束 | 不改变满足关系 | 参与结构约束 |
| 字段 | 不能加 | 不能加 |
| 定义位置 | 可为外部类型 | 只能类型定义模块 |

`attached` 更接近其他语言里的 **inherent impl**，不是 trait impl：

```rust
// 类似这个
impl User {
    fn to_json(&self) -> String { ... }
}
```

而不是：

```rust
// 不是这个
impl FromRow for User { ... }
```

Lyra 不在这里声明 `User` 实现哪个 trait；trait 的满足关系仍由静态结构匹配在泛型使用处检查。它不是运行时 duck typing。

### 2. 静态 trait 方法

trait 可以声明不带接收者的静态方法：

```lyra
pub trait FromRow {
    static fn fromRow(row: Row): Result<Self, QueryError>
}
```

语义：

- 查找签名匹配的静态方法时，使用**声明泛型约束的模块**的可见性；
- 签名匹配包含方法名、参数名和类型、结果类型、泛型形参及约束，规则与实例方法一致；
- `Self` 在静态方法签名中指满足约束的类型；
- 泛型代码通过类型形参调用，例如 `T.fromRow(row)`；具体类型也可以写 `User.fromRow(row)`；
- 静态方法不能通过实例调用，不能用于 `dyn`；
- 包含静态方法的 trait 不能作为 `dyn` 使用，即使该 trait 同时有实例方法；
- 首版静态方法必须同步且没有默认体；`static async fn` 和静态默认体留给后续 RFC；
- 静态方法的泛型形参、约束、重载和歧义规则沿用 trait 实例方法的规则；
- 静态方法与实例方法是两个独立的成员类别：静态方法不满足实例约束，实例方法也不满足静态约束。

示例：

```lyra
pub trait FromRow {
    static fn fromRow(row: Row): Result<Self, QueryError>
}

fn decodeOne<T: FromRow>(row: Row): Result<T, QueryError> {
    T.fromRow(row)
}
```

### 3. 宏公开 API 授权

现有声明宏用 `export name` 逐个授权公开生成物。本 RFC 增加逗号列表和 `public`：

```lyra
#derive(Json, export toJson, fromJson, fromJsonIgnoringUnknownFields, jsonCodec)
```

```lyra
#derive(Json, public)
```

规则：

- `export` 后面是一个或多个名字，逗号分隔。名字须指向本次生成的公开声明或被标注类型的 `pub` attached 成员。`#derive(Json, Toml, export ...)` 的列表在两项派生的输出中检查。
- `public` 授权**本次宏展开为被标注类型生成的全部 `pub` attached 成员**。模块级公开声明使用逐名授权。
- `public` 与 `export` 互斥；同时出现报错。
- 如果本次展开没有为目标类型生成 `pub` attached 成员，`public` 报错。
- `public` 只放行本次展开的公开声明；不会授权其他宏、手写代码或另一个展开的生成物。
- `public` 不改变现有宏限制：仍不能生成未点名的 `extern`、新的宏或公开重导出。
- 编译器按展开来源归属生成声明。授权错误定位到宏前缀或 `export` 名称。`lyra doc` 在类型的 `publicExpansions` 中列出经 `public` 放行的成员名。
- 默认可见性不变：不写 `public` / `export` 时，生成物仍是模块私有。

`public` 确认派生器生成的目标类型公开面。通过 `export name` 可以只公开选中的成员，其余派生成员保持模块私有。

### 4. 标准 derive 迁移

`#derive(Json)` 和 `#derive(Toml)` 改为生成 attached 成员；旧的生成自由函数全部删除，不保留包装。

#### JSON

```lyra
#derive(Json, public)
pub struct User {
    pub id: Int
    pub name: String
}

attached User {
    pub fn toJson(): String { ... }
    pub static fn fromJson(text: String): Result<User, String> { ... }
    pub static fn fromJsonIgnoringUnknownFields(text: String): Result<User, String> { ... }
    pub static fn jsonCodec(): JsonCodec<User> { ... }
}
```

映射：

| 旧入口 | 新入口 |
|---|---|
| `encodeUser(value)` | `value.toJson()` |
| `decodeUser(text)` | `User.fromJson(text)` |
| `decodeUserIgnoringUnknownFields(text)` | `User.fromJsonIgnoringUnknownFields(text)` |
| `jsonCodecUser()` | `User.jsonCodec()` |

#### TOML

```lyra
#derive(Toml, public)
pub struct Config {
    pub host: String
    pub port: UInt16 = 8080
}

attached Config {
    pub fn toToml(): String { ... }
    pub static fn fromToml(text: String): Result<Config, String> { ... }
    pub static fn fromTomlIgnoringUnknownFields(text: String): Result<Config, String> { ... }
    pub static fn tomlCodec(): TomlCodec<Config> { ... }
}
```

映射：

| 旧入口 | 新入口 |
|---|---|
| `encodeConfigToml(value)` | `value.toToml()` |
| `decodeConfigToml(text)` | `Config.fromToml(text)` |
| `decodeConfigTomlIgnoringUnknownFields(text)` | `Config.fromTomlIgnoringUnknownFields(text)` |
| `tomlCodecConfig()` | `Config.tomlCodec()` |
| `writeConfigToml(value, path, inline)` | `Config.tomlCodec().write(value, path, inline)` |

#### 泛型类型

类型形参的 codec 仍按声明顺序作为参数传入：

```lyra
attached Page<T> {
    pub fn toJson(codec: JsonCodec<T>): String { ... }
    pub static fn fromJson(text: String, codec: JsonCodec<T>): Result<Page<T>, String> { ... }
    pub static fn jsonCodec(codec: JsonCodec<T>): JsonCodec<Page<T>> { ... }
}
```

```lyra
page.toJson(jsonCodecInt())
Page<Int>.fromJson(text, jsonCodecInt())
Page<Int>.jsonCodec(jsonCodecInt())
```

`JsonMapped` 和 `TomlMapped` 分别要求零参、返回 `JsonCodec<Self>` 和 `TomlCodec<Self>` 的同名静态工厂。派生器在带这些约束的块内生成零参重载，因此 `Page<User>.jsonCodec()` 可使用 `User` 的默认映射。`std.json` 提供常用标量和列表的默认映射，例如 `Page<List<Int>>.jsonCodec()`。现有工厂仍可用来显式指定映射。

#### 字段标记和公开工厂

`[jsonName]`、`[tomlName]`、`[jsonCodec("factory")]`、`[tomlCodec("factory")]` 的语义不变。字段工厂仍要求零参数函数返回对应 codec；公开工厂改为调用 attached 工厂：

```lyra
pub fn userWire(): JsonCodec<User> { User.jsonCodec() }
```

默认可见性仍是模块私有；跨模块使用便捷方法时写 `public` 或 `export`。

### 5. 下游示例：`FromRow`

以下只说明语言能力，不是 Lyra 标准库 API：

```lyra
// Shuttle 包
pub trait FromRow {
    static fn fromRow(row: Row): Result<Self, QueryError>
}

// 用户包
import macro shuttle.deriveRow
#deriveRow(public)
pub struct User {
    pub id: Int
    pub name: String
    pub email: String?
}
```

生成的块用 `satisfies` 在模型声明处验证签名。

```lyra
attached User satisfies FromRow {
    pub static fn fromRow(row: Row): Result<Self, QueryError> { ... }
}
```

调用方只导入 `User`：

```lyra
import user.{User}

val user = await db.queryOne(
    #queryAs(User, "SELECT id, name, email FROM users WHERE id = ?1", id)
)?
```

`#queryAs` 展开所需的解码器来自 `User.fromRow`，不出现 `rowCodecUser()` 或任何额外导入。`Query<T>` 是否携带显式解码函数由下游库决定，不属于本 RFC 的语言语义。

## 规范细节

### attached 的合并与可见性

- 类型体内的成员和所有 attached 成员在类型检查前合并为同一个成员集合。
- 重复签名报错，不论来自类型体、另一个 attached 块还是同一声明多次展开。
- 成员可见性按声明处计算；`pub` 成员跨模块可见，但类型本身也必须可见。
- attached 不能给外部类型或类型别名增加成员；不能跨包为已有类型扩展结构约束成员。
- attached 实例成员可用于 `dyn` 转换；静态成员不进入动态分派表。
- attached 成员不引入存储，因此不影响构造器的字段列表、默认值、Eq/Hash 的字段规则或 GC 布局。

### 静态约束匹配

- 静态要求按泛型约束声明模块的可见性检查具体类型成员。
- 匹配前先展开透明别名，代入 `Self`，再逐项比较签名。
- 类型形参有多个静态约束且提供同名静态方法时，按实例方法的歧义规则在调用处报错。
- 静态方法可以有自己的类型形参；调用时按普通泛型方法和重载规则推断。
- 静态方法的结果类型可以引用 `Self`；`dyn` 不支持静态方法。

### `dyn` 限制

- 含静态方法的 trait 不能用于 `dyn`；诊断在 `dyn` 转换处报告。
- 不含静态方法的 trait 行为不变。
- 普通 `extension` 仍不参与结构约束，也不进入 attached 成员集合。

### 宏授权归属

- 编译器为宏生成的每个声明记录展开来源。
- `public` 只放行来源为该次展开的公开声明；手写声明和其他展开不受影响。
- `export` 列表中的每个名字须匹配该前缀生成的公开声明或被标注类型的 `pub` attached 成员。缺失、重复授权或没有 `pub` 的名字会报错。
- `public` 与 `export` 不能混用；空公开面报错。
- `lyra doc` 在类型下展示 attached 成员；宏文档列出 `public` 实际放行的名字。

## 编译器改动

| 组件 | 改动 |
|---|---|
| `compiler/parser.cpp` | 解析 `attached Type { ... }`、泛型块头、成员；解析 trait 的 `static fn`；扩展 `export` 为逗号列表；解析 `public` |
| `compiler/syntax.cppm` | 增加 attached 声明/成员表示；trait 方法静态标志；宏展开的 `public` 标志 |
| `compiler/modules.cppm` | attached 成员归属类型；跨模块可见性；宏生成声明的来源归属 |
| `compiler/macros.cppm` | `public` 授权模式；空公开面、`public` + `export`、未授权名字诊断 |
| `compiler/check.cpp` | 合并 attached 成员；静态 trait 匹配与 `T.staticMethod` 调用；`Self` 代入；`dyn` 限制；重复成员和 coherence 检查 |
| `compiler/lowering.cpp` / 代码生成 | attached 成员按 inherent 成员生成；静态方法直接调用；实例 attached 成员进入 `dyn` 分派表 |
| `compiler/doc.cppm` / `lsp.cpp` | attached 成员展示、补全、跳转；`public` 公开面列表 |
| `std/meta/macros/derive.ly` | JSON / TOML 派生改为生成 attached 成员；删除旧自由函数生成 |
| `tests/` | 新增 attached / 静态 trait / 宏授权 / JSON / TOML 迁移验收 |

实现时可复用现有 `Function` 的 `owner` 与 `staticMember`：attached 块把成员解析为普通函数，再把它们合并进目标类型的成员表；不需要新的运行时对象或 ABI。

## 诊断

新增诊断至少覆盖：

- `attached` 的接收者不是本模块定义的类型：说明 coherence 限制；
- 类型已有同名成员：指出类型体和 attached 块两处位置；
- attached 块声明字段、`var`、`init`：指出不允许的成员；
- 静态约束缺少方法或签名不匹配：列出要求签名和实际签名；
- 多个约束提供同名静态方法：在调用处报告歧义；
- 含静态方法的 trait 用于 `dyn`：在转换处报告；
- `static async fn` 或静态默认体：说明首版不支持；
- `public` 与 `export` 同时出现；
- `public` 没有生成任何公开声明；
- `export` 名字未生成、重复或不公开；
- 宏通过 `public` 尝试发布 `extern`、新宏或公开重导出：沿用现有宏限制。

诊断编号由实现分配；错误信息应包含宏展开来源或 attached 块的位置。

## 验收

| 编号 | 场景 | 必须观察到的结果 |
|---|---|---|
| ATT-001 | `attached User { pub fn label(): String { ... } }`；`User` 用于要求 `label` 的 trait 和 `dyn` | 不导入任何组即可调用；trait 满足；`dyn` 分派正确 |
| ATT-002 | `attached User { pub static fn fromRow(...) }`；trait 声明相同静态方法；泛型 `T.fromRow` | 泛型和具体类型调用都静态分派；不需要运行时字典 |
| ATT-003 | 跨模块 `#derive(Json, public)` 与 `#derive(Json, export toJson, fromJson, jsonCodec)` | 只导入类型即可使用公开 attached 方法；未授权时不可见 |
| ATT-004 | 在外部模块写 `attached`；两个块声明同名成员；attached 声明字段/`var`/`init` | 分别报告 coherence、重复成员和非法成员 |
| ATT-005 | 第三方 derive 使用 `public`；`public` 与 `export` 同用；空公开面；尝试发布 `extern`/新宏/公开重导出 | 第三方与内置走同一路径；冲突和禁止项按规则报错 |
| ATT-006 | 静态 trait 签名不匹配、缺少方法、多个约束歧义、`dyn`、`static async fn`、静态默认体 | 均在编译期报告，不进入运行时 |
| ATT-007 | JSON 派生 struct / enum / 泛型；严格与忽略未知键；字段标记；跨模块 public | 新入口行为与旧入口一致；旧名字不存在 |
| ATT-008 | TOML 派生 struct / enum / 泛型；严格与忽略未知键；字段标记；跨模块 public | 新入口行为与旧入口一致；旧名字不存在 |
| ATT-009 | 下游 `#deriveRow(public)` 和 `FromRow`，消费方调用 `decodeRow<User>(row)` | `User.fromRow` 被静态解析，消费方只导入类型和查询 API |
| ATT-010 | 普通 `extension` 与新 attached 并存 | `extension` 仍需导入且不改变结构约束；attached 不需要导入并参与约束 |
| ATT-011 | `lyra doc`、LSP 补全、跳转到 attached 成员 | 成员显示在类型下；`public` 名字可列出；跳转到定义正确 |
| ATT-012 | 迁移后编译标准库、示例和测试 | 没有旧生成函数引用；check/test 通过 |

## 迁移清单

实现时至少更新：

- `std/meta/macros/derive.ly`：生成 attached 成员，删除旧入口；
- `std/json/README.md`、`std/toml/README.md`、`std/meta/README.md`、`std/README.md`；
- `docs/src/content/docs/guide/metaprogramming-ffi.mdx`；
- `docs/src/content/docs/guide/language-reference.mdx`；
- `docs/src/content/docs/guide/jsonlines-cli.mdx`；
- `docs/src/content/docs/guide/http-service.mdx`；
- `docs/src/content/docs/about/limitations.mdx`；
- `examples/http-service/src/main.ly`、`examples/jsonlines/metrics/src/metrics.ly`；
- `examples/user-service` 中的设计说明；
- `tests/` 中使用 JSON/TOML 派生入口的用例。

迁移后用全仓搜索确认旧名字只剩历史构建目录：

```text
encode<Type> / decode<Type> / decode<Type>IgnoringUnknownFields / jsonCodec<Type>
write<Type>Toml / encode<Type>Toml / decode<Type>Toml / tomlCodec<Type>
```

不保留兼容包装；这是一次 pre-release 的破坏性迁移。

## 替代方案

- **完整 `impl Trait for Type`**：能表达显式 conformance，但改动大，会把 Lyra 的结构约束模型推向 Rust 式名义实现，并且需要 orphan rule、impl 冲突和 `dyn` 语义的整体设计。本 RFC 只需要 inherent 成员，不采用。
- **让 `extension` 参与结构约束**：trait 满足会依赖调用点导入了哪些扩展组，同一类型在不同文件里满足不同 trait，难以推理；不采用。
- **运行时 codec 注册表 / 反射**：失去静态检查，引入全局状态和初始化顺序；不采用。
- **保留自由函数并让查询库导入**：没有语言改动，但导入摩擦和类型级发现能力仍然缺失；不采用。
- **关联常量 / 关联类型式解码器**：需要关联常量或“零大小 decoder 类型 + 静态方法”，在 Lyra 当前模型里会退化成静态方法加一层类型，不能拒绝静态方法拒绝不了的错误，却增加语言复杂度；本 RFC 采用静态方法。

## 待定事项

- trait 静态方法的默认体与 `static async fn`：首版不支持，后续按使用需求另开 RFC。

## 已定决策

| 编号 | 决策 |
|---|---|
| Q15 | `attached Type { ... }`，无组名、无导入；只加成员，不加字段/`init` |
| Q16 | `FromRow` 使用静态 `fromRow`，采用方案 A；不采用关联常量/关联类型 |
| Q17 | attached 公开成员需要显式 `export` 或 `public` |
| Q18 | 下游 `Query<T>` 可携带显式解码函数；不是 Lyra 语言语义 |
| Q19 | 同时迁移 `#derive(Json)` / `#derive(Toml)` |
| Q20 | 实例 `toJson`/`toToml` + 静态 `fromJson`/`fromToml` + codec 工厂 |
| Q21 | 默认模块私有；`public` 或 `export` 才公开 |
| Q22 | 删除旧生成自由函数，不保留包装 |
| Q23 | `export` 支持逗号分隔的名字列表 |
| Q24 | `public` 对所有声明宏通用，授权该次展开为目标类型生成的 `pub` attached 成员 |
| Q25 | `attached Type satisfies Trait` 检查结构约束，额外泛型约束作用于块内成员 |

## 参考

- [泛型与接口](generics-and-interfaces.md)：结构约束、关联类型、`dyn`
- [装饰器、宏与数据交换](metaprogramming-data.md)：宏边界、生成物检查、JSON/TOML 派生
- [模块、包与构建](modules-packages.md)：模块可见性、重导出、包身份
- [`std.json` 文档](../std/json/README.md)、[`std.toml` 文档](../std/toml/README.md)
- [`compiler/parser.cpp`](../compiler/parser.cpp)、[`compiler/macros.cppm`](../compiler/macros.cppm)、[`compiler/check.cpp`](../compiler/check.cpp)
- [`std/meta/macros/derive.ly`](../std/meta/macros/derive.ly)
