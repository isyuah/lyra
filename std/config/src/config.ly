import std.cli.{ParsedCommand}
import std.fs.{FileSystem, readFrom}
import std.io.{IoError, IoErrorKind, readFile}
import std.os.{env}
import std.text.{StringOps}
import std.toml.{TomlCodec, TomlValue, parseToml, tomlCodecBool, tomlCodecInt, tomlCodecString}

/// 加载数据或解析某个配置键时的失败分类。
pub enum ConfigErrorKind {
    /// 读取配置文件失败，保留底层 I/O 错误。
    ReadFile(IoError),
    /// 输入不是可解析的 TOML 文档。
    InvalidToml,
    /// 查询环境变量失败，保留底层 I/O 错误。
    ReadEnv(IoError),
    /// An injected source could not supply a value.
    ReadSource,
    /// 点分键含有空段，例如 `server..port`。
    InvalidKey,
    /// 选中的值无法解码，或点分键路径经过一个非表节点。
    InvalidValue,
    /// No layer has a value for a required key.
    MissingValue,
}

/// 配置错误与出错来源，错误消息不回显原始配置值。
pub struct ConfigError(
    /// 用于匹配失败原因的分类。
    pub val kind: ConfigErrorKind,
    /// 文件、TOML 键路径、环境变量或命令行选项等来源标识。
    pub val source: String
) {
    /// 格式化来源与失败原因，适用于日志或终端提示。
    pub fn message(): String {
        match kind {
            ReadFile(problem) => "${source}: ${problem.message()}",
            InvalidToml => "${source}: invalid TOML document",
            ReadEnv(problem) => "${source}: ${problem.message()}",
            ReadSource => "${source}: could not read configuration source",
            InvalidKey => "${source}: invalid dotted configuration key",
            InvalidValue => "${source}: invalid configuration value",
            MissingValue => "${source}: missing configuration value",
        }
    }
}

/// 描述一个类型化配置项，包括点分路径、解码规则、默认值与可选的 CLI/环境变量绑定。
pub struct ConfigKey<T>(
    /// TOML 表中的点分路径，如 `server.port`。
    pub val path: String, val codec: TomlCodec<T>, val parseText: (String) -> Result<T,String>,
                        val defaultValue: Option<T>, val cliName: String? = None, val envName: String? = None) {
    fn fromText(text: String, source: String): Result<T,ConfigError> {
        match parseText(text) {
            Ok(value) => Ok(value),
            Err(_) => Err(ConfigError(ConfigErrorKind.InvalidValue, source)),
        }
    }

    fn fromToml(node: TomlValue, source: String): Result<T,ConfigError> {
        match codec.read(node, path) {
            Ok(value) => Ok(value),
            Err(_) => Err(ConfigError(ConfigErrorKind.InvalidValue, source)),
        }
    }
}

/// 声明自定义类型的配置键；`codec` 处理 TOML，`parseText` 处理 CLI 或环境变量文本。
pub fn configKey<T>(path: String, codec: TomlCodec<T>, parseText: (String) -> Result<T,String>,
                    defaultValue: T, cliName: String? = None, envName: String? = None): ConfigKey<T> {
    ConfigKey<T>(path, codec, parseText, Some(defaultValue), cliName, envName)
}

/// Declare a typed key that must be present in at least one source.
pub fn requiredKey<T>(path: String, codec: TomlCodec<T>, parseText: (String) -> Result<T, String>,
    cliName: String? = None, envName: String? = None): ConfigKey<T> {
    ConfigKey<T>(path, codec, parseText, None, cliName, envName)
}

/// 声明字符串键；CLI 和环境变量的文本原样使用，空串也是已设置的值。
pub fn stringKey(path: String, defaultValue: String, cliName: String? = None, envName: String? = None): ConfigKey<String> {
    configKey(path, tomlCodecString(), (text) => { Ok(text) }, defaultValue, cliName, envName)
}

/// 声明整数键；CLI 和环境变量按完整十进制 `Int` 解析。
pub fn intKey(path: String, defaultValue: Int, cliName: String? = None, envName: String? = None): ConfigKey<Int> {
    configKey(path, tomlCodecInt(), (text) => {
        match text.parseInt() { Ok(value) => Ok(value), Err(_) => Err("expected an Int") }
    }, defaultValue, cliName, envName)
}

/// 声明布尔键；文本只接受 `true` 或 `false`，出现的 CLI 开关算作 `true`。
pub fn boolKey(path: String, defaultValue: Bool, cliName: String? = None, envName: String? = None): ConfigKey<Bool> {
    configKey(path, tomlCodecBool(), (text) => {
        match text { "true" => Ok(true), "false" => Ok(false), _ => Err("expected a Bool") }
    }, defaultValue, cliName, envName)
}

fn configText(text: String, source: String): Result<ConfigLayer, ConfigError> {
    match parseToml(text) {
        Ok(document) => Ok(ConfigLayer(source, document)),
        Err(_) => Err(ConfigError(ConfigErrorKind.InvalidToml, source)),
    }
}

/// A lookup source for environment values without process-global writes.
pub trait EnvironmentSource {
    /// Look up an environment name. Return `None` for an absent variable and `Err` on lookup failure.
    fn lookup(name: String): Result<String?, IoError>
}

/// Look up variables in the current process environment.
pub struct SystemEnvironment() {
    /// Read the current process variable, distinguishing an unset name from an empty value.
    pub fn lookup(name: String): Result<String?, IoError> { env(name) }
}

/// A path-keyed textual source for applications, test fixtures and third-party providers.
pub trait ConfigSource {
    /// Look up a complete dotted key. Return `None` to let resolution continue to lower layers.
    fn lookup(path: String): Result<String?, Error>
}

/// A named provider of configuration text keyed by dotted path.
pub struct ConfigTextSource(
    /// Source label used in resolution results and diagnostics.
    pub val name: String,
    /// Provider queried for the raw value of each key.
    pub val values: dyn ConfigSource,
) {}

/// A named parsed TOML document. `Config` searches its layers in order.
pub struct ConfigLayer(
    /// Source label used in resolution results and diagnostics.
    pub val name: String,
    /// Parsed document traversed by dotted key segments.
    pub val value: TomlValue,
) {}

/// A typed value together with the source that supplied it.
pub struct ConfigValue<T>(
    /// Decoded setting or the declared default.
    pub val value: T,
    /// Label of the selected CLI option, environment variable, named layer, or `default`.
    pub val source: String,
) {}

fn tomlValue(layer: ConfigLayer, parts: List<String>, location: String): Result<TomlValue?, ConfigError> {
    var node = layer.value
    for part in parts {
        if !node.isTable() { return Err(ConfigError(ConfigErrorKind.InvalidValue, location)) }
        node = node.field(part)
        if node.missing() { return Ok(None) }
    }
    Ok(Some(node))
}

/// 保存可选的 TOML 文档，按优先级解析类型化配置项。
pub class Config {
    val documents: FrozenList<ConfigLayer>
    val sources: FrozenList<ConfigTextSource>
    val variables: dyn EnvironmentSource

    init(documents: FrozenList<ConfigLayer>, sources: FrozenList<ConfigTextSource>, variables: dyn EnvironmentSource) {
        this.documents = documents
        this.sources = sources
        this.variables = variables
    }

    /// 创建不含 TOML 文档的配置；仍可读取 CLI、环境变量和默认值。
    pub static fn empty(): Config { Config(FrozenList<ConfigLayer>([]), FrozenList<ConfigTextSource>([]), SystemEnvironment() as dyn EnvironmentSource) }

    /// 从 UTF-8 文件加载 TOML；区分文件读取错误和 TOML 格式错误。
    pub static fn load(path: String): Result<Config, ConfigError> {
        match readFile(path) {
            Ok(text) => Config.fromToml(text, path),
            Err(problem) => Err(ConfigError(ConfigErrorKind.ReadFile(problem), path)),
        }
    }

    /// 从内存中的 TOML 文本加载，不读取文件。
    pub static fn fromToml(text: String, source: String = "TOML"): Result<Config, ConfigError> {
        Config.empty().withToml(text, source)
    }

    /// Load a bounded TOML document from any read-only filesystem.
    pub static fn loadFrom(system: dyn FileSystem, path: String, maxBytes: Int = 16777216): Result<Config, ConfigError> {
        match readFrom(system, path, maxBytes) {
            Ok(bytes) => match bytes.toString() {
                Some(text) => Config.fromToml(text, path),
                None => Err(ConfigError(ConfigErrorKind.ReadFile(IoError(IoErrorKind.InvalidUtf8, "load config")), path)),
            },
            Err(failure) => match failure.cause.original as? IoError {
                Some(problem) => Err(ConfigError(ConfigErrorKind.ReadFile(problem), path)),
                None => Err(ConfigError(ConfigErrorKind.ReadSource, path)),
            },
        }
    }

    /// Search this document ahead of previously added documents. Existing `Config` values remain independent.
    pub fn withToml(text: String, source: String): Result<Config, ConfigError> {
        val layers = [configText(text, source)?]
        for layer in documents { layers.add(layer) }
        Ok(Config(FrozenList(layers), sources, variables))
    }

    /// Add a textual source above all TOML layers and previously added textual sources.
    pub fn withSource(name: String, values: dyn ConfigSource): Config {
        val layers = [ConfigTextSource(name, values)]
        for layer in sources { layers.add(layer) }
        Config(documents, FrozenList(layers), variables)
    }

    /// Use an injected environment lookup in the environment precedence slot.
    pub fn withEnvironment(source: dyn EnvironmentSource): Config { Config(documents, sources, source) }

    /// 依次查 CLI、环境变量、TOML 和默认值；仅未设置时才回退，已设置但非法的值直接报错。
    pub fn get<T>(key: ConfigKey<T>, arguments: ParsedCommand? = None): Result<T,ConfigError> {
        val resolved = resolve(key, arguments)?
        Ok(resolved.value)
    }

    /// Resolve one setting and report the selected source without exposing rejected input.
    pub fn resolve<T>(key: ConfigKey<T>, arguments: ParsedCommand? = None): Result<ConfigValue<T>, ConfigError> {
        val parts = key.path.split(".")
        for part in parts {
            if part == "" { return Err(ConfigError(ConfigErrorKind.InvalidKey, key.path)) }
        }
        if let Some(command) = arguments {
            if let Some(name) = key.cliName {
                val source = "CLI ${name}"
                if let Some(value) = command.value(name) { return Ok(ConfigValue<T>(key.fromText(value, source)?, source)) }
                if command.flag(name) { return Ok(ConfigValue<T>(key.fromText("true", source)?, source)) }
            }
        }
        if let Some(name) = key.envName {
            val source = "env ${name}"
            match variables.lookup(name) {
                Ok(Some(value)) => return Ok(ConfigValue<T>(key.fromText(value, source)?, source)),
                Ok(None) => {},
                Err(problem) => return Err(ConfigError(ConfigErrorKind.ReadEnv(problem), source)),
            }
        }
        for layer in sources {
            val source = "${layer.name}: ${key.path}"
            match layer.values.lookup(key.path) {
                Ok(Some(value)) => return Ok(ConfigValue<T>(key.fromText(value, source)?, source)),
                Ok(None) => {},
                Err(_) => return Err(ConfigError(ConfigErrorKind.ReadSource, source)),
            }
        }
        for layer in documents {
            val source = "${layer.name}: ${key.path}"
            if let Some(node) = tomlValue(layer, parts, source)? { return Ok(ConfigValue<T>(key.fromToml(node, source)?, source)) }
        }
        match key.defaultValue {
            Some(value) => Ok(ConfigValue<T>(value, "default")),
            None => Err(ConfigError(ConfigErrorKind.MissingValue, key.path)),
        }
    }
}
