import std.io.{CloseError, IoError, IoErrorKind}
import std.task.{ResourceScope, withResources}

extern fn lyraFsNewLock(): ManagedHandle;
extern fn lyraFsTryLock(lock: ManagedHandle, path: Bytes, exclusive: Bool, create: Bool): Int;
extern fn lyraFsLockClose(lock: ManagedHandle): Int;

/// Whole-file lock mode. Multiple shared locks can coexist, while an exclusive lock excludes both modes.
pub enum FileLockMode {
    /// Allow other shared holders while excluding exclusive acquisition.
    Shared,
    /// Exclude both shared and exclusive acquisition by other handles.
    Exclusive,
}

/// An acquired lock on an open file. Closing one alias releases the lock for every alias.
pub class FileLock {
    val handle: ManagedHandle
    init(handle: ManagedHandle) { this.handle = handle }

    /// Release the lock and close its handle. Repeat calls succeed. Native failures throw `CloseError`.
    pub fn close(): Unit {
        val status = lyraFsLockClose(handle)
        if status != 0 { throw CloseError(fsError("close file lock", status).message()) }
    }
}

/// Try to lock a regular file without waiting. `None` means another handle holds a conflicting lock.
/// With `create` enabled, create a missing file without truncating an existing one.
pub fn tryFileLock(path: Path, mode: FileLockMode = FileLockMode.Exclusive, create: Bool = false): Result<FileLock?, IoError> {
    val lock = FileLock(lyraFsNewLock())
    match lyraFsTryLock(lock.handle, path.bytes(), mode == FileLockMode.Exclusive, create) {
        0 => Ok(Some(lock)),
        -3 => Ok(None),
        status => Err(fsError("tryFileLock", status)),
    }
}

/// Try to acquire a lock, returning `Busy` on contention. Release it whenever `body` exits.
pub fn withFileLock<T>(path: Path, body: () -> Result<T, IoError>, mode: FileLockMode = FileLockMode.Exclusive,
    create: Bool = false): Result<T, IoError> {
    val lock = (tryFileLock(path, mode, create)?).toResult { IoError(IoErrorKind.Busy, "withFileLock") }?
    defer lock.close()
    body()
}

/// Wait for a lock with cancellable sleeps between attempts. Use a task deadline to bound the wait.
/// Hold the lock while `body` and its structured children run, releasing it on success, failure or cancellation.
pub async fn withFileLockAsync<T>(path: Path, body: () -> Task<Result<T, IoError>>, mode: FileLockMode = FileLockMode.Exclusive,
    create: Bool = false): Result<T, IoError> {
    await withResources<Result<T, IoError>>(async (scope: ResourceScope): Result<T, IoError> => {
        val lock = scope.adopt(FileLock(lyraFsNewLock()), async (held: FileLock): Unit => {
            await blocking { held.close() }
        })
        val bytes = path.bytes()
        val exclusive = mode == FileLockMode.Exclusive
        var status = await blocking { lyraFsTryLock(lock.handle, bytes, exclusive, create) }
        while status == -3 {
            await sleepMs(25)
            status = await blocking { lyraFsTryLock(lock.handle, bytes, exclusive, create) }
        }
        if status == 0 { await body() } else { Err(fsError("withFileLockAsync", status)) }
    })
}
