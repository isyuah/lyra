import std.fs.{FileKind, Path, WalkAction, createTempDir, removeDir, removeFile, stat, walk}
import std.io.{IoError}
import std.task.{ResourceScope, withResources}

/// Cleanup could not remove the fixture directory or one of its entries.
pub exception TempDirCleanupError

struct TemporaryEntry(val path: Path, val kind: FileKind)

fn removeTemporaryTree(path: Path): Result<Unit, IoError> {
    if stat(path, followSymlinks: false)? == None { return Ok({}) }
    val entries: List<TemporaryEntry> = []
    walk(path) { entry, info =>
        entries.add(TemporaryEntry(entry, info.kind))
        Ok(WalkAction.Descend)
    }?
    for offset in 0..<entries.size {
        val entry = entries[entries.size - 1 - offset]
        if entry.kind == FileKind.Directory { removeDir(entry.path)? }
        else { removeFile(entry.path)? }
    }
    Ok({})
}

fn releaseDirectory(path: Path): Unit {
    if let Err(error) = removeTemporaryTree(path) {
        throw TempDirCleanupError(error.message())
    }
}

async fn releaseDirectoryAsync(path: Path): Unit { await blocking { releaseDirectory(path) } }

/// Give a synchronous callback an exclusive directory under `parent` and clean it up on exit.
/// Cleanup unlinks symlinks and reports a `TempDirCleanupError` if an entry could not be removed.
pub fn withTempDir<T>(parent: Path, prefix: String = "lyra-test-", body: (Path) -> T): Result<T, IoError> throws TempDirCleanupError {
    val directory = createTempDir(parent, prefix)?
    defer releaseDirectory(directory)
    Ok(body(directory))
}

/// Give a task and its structured children an exclusive directory. Creation and
/// removal run on the blocking pool and the directory is removed before exit.
pub async fn withTempDirAsync<T>(parent: Path, body: (Path) -> Task<T>, prefix: String = "lyra-test-"): Result<T, IoError> throws TempDirCleanupError {
    await withResources<Result<T, IoError>>(async (scope: ResourceScope): Result<T, IoError> => {
        val creating: Task<Result<Path, IoError>> = blocking {
            val path = createTempDir(parent, prefix)?
            Ok(scope.adopt(path, releaseDirectoryAsync))
        }
        val directory = (await creating)?
        Ok(await body(directory))
    })
}
