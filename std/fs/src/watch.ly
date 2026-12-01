import std.io.{IoError, IoErrorKind}
import std.task.{ResourceScope, withResources}

extern fn lyraFsWatchOpen(directory: Bytes, filter: Bytes, capacity: Int, scope: ManagedHandle): Task<ManagedHandle>;
extern fn lyraFsWatchNext(watch: ManagedHandle): Task<ManagedHandle>;
extern fn lyraFsWatchStatus(result: ManagedHandle): Int;
extern fn lyraFsWatchKind(result: ManagedHandle): Int;
extern fn lyraFsWatchName(result: ManagedHandle): Bytes;
extern fn lyraFsWatchOpened(result: ManagedHandle): ManagedHandle;

/// A change to an entry. The path is the native name relative to the watched directory.
/// Names may repeat and a rename can appear as separate removal and creation events.
pub enum WatchEvent {
    /// A name appeared, including through a rename into the directory.
    Created(Path),
    /// The host reported a content or metadata change.
    Modified(Path),
    /// A name disappeared, including through a rename out of the directory.
    Removed(Path),
    /// Take a fresh filesystem snapshot. Changes were lost or the watched directory moved or disappeared.
    Rescan,
}

/// A scoped stream of native filesystem notifications.
pub class FileWatcher {
    val handle: ManagedHandle
    init(handle: ManagedHandle) { this.handle = handle }

    /// Wait for the next event, with one pending read at a time. Cancelling a read leaves an undelivered event available.
    /// Once a `Rescan` is delivered, queuing resumes if the native watch still has coverage.
    /// After the scope ends, reads return `Closed`.
    pub async fn next(): Result<WatchEvent, IoError> {
        val result = await lyraFsWatchNext(handle)
        val status = lyraFsWatchStatus(result)
        if status != 0 { return Err(fsError("watch next", status)) }
        val kind = lyraFsWatchKind(result)
        if kind == 3 { return Ok(WatchEvent.Rescan) }
        val name = Path.fromBytes(lyraFsWatchName(result))?
        Ok(match kind { 0 => WatchEvent.Created(name), 1 => WatchEvent.Modified(name), _ => WatchEvent.Removed(name) })
    }
}

/// Watch the direct entries of an existing directory while `body` and its child tasks run.
/// If the queue exceeds `capacity` or the OS loses notifications, accumulated changes are replaced with `Rescan`.
/// If the watch ends because of a native failure, `next` delivers `Rescan` and then reports the error.
pub async fn withDirectoryWatch<T>(path: Path, body: (FileWatcher) -> Task<Result<T, IoError>>,
    capacity: Int = 256): Result<T, IoError> {
    await withWatch(path.bytes(), b"", body, capacity)
}

/// Watch one filename in its existing parent directory while `body` and its child tasks run.
/// The name can be absent on entry. Deletion and later recreation or atomic replacement remain observable.
pub async fn withFileWatch<T>(path: Path, body: (FileWatcher) -> Task<Result<T, IoError>>,
    capacity: Int = 256): Result<T, IoError> {
    val name = path.name().toResult { IoError(IoErrorKind.Invalid, "watch file") }?
    val status = lyraFsPathNameStatus(name)
    if status != 0 { return Err(fsError("watch file", status)) }
    await withWatch(path.parent().map { it.bytes() } ?? b".", name, body, capacity)
}

async fn withWatch<T>(directory: Bytes, filter: Bytes, body: (FileWatcher) -> Task<Result<T, IoError>>,
    capacity: Int): Result<T, IoError> {
    await withResources<Result<T, IoError>>(async (scope: ResourceScope): Result<T, IoError> => {
        val result = await lyraFsWatchOpen(directory, filter, capacity, scope.nativeHandle())
        val status = lyraFsWatchStatus(result)
        if status != 0 { return Err(fsError("open watch", status)) }
        await body(FileWatcher(lyraFsWatchOpened(result)))
    })
}
