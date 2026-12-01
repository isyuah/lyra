import std.io.{writeError}
import std.os.{args}
import std.rand.{Random}
import std.text.{StringOps}

/// Configure a reproducible sequence of generated test cases.
pub struct FuzzOptions(
    /// Root seed for all cases, using all 64 bits.
    pub val seed: UInt = 0,
    /// Number of cases to execute.
    pub val iterations: Int = 1000,
    /// First case index, starting from zero.
    pub val firstIteration: Int = 0,
) {
    /// Read the arguments supplied by `lyra test --fuzz`, or use defaults for an empty argument list.
    pub static fn fromArgs(): Result<FuzzOptions, Error> {
        val values = args()?
        if values.size == 0 { return Ok(FuzzOptions()) }
        if values.size != 3 { return Err(Error("expected fuzz arguments: seed, iterations, firstIteration")) }
        val seed = values[0].parseUInt().toOption().toResult { Error("invalid fuzz seed") }?
        val count = values[1].parseInt().toOption().toResult { Error("invalid fuzz iteration count") }?
        val first = values[2].parseInt().toOption().toResult { Error("invalid first fuzz iteration") }?
        Ok(FuzzOptions(seed, count, first))
    }
}

/// Run `check` on independent SplitMix64 sequences selected by the root seed and case index.
/// On an exception, emit a replay command's seed and case index and propagate the original exception.
pub fn fuzz(options: FuzzOptions, check: (Random, Int) -> Unit): Unit {
    if options.iterations < 1 || options.firstIteration < 0 ||
        options.iterations - 1 > 9223372036854775807 - options.firstIteration {
        throw BoundsError("fuzz iteration range is invalid")
    }
    for offset in 0..<options.iterations {
        val index = options.firstIteration + offset
        val random = Random(options.seed ^ index.toUInt64Checked().unwrap())
        try { check(random, index) }
        catch {
            val _ = writeError("fuzz replay: --fuzz --seed ${options.seed} --iteration ${index}\n")
            throw
        }
    }
}

/// Run a generator and property check using the configured runner arguments.
pub fn fuzz(check: (Random, Int) -> Unit): Unit { fuzz(FuzzOptions.fromArgs().unwrap(), check) }
