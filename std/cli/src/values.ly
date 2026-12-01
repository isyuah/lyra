import std.collections.{HashMap, stringMap}
import std.text.{StringOps}

/// Decode an argument value and supply the candidates available to shell completion.
pub struct CliValue<T>(
    /// Value label displayed in help and invalid-value diagnostics.
    pub val label: String,
    /// Decode the entire argument token or return a description of the invalid value.
    pub val parse: (String) -> Result<T, String>,
    /// Return candidate values for the current token prefix. The default returns no candidates.
    pub val complete: (String) -> List<String> = (_) => { [] },
) {}

/// Preserve the entire argument as a string, including the empty string.
pub fn stringValue(): CliValue<String> { CliValue<String>("text", (text) => { Ok(text) }) }

/// Parse one complete signed decimal integer.
pub fn intValue(): CliValue<Int> {
    CliValue<Int>("integer", (text) => {
        match text.parseInt() { Ok(value) => Ok(value), Err(_) => Err("expected a decimal integer") }
    })
}

/// Parse a decimal floating-point value.
pub fn floatValue(): CliValue<Float> {
    CliValue<Float>("number", (text) => {
        match text.parseFloat() { Ok(value) => Ok(value), Err(_) => Err("expected a decimal number") }
    })
}

/// Accept exactly `true` or `false` as a value-taking option or positional.
pub fn boolValue(): CliValue<Bool> {
    choiceValue<Bool>("true or false", [CliChoice<Bool>("true", true), CliChoice<Bool>("false", false)])
}

/// One accepted spelling for a typed choice.
pub struct CliChoice<T>(
    /// The exact case-sensitive spelling accepted by the parser.
    pub val name: String,
    /// The typed value returned when the spelling matches.
    pub val value: T,
) {}

/// Accept exact case-sensitive choices and provide them to completion in declaration order.
pub fn choiceValue<T>(label: String, choices: List<CliChoice<T>>): CliValue<T> {
    val byName: HashMap<String,T> = stringMap<T>()
    val names: List<String> = []
    for choice in choices {
        if byName.contains(choice.name) { throw Exception("duplicate CLI choice: ${choice.name}") }
        byName.put(choice.name, choice.value);
        names.add(choice.name)
    }
    if names.size == 0 { throw Exception("a CLI choice list must not be empty") }
    CliValue<T>(label, (text) => {
        match byName.get(text) { Some(value) => Ok(value), None => Err("unknown choice") }
    }, (prefix) => {
        val result: List<String> = []
        for name in names { if name.startsWith(prefix) { result.add(name) } }
        result
    })
}

/// A typed option key shared by the command declaration and its parsed result.
pub class ValueOption<T>(
    /// The long option spelling including `--`, such as `--port`.
    pub val name: String,
    /// Decoder and completion candidates for the option value.
    pub val value: CliValue<T>,
    /// Require at least one occurrence during parsing.
    pub val required: Bool = false,
    /// Accept multiple occurrences and keep their values in command-line order.
    pub val repeatable: Bool = false,
    /// Description shown beside the option in help.
    pub val description: String = "",
) {}

/// A named typed position in a leaf command. A repeatable argument absorbs the tail.
pub class ValueArgument<T>(
    /// The positional argument name shown in help and errors.
    pub val name: String,
    /// Decoder and completion candidates for this position.
    pub val value: CliValue<T>,
    /// Require a value at this position. Required positions precede optional ones.
    pub val required: Bool = true,
    /// Consume every remaining positional value. Only the final position can repeat.
    pub val repeatable: Bool = false,
    /// Description shown beside the positional argument in help.
    pub val description: String = "",
) {}

struct ValueSpec(
    val name: String, val label: String, val required: Bool, val repeatable: Bool, val description: String,
    val key: Any, val decode: (String) -> Result<Any, String>, val complete: (String) -> List<String>,
) {}

fn eraseValue<T>(codec: CliValue<T>): (String) -> Result<Any, String> {
    (text: String) => {
        match codec.parse(text) {
            Ok(value) => {
                val erased: Any = value
                Ok(erased)
            },
            Err(problem) => Err(problem),
        }
    }
}

class ParsedValues(val key: Any) {
    val values: List<Any> = []

    fn add(spec: ValueSpec, text: String): Result<Unit, CliError> {
        match spec.decode(text) {
            Ok(value) => { values.add(value); Ok({}) },
            Err(_) => Err(CliError(CliErrorKind.InvalidValue(spec.name, spec.label))),
        }
    }

    fn items<T>(): List<T> {
        val result: List<T> = []
        for item in values { result.add((item as? T).unwrap()) }
        result
    }
}
