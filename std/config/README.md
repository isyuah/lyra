# `std.config`

```lyra
import std.cli.{ParsedCommand}
import std.config.{Config}
import std.config.{ConfigError}
import std.config.{intKey}

fn port(arguments: ParsedCommand): Result<Int,ConfigError> {
    val settings = Config.load("server.toml")?
    val key = intKey("server.port", 8080, cliName: Some("--port"), envName: Some("PORT"))
    settings.get(key, Some(arguments))
}
```

按 CLI、环境变量、TOML、默认值的顺序取第一个存在的值。CLI 与环境变量用键的文本解码器；TOML 用 `TomlCodec<T>`。常见标量用 `stringKey`、`intKey` 和 `boolKey`；自定义键用 `configKey(path, codec, parseText, defaultValue, cliName:, envName:)`。布尔键可绑定 CLI 开关；未传开关会继续查找其他来源。路径用 `.` 遍历多层表。

`Config.empty()` 不加载文件；`Config.load(path)` 和 `Config.fromToml(text)` 分别读取 UTF-8 文件与 TOML 文本。更高优先级的值存在但类型非法时，错误包含配置来源，不回退，也不回显值。显式空字符串视为已设置。

`Config.loadFrom(filesystem, path, maxBytes:)` 从任意 `std.fs.FileSystem` 读取 TOML。`withEnvironment(source)` 可替换环境查询，`withSource(name, source)` 可加入应用自定义的点分键文本来源，`withToml(text, source)` 可装载额外的 TOML 层。

完整顺序为 CLI、环境、文本来源、TOML 层和默认值。文本来源之间、TOML 层之间各自按后加入优先。`resolve(key)` 同时返回值与来源，`requiredKey` 在所有层均缺失时报错。来源返回失败时报告来源标识，保留报错类型，不回显提供方可能包含敏感值的文本。
