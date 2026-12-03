import std.io.{IoError}

extern fn lyraFsGlob(root: Bytes, pattern: String, includeHidden: Bool): ManagedHandle;

/// Match paths relative to `root`, returning native paths sorted by byte spelling.
/// Use `/` between pattern components. `*`, `?`, `[abc]`, `[a-z]`, and `[!abc]` match within a component.
/// A whole `**` component matches zero or more components. Escape a special character with `\`.
/// Matching is case-sensitive. By default, names starting with `.` require a literal leading dot in their component.
/// Links can appear in the results. Traversal visits real directories below the root.
pub fn glob(pattern: String, root: Path = Path.fromText(".").unwrap(), includeHidden: Bool = false): Result<List<Path>, IoError> {
    val matches = lyraFsGlob(root.bytes(), pattern, includeHidden)
    val status = lyraFsDirStatus(matches)
    if status != 0 { return Err(fsError("glob", status)) }
    val paths: List<Path> = []
    for index in 0..<lyraFsDirCount(matches) { paths.add(Path.fromBytes(lyraFsDirNameBytes(matches, index))?) }
    Ok(paths)
}
