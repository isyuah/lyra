import metrics.{parseLine, summary}
import std.cli.{Command, ParsedCommand, parseArgs}
import std.config.{Config, ConfigError, intKey, stringKey}
import std.io.{File, IoError, LineReader, writeError}
import std.jsonl.{JsonlErrorKind, jsonlReader}

fn aggregate(input: LineReader): Result<Unit,IoError> {
    val reader = jsonlReader(input, parseLine)
    var rows = 0
    var total = 0
    var rejected = 0
    while let Some(record) = reader.next()? {
        match record.value {
            Ok(reading) => { rows += 1; total += reading.delta; },
            Err(problem) => {
                val message = match problem.kind { JsonlErrorKind.Decode(_) => "invalid JSON reading", _ => problem.message() }
                writeError("line ${record.lineNumber}: ${message}\n")?
                rejected += 1;
            },
        }
    }
    print(summary(rows, total, rejected))
    Ok({})
}

fn fail(message: String, status: Int): Int {
    match writeError(message + "\n") {
        Ok(_) => status,
        Err(problem) => throw Exception(problem.message()),
    }
}

fn readInput(path: String, limit: Int): Result<Unit,IoError> {
    if path == "-" { return aggregate(LineReader.stdin(maxBytes: limit)?) }
    val file = File.openRead(path)?
    defer file.close()
    aggregate(LineReader.fromFile(file, maxBytes: limit)?)
}

struct InputSettings(val path: String, val maxLineBytes: Int)

fn loadInputSettings(arguments: ParsedCommand): Result<InputSettings,ConfigError> {
    val loaded = arguments.value("--config").map { Config.load(it) }.transpose()?
    val config = loaded ?? Config.empty()
    val input = stringKey("input", "-", cliName: Some("--input"), envName: Some("LYRA_STATS_INPUT"))
    val maxBytes = intKey("maxLineBytes", 1048576, cliName: Some("--max-line-bytes"), envName: Some("LYRA_STATS_MAX_LINE_BYTES"))
    val path = config.get(input, Some(arguments))?
    val limit = config.get(maxBytes, Some(arguments))?
    Ok(InputSettings(path, limit))
}

fn main(): Int {
    val spec = Command("stats").option("--input").option("--config").option("--max-line-bytes")
    val arguments = match parseArgs(spec) {
        Ok(Run(command)) => command,
        Ok(Help(text)) => { print(text); return 0 },
        Err(problem) => return fail(problem.message(), 2),
    }
    if arguments.positionals.size != 0 { return fail("stats does not take positional arguments", 2) }
    val settings = match loadInputSettings(arguments) {
        Ok(loaded) => loaded,
        Err(problem) => return fail(problem.message(), 2),
    }
    if settings.maxLineBytes <= 0 { return fail("maxLineBytes must be positive", 2) }
    match readInput(settings.path, settings.maxLineBytes) {
        Ok(_) => 0,
        Err(problem) => {
            val source = if settings.path == "-" { "stdin" } else { "input" }
            fail("cannot read ${source}: ${problem.message()}", 1)
        },
    }
}
