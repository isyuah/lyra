import std.task.{ResourceScope, withResources}

extern fn lyraAsyncSemaphoreCreate(capacity: Int): ManagedHandle;
extern fn lyraAsyncSemaphoreAcquire(semaphore: ManagedHandle, scope: ManagedHandle, permits: Int): Task<Bool>;

/// A bounded FIFO pool of permits shared across tasks and execution domains.
pub class AsyncSemaphore {
    val handle: ManagedHandle
    /// Maximum number of permits held by tasks at the same time.
    pub val capacity: Int

    /// Create a semaphore with all permits available. Nonpositive capacity throws `BoundsError`.
    pub init(capacity: Int) {
        if capacity <= 0 { throw BoundsError("semaphore capacity must be positive") }
        this.capacity = capacity
        this.handle = lyraAsyncSemaphoreCreate(capacity)
    }

    /// Acquire all requested permits. The enclosing scope returns them after its children finish.
    pub async fn acquire(scope: ResourceScope, permits: Int = 1): Unit {
        if permits < 1 || permits > capacity { throw BoundsError("permit count exceeds semaphore capacity") }
        if !(await lyraAsyncSemaphoreAcquire(handle, scope.nativeHandle(), permits)) {
            Task.checkCancellation()
            throw Exception("permit acquisition requires a live enclosing scope")
        }
    }

    /// Run a callback under the requested number of permits, returning them on every exit path.
    pub async fn withPermits<T>(permits: Int, body: () -> Task<T>): T {
        await withResources<T>(async (scope: ResourceScope): T => {
            await acquire(scope, permits)
            await body()
        })
    }

    /// Run a callback with one permit.
    pub fn withPermit<T>(body: () -> Task<T>): Task<T> { withPermits<T>(1, body) }
}

/// A mutex for task bodies that may suspend. A task may acquire it once per critical section.
pub class AsyncMutex {
    val semaphore: AsyncSemaphore = AsyncSemaphore(1)

    /// Create an unlocked mutex for asynchronous callbacks.
    pub init() {}

    /// Run a callback and its structured children with exclusive access.
    pub fn withLock<T>(body: () -> Task<T>): Task<T> { semaphore.withPermit<T>(body) }
}

/// An asynchronous read/write lock. Waiting writers prevent later readers from passing them.
pub class AsyncRwLock {
    val semaphore: AsyncSemaphore = AsyncSemaphore(9223372036854775807)

    /// Create an asynchronous lock with no active readers or writer.
    pub init() {}

    /// Share access with readers ahead of any pending writer.
    pub fn withReadLock<T>(body: () -> Task<T>): Task<T> { semaphore.withPermit<T>(body) }

    /// Run a callback with exclusive access until it and its children finish.
    pub fn withWriteLock<T>(body: () -> Task<T>): Task<T> { semaphore.withPermits<T>(semaphore.capacity, body) }
}
