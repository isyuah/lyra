extern fn lyraRegexCompile(pattern: String, caseSensitive: Bool): ManagedHandle;
extern fn lyraRegexValid(regex: ManagedHandle): Bool;
extern fn lyraRegexError(regex: ManagedHandle): String;
extern fn lyraRegexMatch(regex: ManagedHandle, input: String, full: Bool): Bool;
extern fn lyraRegexFind(regex: ManagedHandle, input: String, limit: Int): ManagedHandle;
extern fn lyraRegexCount(matches: ManagedHandle): Int;
extern fn lyraRegexGroups(matches: ManagedHandle): Int;
extern fn lyraRegexStart(matches: ManagedHandle, matchIndex: Int, group: Int): Int;
extern fn lyraRegexEnd(matches: ManagedHandle, matchIndex: Int, group: Int): Int;
extern fn lyraRegexCapture(matches: ManagedHandle, matchIndex: Int, group: Int): String;
extern fn lyraRegexRewriteValid(regex: ManagedHandle, rewrite: String): Bool;
extern fn lyraRegexReplace(regex: ManagedHandle, input: String, rewrite: String): String;
extern fn lyraRegexNamedGroup(regex: ManagedHandle, name: String): Int;

/// A malformed expression, unsupported syntax or invalid replacement template.
pub struct RegexError(
    /// Explanation from the expression or replacement parser.
    pub val detail: String,
) {
    /// Describe the pattern or replacement error.
    pub fn message(): String { detail }
}

/// A match range in zero-based Unicode scalar indices.
pub struct Capture(
    /// Index of the first scalar of the capture.
    pub val start: Int,
    /// Index immediately after the last scalar of the capture.
    pub val end: Int,
    /// Text covered by this range.
    pub val text: String,
)

/// The full match and its explicit capture groups.
pub struct Match(
    /// Range and text of the whole match.
    pub val whole: Capture,
    /// One element per capture group in pattern order. Unmatched groups contain `None`.
    pub val groups: FrozenList<Capture?>,
)

fn capture(matches: ManagedHandle, index: Int, group: Int, start: Int): Capture {
    Capture(start, lyraRegexEnd(matches, index, group), lyraRegexCapture(matches, index, group))
}

fn matchAt(matches: ManagedHandle, index: Int): Match {
    val groups: List<Capture?> = []
    for group in 1..<lyraRegexGroups(matches) {
        val start = lyraRegexStart(matches, index, group)
        groups.add(if start >= 0 { Some(capture(matches, index, group, start)) } else { None })
    }
    Match(capture(matches, index, 0, lyraRegexStart(matches, index, 0)), FrozenList<Capture?>(groups))
}

/// A compiled RE2 expression over UTF-8 text.
pub class Regex {
    val handle: ManagedHandle
    init(handle: ManagedHandle) { this.handle = handle }

    /// Compile an RE2 pattern with Unicode scalar match positions.
    pub static fn compile(pattern: String, caseSensitive: Bool = true): Result<Regex, RegexError> {
        // RE2's \C matches one byte. Lyra match ranges always delimit Unicode scalars.
        val bytes = pattern.toBytes()
        var quoted = false
        var index = 0
        while index + 1 < bytes.size {
            if bytes[index] == 92 {
                val next = bytes[index + 1]
                if !quoted {
                    if next == 67 { return Err(RegexError("byte matching with \\C is unavailable for String")) }
                    quoted = next == 81
                    index += 1
                } else if next == 69 {
                    quoted = false
                    index += 1
                }
            }
            index += 1
        }
        val expression = lyraRegexCompile(pattern, caseSensitive)
        if lyraRegexValid(expression) { Ok(Regex(expression)) }
        else { Err(RegexError(lyraRegexError(expression))) }
    }

    /// Check whether the expression matches anywhere in `input`.
    pub fn matches(input: String): Bool { lyraRegexMatch(handle, input, false) }
    /// Check whether a match covers the entire input.
    pub fn matchesEntire(input: String): Bool { lyraRegexMatch(handle, input, true) }

    /// Index in `Match.groups` for a named capture.
    pub fn groupIndex(name: String): Int? {
        val group = lyraRegexNamedGroup(handle, name)
        if group < 0 { None } else { Some(group - 1) }
    }

    /// Return the first match and its captures, or `None`.
    pub fn find(input: String): Match? {
        val found = lyraRegexFind(handle, input, 1)
        if lyraRegexCount(found) == 0 { None } else { Some(matchAt(found, 0)) }
    }

    /// Find disjoint matches in order. An empty match advances one scalar.
    pub fn findAll(input: String, limit: Int = -1): List<Match> {
        val found = lyraRegexFind(handle, input, limit)
        val result: List<Match> = []
        for index in 0..<lyraRegexCount(found) { result.add(matchAt(found, index)) }
        result
    }

    /// Replace using RE2 rewrite syntax. `\0` is the whole match and `\1`–`\9` are captures.
    pub fn replaceAll(input: String, rewrite: String): Result<String, RegexError> {
        if !lyraRegexRewriteValid(handle, rewrite) { return Err(RegexError("invalid regex replacement")) }
        Ok(lyraRegexReplace(handle, input, rewrite))
    }
}
