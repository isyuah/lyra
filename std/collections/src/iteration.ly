/// A synchronous one-pass cursor. `None` ends the traversal.
pub trait Iterator {
    /// The item yielded by this cursor.
    type Item
    /// Advance to the next item, distinguishing an optional item from exhaustion.
    fn next(): Option<Item>
}

/// An asynchronous one-pass cursor following the language's `for await` protocol.
pub trait AsyncIterator {
    /// The item yielded by this cursor. A fallible stream can yield `Result` items.
    type Item
    /// Await the next item or the end of the traversal.
    async fn next(): Option<Item>
}

/// A one-pass synchronous cursor backed by a caller-supplied operation.
pub class IteratorValue<T>(val advance: () -> Option<T>) {
    /// The item yielded by the operation.
    pub type Item = T
    /// Advance once, reporting exhaustion as `None`.
    pub fn next(): Option<T> { advance() }
    /// Use this cursor as the source of a `for` loop.
    pub fn iterator(): IteratorValue<T> { this }
}

/// A one-pass asynchronous cursor backed by a caller-supplied operation.
pub class AsyncIteratorValue<T>(val advance: () -> Task<Option<T>>) {
    /// The item yielded by the operation.
    pub type Item = T
    /// Await the next item or exhaustion.
    pub async fn next(): Option<T> { await advance() }
    /// Use this cursor as the source of a `for await` loop.
    pub fn asyncIterator(): AsyncIteratorValue<T> { this }
}

/// Wrap a synchronous cursor operation in a source that can be used by `for`.
pub fn iterator<T>(advance: () -> Option<T>): IteratorValue<T> { IteratorValue<T>(advance) }

/// Wrap an asynchronous cursor operation in a source that can be used by `for await`.
pub fn asyncIterator<T>(advance: () -> Task<Option<T>>): AsyncIteratorValue<T> { AsyncIteratorValue<T>(advance) }

/// Lazily transform a cursor. Each source item is requested only as needed.
pub fn mapIterator<T, U>(source: dyn Iterator<Item=T>, transform: (T) -> U): IteratorValue<U> {
    iterator<U>(() => { source.next().map(transform) })
}

/// Lazily skip source items until the predicate accepts one or the cursor ends.
pub fn filterIterator<T>(source: dyn Iterator<Item=T>, predicate: (T) -> Bool): IteratorValue<T> {
    iterator<T>(() => {
        while let Some(item) = source.next() { if predicate(item) { return Some(item) } }
        None
    })
}
