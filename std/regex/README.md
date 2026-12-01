# `std.regex`

`Regex.compile` 使用 RE2 处理 UTF-8 文本。`Regex.literal` 把输入当作字面量，`quoteLiteral` 可以用于构造带字面片段的表达式。

`find`、`findAll`、`findMatches` 按顺序给出互不重叠的匹配；`findMatches` 每次创建独立游标，按需读取。捕获范围使用 Unicode 标量下标，未匹配的可选捕获为 `None`。零宽匹配推进一个标量，在文本末尾完成。

`split` 保留空字段，可以限制返回字段数。`replaceFirst`、`replaceAll` 接受 RE2 的捕获模板，`replaceLiteral` 和 `replaceWith` 分别接受字面替换值和回调。
