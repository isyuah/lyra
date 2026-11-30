extern fn lyraResourceScopeCurrent(): ManagedHandle;
extern fn lyraResourceScopeAdopt(owner: ManagedHandle, cleanup: Task<Unit>): Bool;

/// Owns cleanups registered by this scope and its structured children.
pub class ResourceScope {
    val owner: ManagedHandle
    init(owner: ManagedHandle) { this.owner = owner }

    /// Owner used by SDK acquisitions that register cleanup at native delivery.
    pub fn nativeHandle(): ManagedHandle { owner }

    /// Record cleanup before publishing a resource. A blocking acquisition should
    /// adopt the result in the same `blocking` block that obtains it.
    pub fn adopt<T>(resource: T, release: (T) -> Task<Unit>): T {
        if !lyraResourceScopeAdopt(owner, async { await release(resource) }) {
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
