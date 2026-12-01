import std.collections.{HashMap, HashSet, any, stringMap, stringSet}
import std.io.{IoError}
import std.os.{args}
import std.text.{StringOps}

/// 读取进程参数或解析命令行时的失败分类。
pub enum CliErrorKind {
    /// 无法读取进程参数，载荷为底层 I/O 错误。
    ReadArgs(IoError),
    /// 当前命令没有注册该选项，载荷保留使用的写法。
    UnknownOption(String),
    /// 取值选项后没有值。
    MissingValue(String),
    /// 不取值的标志被显式赋值。
    UnexpectedValue(String),
    /// 同一个选项给出多次，长名和短别名视为同一个选项。
    DuplicateOption(String),
    /// 缺少必填选项，载荷为选项长名。
    MissingRequired(String),
    /// 找不到指定的子命令，载荷为输入的命令名。
    UnknownCommand(String),
    /// A declared typed option or argument could not decode its input.
    InvalidValue(String, String),
    /// A required positional argument was not supplied.
    MissingArgument(String),
    /// The command was given more positionals than declared.
    UnexpectedArgument,
}

/// 不会自行输出或退出的参数错误，可匹配其分类或转换成提示文本。
pub struct CliError(
    /// 用于程序判断的失败类型及相关参数。
    pub val kind: CliErrorKind
) {
    /// 生成人类可读的失败原因，不写入终端。
    pub fn message(): String {
        match kind {
            ReadArgs(problem) => problem.message(),
            UnknownOption(name) => "unknown option ${name}",
            MissingValue(name) => "${name} requires a value",
            UnexpectedValue(name) => "${name} does not take a value",
            DuplicateOption(name) => "${name} was supplied more than once",
            MissingRequired(name) => "missing required option ${name}",
            UnknownCommand(name) => "unknown command ${name}",
            InvalidValue(name, label) => "${name} expects ${label}",
            MissingArgument(name) => "missing required argument ${name}",
            UnexpectedArgument => "unexpected positional argument",
        }
    }
}

struct OptionSpec(val name: String, val short: String?, val required: Bool, val flag: Bool, val typed: ValueSpec? = None) {
    fn repeatable(): Bool { match typed { Some(spec) => spec.repeatable, None => false } }
}

/// 单层命令的解析结果；子命令拥有独立的选项和位置参数。
pub class ParsedCommand(val raw: HashMap<String,List<String>>, val flags: HashSet<String>,
    val typedOptions: HashMap<String,ParsedValues>, val typedArguments: HashMap<String,ParsedValues>,
    /// 按输入顺序保留的位置参数，不含命令名。
    pub val positionals: List<String>,
    /// 当前层的命令名。
    pub val name: String,
    /// 选中的下一层命令，没有时为 `None`。
    pub val subcommand: ParsedCommand?
) {
    /// Read the last raw value. An explicit empty argument remains `Some("")`.
    pub fn value(name: String): String? { match raw.get(name) { Some(values) => values.lastOrNone(), None => None } }
    /// Read every raw value, in argument order.
    pub fn values(name: String): List<String> {
        val result: List<String> = []
        if let Some(values) = raw.get(name) { for item in values { result.add(item) } }
        result
    }
    /// 按长选项名查询开关是否出现；未传返回 `false`。
    pub fn flag(name: String): Bool { flags.contains(name) }

    /// Read typed values stored under the same option key used for registration.
    pub fn optionValues<T>(option: ValueOption<T>): List<T> {
        if let Some(values) = typedOptions.get(option.name) {
            if (values.key as? ValueOption<T>) == Some(option) { return values.items<T>() }
        }
        []
    }

    /// Read the last typed value for an option.
    pub fn option<T>(option: ValueOption<T>): Option<T> { optionValues(option).lastOrNone() }

    /// Read typed values stored under the same positional key used for registration.
    pub fn argumentValues<T>(argument: ValueArgument<T>): List<T> {
        if let Some(values) = typedArguments.get(argument.name) {
            if (values.key as? ValueArgument<T>) == Some(argument) { return values.items<T>() }
        }
        []
    }

    /// Read a single typed positional, or the last value of a repeatable positional.
    pub fn argument<T>(argument: ValueArgument<T>): Option<T> { argumentValues(argument).lastOrNone() }
}

/// 成功解析后，由调用方决定运行命令还是显示帮助。
pub enum CliResult {
    /// 参数校验完成，携带可执行命令的解析结果。
    Run(ParsedCommand),
    /// 用户请求 `-h` 或 `--help`，携带当前命令的帮助文本。
    Help(String),
}

fn validOptionName(name: String): Bool {
    if name.size <= 2 || !name.startsWith("--") { return false }
    var allowHyphen = false
    for point in name.substring(2) {
        val code = point.codePoint
        val alphaNumeric = (0x61 <= code && code <= 0x7A) || (0x41 <= code && code <= 0x5A) || (0x30 <= code && code <= 0x39)
        if !(alphaNumeric || (allowHyphen && code == 0x2D)) { return false }
        allowHyphen = true
    }
    true
}

fn valueSeparator(argument: String): Int {
    var position = 0
    for point in argument {
        if point.codePoint == 0x3D { break }
        position += 1
    }
    position
}

fn letter(code: UInt32): Bool { (0x61 <= code && code <= 0x7A) || (0x41 <= code && code <= 0x5A) }

fn optionToken(value: String): Bool {
    value.startsWith("--") || (value.startsWith("-") && value.size > 1 && letter(value[1].codePoint))
}

class ArgumentScan(val arguments: List<String>, var index: Int, val completing: Bool = false) {
    val values: HashMap<String,List<String>> = stringMap<List<String>>()
    val flags: HashSet<String> = stringSet()
    val decoded: HashMap<String,ParsedValues> = stringMap<ParsedValues>()
    var wantsHelp: Bool = false
    var waiting: Option<OptionSpec> = None

    fn supplied(spec: OptionSpec): Bool { values.contains(spec.name) || flags.contains(spec.name) }

    fn record(spec: OptionSpec, spelling: String, given: String?): Result<Unit, CliError> {
        if !spec.repeatable() && supplied(spec) { return Err(CliError(CliErrorKind.DuplicateOption(spec.name))) }
        if spec.flag {
            if given != None { return Err(CliError(CliErrorKind.UnexpectedValue(spelling))) }
            flags.add(spec.name);
        } else {
            val value = match given {
                Some(attached) => attached,
                None => {
                    if completing && index == arguments.size { waiting = Some(spec); return Ok({}) }
                    if index == arguments.size || optionToken(arguments[index]) { return Err(CliError(CliErrorKind.MissingValue(spelling))) }
                    val next = arguments[index]
                    index += 1
                    next
                },
            }
            if let Some(seen) = values.get(spec.name) { seen.add(value) }
            else { values.put(spec.name, [value]); }
            if !completing {
                if let Some(typed) = spec.typed {
                    if let Some(seen) = decoded.get(spec.name) { seen.add(typed, value)? }
                    else {
                        val parsed = ParsedValues(typed.key)
                        parsed.add(typed, value)?
                        decoded.put(spec.name, parsed);
                    }
                }
            }
        }
        Ok({})
    }

    fn helpFlag(spelling: String, given: String?): Result<Unit, CliError> {
        if given != None { return Err(CliError(CliErrorKind.UnexpectedValue(spelling))) }
        if wantsHelp { return Err(CliError(CliErrorKind.DuplicateOption("--help"))) }
        wantsHelp = true
        Ok({})
    }
}

struct ScannedArguments(val optionsEnabled: Bool, val positionals: List<String>, val child: Command?) {}

/// 构建命令的参数规格，可链式登记选项、开关和子命令。
pub class Command(
    /// 用于帮助和子命令匹配的名称，区分大小写。
    pub val name: String
) {
    val specifications: List<OptionSpec> = []
    val commands: List<Command> = []
    val positionalSpecs: List<ValueSpec> = []

    fn find(optionName: String): Option<OptionSpec> {
        for spec in specifications {
            if spec.name == optionName || spec.short == Some(optionName) { return Some(spec) }
        }
        None
    }

    fn register(optionName: String, shortName: String?, required: Bool, flag: Bool, typed: ValueSpec? = None): Unit {
        if !validOptionName(optionName) || optionName == "--help" { throw Exception("invalid or reserved long option name: ${optionName}") }
        if find(optionName) != None { throw Exception("option already registered: ${optionName}") }
        if let Some(alias) = shortName {
            if alias.size != 2 || !alias.startsWith("-") || !letter(alias[1].codePoint) || alias == "-h" {
                throw Exception("invalid or reserved short option name: ${alias}")
            }
            if find(alias) != None { throw Exception("option already registered: ${alias}") }
        }
        specifications.add(OptionSpec(optionName, shortName, required, flag, typed))
    }

    /// 注册一个取值选项，例如 `--input`；可选短别名如 `-i`，也可标为必填。
    pub fn option(name: String, required: Bool = false, short: String? = None): Command {
        register(name, short, required, false)
        this
    }

    /// Register a typed value option. Parsing decodes each supplied value once.
    pub fn option<T>(option: ValueOption<T>, short: String? = None): Command {
        val value = option.value
        val spec = ValueSpec(option.name, value.label, option.required, option.repeatable, option.description,
            option, eraseValue(value), value.complete)
        register(option.name, short, option.required, false, Some(spec))
        this
    }

    /// Register a positional key in a leaf command. Optional positions follow required positions.
    pub fn argument<T>(argument: ValueArgument<T>): Command {
        if commands.size != 0 || !validOptionName("--" + argument.name) { throw Exception("invalid positional specification: ${argument.name}") }
        for prior in positionalSpecs {
            if prior.name == argument.name { throw Exception("argument already registered: ${argument.name}") }
            if prior.repeatable || (!prior.required && argument.required) { throw Exception("invalid positional argument ordering") }
        }
        val value = argument.value
        positionalSpecs.add(ValueSpec(argument.name, value.label, argument.required, argument.repeatable, argument.description,
            argument, eraseValue(value), value.complete))
        this
    }

    /// 注册不取值的标志；`--help` 和 `-h` 为内置保留名称。
    pub fn flag(name: String, short: String? = None): Command {
        register(name, short, false, true)
        this
    }

    fn findCommand(name: String): Command? {
        for command in commands { if command.name == name { return Some(command) } }
        None
    }

    /// 注册子命令并返回当前规格；同层名称必须唯一，子命令管理自己的选项。
    pub fn subcommand(command: Command): Command {
        if positionalSpecs.size != 0 { throw Exception("only leaf commands can declare positionals") }
        if !validOptionName("--" + command.name) { throw Exception("invalid command name: ${command.name}") }
        if findCommand(command.name) != None { throw Exception("command already registered: ${command.name}") }
        commands.add(command)
        this
    }

    /// 生成用法文本，列出当前层的选项、别名和子命令，不写入终端。
    pub fn help(): String { usage(name) }

    /// Suggest replacements for the word being edited after already completed arguments.
    /// Arguments exclude the executable. Pass an empty prefix after a word boundary.
    pub fn complete(arguments: List<String>, prefix: String): List<String> { completeAt(arguments, 0, prefix) }

    fn usage(path: String): String {
        val command = if commands.size == 0 { "" } else { " [command]" }
        var positionals = if positionalSpecs.size == 0 { " [args...]" } else { "" }
        for spec in positionalSpecs {
            val suffix = if spec.repeatable { "..." } else { "" }
            positionals += if spec.required { " <${spec.name}${suffix}>" } else { " [${spec.name}${suffix}]" }
        }
        var text = "Usage: ${path} [options]${command} [--]${positionals}\n\nOptions:\n"
        for spec in specifications {
            val value = if spec.flag { "" } else { " <" + (match spec.typed { Some(typed) => typed.label, None => "value" }) + ">" }
            val required = if spec.required { " (required)" } else { "" }
            val alias = match spec.short { Some(shortName) => "${shortName}, ", None => "" }
            val description = match spec.typed { Some(typed) => helpDescription(typed.description), None => "" }
            text += "  ${alias}${spec.name}${value}${required}${description}\n"
        }
        text += "  -h, --help\n"
        if positionalSpecs.size != 0 {
            text += "\nArguments:\n"
            for spec in positionalSpecs { text += "  ${spec.name} <${spec.label}>${helpDescription(spec.description)}\n" }
        }
        if commands.size != 0 {
            text += "\nCommands:\n"
            for child in commands { text += "  ${child.name}\n" }
        }
        text
    }

    fn longOption(argument: String, state: ArgumentScan): Result<Unit, CliError> {
        val separator = valueSeparator(argument)
        val hasValue = separator < argument.size
        val spelling = if hasValue { argument.substring(0, separator) } else { argument }
        val value: String? = if hasValue { Some(argument.substring(separator + 1)) } else { None }
        if spelling == "--help" { return state.helpFlag(spelling, value) }
        match find(spelling) {
            None => Err(CliError(CliErrorKind.UnknownOption(spelling))),
            Some(spec) => state.record(spec, spelling, value),
        }
    }

    fn shortOptions(argument: String, state: ArgumentScan): Result<Unit, CliError> {
        val size = argument.size
        var offset = 1
        for point in argument.substring(1) {
            val spelling = "-${point}"
            offset += 1
            val hasEquals = offset < size && argument[offset].codePoint == 0x3D
            if spelling == "-h" {
                state.helpFlag(spelling, if hasEquals { Some("") } else { None })?
                continue
            }
            match find(spelling) {
                None => return Err(CliError(CliErrorKind.UnknownOption(spelling))),
                Some(spec) => {
                    if !spec.flag {
                        val value: String? = if offset < size { Some(argument.substring(if hasEquals { offset + 1 } else { offset })) } else { None }
                        return state.record(spec, spelling, value)
                    }
                    state.record(spec, spelling, if hasEquals { Some("") } else { None })?
                },
            }
        }
        Ok({})
    }

    fn scanTokens(state: ArgumentScan): Result<ScannedArguments, CliError> {
        val positionals: List<String> = []
        var optionsEnabled = true
        while state.index < state.arguments.size {
            val argument = state.arguments[state.index]
            state.index += 1
            if !optionsEnabled || !optionToken(argument) {
                if optionsEnabled && commands.size != 0 {
                    if state.wantsHelp { break }
                    match findCommand(argument) {
                        None => return Err(CliError(CliErrorKind.UnknownCommand(argument))),
                        Some(command) => return Ok(ScannedArguments(optionsEnabled, positionals, Some(command))),
                    }
                }
                positionals.add(argument)
                continue
            }
            if argument == "--" {
                optionsEnabled = false
                continue
            }
            if argument.startsWith("--") { longOption(argument, state)? }
            else { shortOptions(argument, state)? }
        }
        Ok(ScannedArguments(optionsEnabled, positionals, None))
    }

    fn parsePositionals(positionals: List<String>): Result<HashMap<String,ParsedValues>, CliError> {
        val decoded = stringMap<ParsedValues>()
        if positionalSpecs.size == 0 { return Ok(decoded) }
        var index = 0
        for spec in positionalSpecs {
            if index == positionals.size {
                if spec.required { return Err(CliError(CliErrorKind.MissingArgument(spec.name))) }
            } else {
                val values = ParsedValues(spec.key)
                val stop = if spec.repeatable { positionals.size } else { index + 1 }
                while index < stop { values.add(spec, positionals[index])?; index += 1 }
                decoded.put(spec.name, values);
            }
        }
        if index != positionals.size { return Err(CliError(CliErrorKind.UnexpectedArgument)) }
        Ok(decoded)
    }

    fn completeAt(arguments: List<String>, start: Int, prefix: String): List<String> {
        val state = ArgumentScan(arguments, start, completing: true)
        val scanned = match scanTokens(state) { Ok(value) => value, Err(_) => { return [] } }
        if state.wantsHelp { return [] }
        if let Some(child) = scanned.child { return child.completeAt(arguments, state.index, prefix) }
        if let Some(waiting) = state.waiting { return completeValue(waiting.typed, prefix, "") }

        if scanned.optionsEnabled && prefix.startsWith("--") {
            val separator = valueSeparator(prefix)
            if separator < prefix.size {
                if let Some(spec) = find(prefix.substring(0, separator)) {
                    if !spec.flag && (spec.repeatable() || !state.supplied(spec)) {
                        return completeValue(spec.typed, prefix.substring(separator + 1), prefix.substring(0, separator + 1))
                    }
                }
                return []
            }
        } else if scanned.optionsEnabled && prefix.startsWith("-") && prefix.size > 2 {
            return completeShort(state, prefix)
        }

        val candidates: List<String> = []
        if scanned.optionsEnabled {
            if "--help".startsWith(prefix) { candidates.add("--help") }
            if "-h".startsWith(prefix) { candidates.add("-h") }
            for spec in specifications {
                if spec.repeatable() || !state.supplied(spec) {
                    if spec.name.startsWith(prefix) { candidates.add(spec.name) }
                    if let Some(alias) = spec.short { if alias.startsWith(prefix) { candidates.add(alias) } }
                }
            }
            for command in commands { if command.name.startsWith(prefix) { candidates.add(command.name) } }
        }
        if positionalSpecs.size != 0 && (!scanned.optionsEnabled || !optionToken(prefix)) {
            val index = scanned.positionals.size
            val tail = positionalSpecs[positionalSpecs.size - 1]
            val next: ValueSpec? = if index < positionalSpecs.size { Some(positionalSpecs[index]) }
                else if tail.repeatable { Some(tail) } else { None }
            for word in completeValue(next, prefix, "") {
                if !any(candidates, (candidate) => { candidate == word }) { candidates.add(word) }
            }
        }
        candidates
    }

    fn completeShort(state: ArgumentScan, prefix: String): List<String> {
        val clustered = stringSet()
        var index = 1
        while index < prefix.size {
            val name = "-${prefix[index]}"
            if name == "-h" { return [] }
            val spec = match find(name) { Some(value) => value, None => { return [] } }
            index += 1
            if !spec.repeatable() && (state.supplied(spec) || !clustered.add(spec.name)) { return [] }
            if !spec.flag {
                if index < prefix.size && prefix[index] == '=' { index += 1 }
                return completeValue(spec.typed, prefix.substring(index), prefix.substring(0, index))
            }
        }
        val candidates: List<String> = []
        for spec in specifications {
            if let Some(alias) = spec.short {
                if spec.repeatable() || (!state.supplied(spec) && !clustered.contains(spec.name)) { candidates.add(prefix + alias.substring(1)) }
            }
        }
        candidates
    }

    fn scan(arguments: List<String>, start: Int, path: String): Result<CliResult, CliError> {
        val state = ArgumentScan(arguments, start)
        val scanned = scanTokens(state)?
        if state.wantsHelp { return Ok(CliResult.Help(usage(path))) }
        var selected: ParsedCommand? = None
        if let Some(command) = scanned.child {
            match command.scan(arguments, state.index, "${path} ${command.name}")? {
                Help(text) => return Ok(CliResult.Help(text)),
                Run(parsed) => { selected = Some(parsed) },
            }
        }
        for spec in specifications {
            if spec.required && !state.values.contains(spec.name) { return Err(CliError(CliErrorKind.MissingRequired(spec.name))) }
        }
        Ok(CliResult.Run(ParsedCommand(state.values, state.flags, state.decoded, parsePositionals(scanned.positionals)?,
            scanned.positionals, name, selected)))
    }
}

fn helpDescription(description: String): String { if description == "" { "" } else { "  ${description}" } }

fn completeValue(spec: ValueSpec?, prefix: String, attached: String): List<String> {
    val candidates: List<String> = []
    val seen = stringSet()
    if let Some(value) = spec {
        for word in value.complete(prefix) {
            val candidate = attached + word
            if word.startsWith(prefix) && seen.add(candidate) { candidates.add(candidate) }
        }
    }
    candidates
}

/// 解析显式传入的参数列表，列表不含程序名；便于测试或转发已有参数。
pub fn parseArgs(spec: Command, arguments: List<String>): Result<CliResult, CliError> { spec.scan(arguments, 0, spec.name) }

/// 读取并解析当前进程的参数（不含程序名）；读取失败返回 `ReadArgs`。
pub fn parseArgs(spec: Command): Result<CliResult, CliError> {
    match args() {
        Ok(arguments) => parseArgs(spec, arguments),
        Err(problem) => Err(CliError(CliErrorKind.ReadArgs(problem))),
    }
}
