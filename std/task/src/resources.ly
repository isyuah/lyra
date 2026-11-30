extern fn lyraResourceScopeCurrent(): ManagedHandle;
extern fn lyraResourceScopeAdopt(owner: ManagedHandle, cleanup: Task<Unit>): Bool;
extern fn lyraResourceScopeCancelled(owner: ManagedHandle): Bool;

/// Owns cleanups registered by this scope and its structured children.
pub class ResourceScope {
    val owner: ManagedHandle
    init(owner: ManagedHandle) { this.owner = owner }

    /// Owner used by SDK acquisitions that register cleanup at native delivery.
    pub fn nativeHandle(): ManagedHandle { owner }

    /// Observe cancellation of the owner from a cleanup running in its own context.
    pub fn cancelled(): Bool { lyraResourceScopeCancelled(owner) }

    /// Record cleanup before publishing a resource. A blocking acquisition should
    /// adopt the result in the same `blocking` block that obtains it.
    pub fn adopt<T>(resource: T, release: (T) -> Task<Unit>, cleanupTimeoutMs: Int? = None): T {
        val cleanup = async {
            if let Some(timeout) = cleanupTimeoutMs {
                match awaitOutcome(withTimeout(timeout, release(resource))) {
                    Completed(_) => {},
                    Failed(error) => throw error,
                    Cancelled(_) => throw Exception("resource cleanup deadline expired"),
                };
            } else { await release(resource) }
        }
        if !lyraResourceScopeAdopt(owner, cleanup) {
            throw Exception("resource adoption requires a live enclosing scope")
        }
        resource
    }
}

/// Run a scoped operation. Once its children finish, run adopted cleanups in
/// reverse order before returning, failing, or publishing cancellation.
pub async fn withResources<T>(body: (ResourceScope) -> Task<T>): T {
    await body(ResourceScope(lyraResourceScopeCurrent()))
}
