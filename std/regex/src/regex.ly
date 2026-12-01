import std.text.{StringBuilder}

extern fn lyraRegexCompile(pattern: String, caseSensitive: Bool): ManagedHandle;
extern fn lyraRegexValid(regex: ManagedHandle): Bool;
extern fn lyraRegexError(regex: ManagedHandle): String;
extern fn lyraRegexMatch(regex: ManagedHandle, input: String, full: Bool): Bool;
extern fn lyraRegexFind(regex: ManagedHandle, input: String, limit: Int): ManagedHandle;
extern fn lyraRegexFindFrom(regex: ManagedHandle, input: String, startByte: Int, startScalar: Int): ManagedHandle;
extern fn lyraRegexNextByte(matches: ManagedHandle): Int;
extern fn lyraRegexNextScalar(matches: ManagedHandle): Int;
extern fn lyraRegexByteStart(matches: ManagedHandle): Int;
extern fn lyraRegexByteEnd(matches: ManagedHandle): Int;
extern fn lyraRegexCount(matches: ManagedHandle): Int;
extern fn lyraRegexGroups(matches: ManagedHandle): Int;
extern fn lyraRegexStart(matches: ManagedHandle, matchIndex: Int, group: Int): Int;
extern fn lyraRegexEnd(matches: ManagedHandle, matchIndex: Int, group: Int): Int;
extern fn lyraRegexCapture(matches: ManagedHandle, matchIndex: Int, group: Int): String;
extern fn lyraRegexRewriteValid(regex: ManagedHandle, rewrite: String): Bool;
extern fn lyraRegexReplace(regex: ManagedHandle, input: String, rewrite: String, firstOnly: Bool): String;
extern fn lyraRegexNamedGroup(regex: ManagedHandle, name: String): Int;
extern fn lyraRegexQuote(input: String): String;
extern fn lyraTextCopyRange(text: String, start: Int, end: Int): String;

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

/// An independent lazy cursor over disjoint matches, taking one match per call.
pub class MatchIterator {
    val handle: ManagedHandle
    val input: String
    var byteOffset: Int = 0
    var scalarOffset: Int = 0

    init(handle: ManagedHandle, input: String) { this.handle = handle; this.input = input }

    fn take(): ManagedHandle? {
        if byteOffset > input.byteSize { return None }
        val found = lyraRegexFindFrom(handle, input, byteOffset, scalarOffset)
        if lyraRegexCount(found) == 0 {
            byteOffset = input.byteSize + 1
            return None
        }
        byteOffset = lyraRegexNextByte(found)
        scalarOffset = lyraRegexNextScalar(found)
        Some(found)
    }

    /// Return the next match. Empty matches advance one Unicode scalar.
    pub fn next(): Match? { Some(matchAt(take()?, 0)) }
}

/// A lazy searchable input. Each `for` loop creates a fresh cursor.
pub struct Matches(val handle: ManagedHandle, val input: String) {
    /// Start an independent scan at the beginning of the input.
    pub fn iterator(): MatchIterator { MatchIterator(handle, input) }
}

/// Escape text so it can be inserted in an RE2 expression as a literal.
pub fn quoteLiteral(input: String): String { lyraRegexQuote(input) }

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

    /// Search for literal text rather than parsing regex syntax.
    pub static fn literal(text: String, caseSensitive: Bool = true): Result<Regex, RegexError> {
        Regex.compile(quoteLiteral(text), caseSensitive)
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

    /// Evaluate matches lazily. This collection can be traversed multiple times.
    pub fn findMatches(input: String): Matches { Matches(handle, input) }

    /// Split at matches, preserving empty fields. Negative limit allows all fields; zero returns none.
    pub fn split(input: String, limit: Int = -1): List<String> {
        val fields: List<String> = []
        if limit == 0 { return fields }
        val iterator = findMatches(input).iterator()
        var previous = 0
        while limit < 0 || fields.size + 1 < limit {
            val found = match iterator.take() { None => { break }, Some(value) => value }
            fields.add(lyraTextCopyRange(input, previous, lyraRegexByteStart(found)))
            previous = lyraRegexByteEnd(found)
        }
        fields.add(lyraTextCopyRange(input, previous, input.byteSize))
        fields
    }

    /// Replace using RE2 rewrite syntax. `\0` is the whole match and `\1`–`\9` are captures.
    pub fn replaceAll(input: String, rewrite: String): Result<String, RegexError> {
        if !lyraRegexRewriteValid(handle, rewrite) { return Err(RegexError("invalid regex replacement")) }
        Ok(lyraRegexReplace(handle, input, rewrite, false))
    }

    /// Replace the first match with an RE2 rewrite template.
    pub fn replaceFirst(input: String, rewrite: String): Result<String, RegexError> {
        if !lyraRegexRewriteValid(handle, rewrite) { return Err(RegexError("invalid regex replacement")) }
        Ok(lyraRegexReplace(handle, input, rewrite, true))
    }

    /// Replace matches using a literal string, with no expansion of capture references.
    pub fn replaceLiteral(input: String, replacement: String, limit: Int = -1): String {
        replaceWith(input, (_: Match) => { replacement }, limit)
    }

    /// Replace matches in encounter order with the callback result.
    pub fn replaceWith(input: String, replacement: (Match) -> String, limit: Int = -1): String {
        val iterator = findMatches(input).iterator()
        val result = StringBuilder()
        var previous = 0
        var replaced = 0
        while limit < 0 || replaced < limit {
            val found = match iterator.take() { None => { break }, Some(value) => value }
            result.append(lyraTextCopyRange(input, previous, lyraRegexByteStart(found)))
            result.append(replacement(matchAt(found, 0)))
            previous = lyraRegexByteEnd(found)
            replaced += 1
        }
        if replaced == 0 { return input }
        result.append(lyraTextCopyRange(input, previous, input.byteSize))
        result.toString()
    }
}
