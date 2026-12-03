# 生成 Lyra 参考数据

```text
lyra doc ./my-package --locked --offline -o build/package-reference.json
lyra doc --stdlib -o build/lyra-reference.json
```

默认分别检查 `windows-x64`、`linux-x64` 和 `linux-arm64`，再合并公开接口。用一个或多个 `--target` 选择目标子集，用 `--release` 和 `--cfg` 选择包配置。UTF-8 JSON 写到 stdout，诊断写到 stderr。指定 `-o` 时，所选目标全部成功才替换文件。包路径要求 `lyra.json`，workspace 根目录会生成所有成员的公开接口。依赖解析和锁的行为与 `lyra check` 相同。

## 比较两个版本的公开 API

```text
lyra doc ./old --locked --offline -o old-api.json
lyra doc ./new --locked --offline -o new-api.json
lyra doc --compare old-api.json new-api.json --fail-on-breaking
```

也可以用 `lyra doc --stdlib` 生成标准库快照。比较要求两份快照具有相同的目标集合和有效配置。差异报告中的每项包含 `target`、原签名、新签名、`impact` 和 `reasons`。删除公开声明、具名参数改名、移除默认实参、收紧约束及为已有枚举新增分支标记为 `breaking`。改变默认表达式或给已有函数加重载标为 `review`。新增独立声明标为 `compatible`。加上 `--fail-on-breaking` 时，有 `breaking` 项返回 `1`，完整报告仍写到 stdout。

比较使用 `contractVersion` 和每个目标变体的 `contract`。公开名、重导出、成员和派生声明都参与比较。比较使用解析后的类型，忽略文档、源码行号和泛型形参拼写。

## 写注释

在声明（或第一个宏、装饰器、属性前缀）前写连续、独占一行的 `///`。中间的空白行或普通注释会断开绑定。一行空的 `///` 用于分段；去掉 `///` 和其后至多一个空格，保留其余的 Markdown 缩进和代码块。普通 `//`、`////`、`/* … */` 不作为 API 说明。

```lyra
/// 返回输入值；省略参数时返回 `42`。
///
/// ```lyra
/// answer()
/// ```
pub fn answer(value: Int = 42): Int { value }
```

标准库的公开声明、字段和枚举分支都需要有说明，优先写清返回值、失败条件或使用限制，不必重复签名。隐式构造器和重导出默认沿用原声明的说明。编译器内置类型和操作的说明维护在 `compiler/check.cpp`，宏内置 API 则使用 `compiler/macros.cppm` 中宏前导的 `///`。用 `lyra doc --stdlib` 查看 `missingDocumentation`，`doc` 验收测试也会检查这一列表为空。

## JSON v2

- `schemaVersion` 是数据格式版本，`compilerVersion` 是实际生成数据的 Lyra 版本。
- `targets` 列出已检查的目标，`configuration` 记录 `profile` 和各包的有效 `cfg` 值。`modules` 列出模块、所属包、包版本和适用目标。
- `entries` 按 `id` 聚合条目。每项保存 `module`、`name`、`qualifiedName`、`kind` 和 `visibility`。`id` 区分重载，可作为稳定链接使用。
- `variants` 按签名、文档和来源等完整信息合并相同变体，每个变体用 `targets` 标明适用的目标。变体保存 `signature`、结构化 `parameters`、Markdown `documentation`、`contract` 和可选的 `ownerId`。`source` 为相对包根的路径，行列从 1 开始，内置 API 的 `source` 为 `null`。宏生成的声明标记为 `generated`，定位到宏调用处。
- 重导出使用公开别名，并通过 `originId` 指向原声明。原声明来自依赖包时，原 ID 可能属于另一份参考数据。宏的 `signature` 显示调用名称，`implementationSignature` 显示编译期入口的实际签名；不同宏的调用语法应在其说明中写清楚。
- `missingDocumentation` 列出说明为空的条目 ID；这些条目仍保留签名。`--stdlib` 还输出 `syntax.keywords`、`syntax.contextualKeywords` 和 `syntax.operators`，运算符的 `precedence` 越大绑定越紧。
- 公开运算符会按声明形式显示在类型成员或模块的 API 列表中，例如 `pub fn operator +(rhs: Self): Self`。内置 API 包含 `Ord` 和 `compareTo`。[运算符重载与全序](../rfc/operator-overloading.md)

文档站可以直接读取 JSON，按模块、类型、成员分组，渲染签名与 Markdown 正文。教程、示例文章和页面布局由站点维护，不需要跟着生成参考数据一起改动。
