/// A common lookup interface for immutable and mutable maps.
pub trait ReadOnlyMap {
    /// Type used to look up entries.
    type KeyType
    /// Type stored for each key.
    type ValueType
    /// Number of key-value pairs currently in the map.
    fn size(): Int
    /// Whether the map contains a matching key.
    fn contains(key: KeyType): Bool
    /// Value for a matching key, or `None` when the key is absent.
    fn get(key: KeyType): Option<ValueType>
}

/// A common membership interface for immutable and mutable sets.
pub trait ReadOnlySet {
    /// Type of values stored in the set.
    type Element
    /// Number of distinct values currently in the set.
    fn size(): Int
    /// Whether the set contains a matching value.
    fn contains(item: Element): Bool
}

/// A shallow immutable hash mapping with independent lazy cursors.
pub class FrozenMap<Key, Value> {
    /// Type compared using the snapshot's key equality rules.
    pub type KeyType = Key
    /// Type stored for each key.
    pub type ValueType = Value
    val items: HashMap<Key, Value>
    init(items: HashMap<Key, Value>) { this.items = items }

    /// Number of entries in the snapshot.
    pub fn size(): Int { items.size() }
    /// Whether the snapshot contains a matching key.
    pub fn contains(key: Key): Bool { items.contains(key) }
    /// Value for a matching key, or `None` when the key is absent.
    pub fn get(key: Key): Option<Value> { items.get(key) }
    /// Open an independent cursor over entries in unspecified order.
    pub fn iterator(): IteratorValue<MapEntry<Key, Value>> { items.immutableIterator() }
}

/// A shallow immutable hash set. Iteration uses the snapshot's equality rules.
pub class FrozenSet<T> {
    /// Type compared using the snapshot's membership rules.
    pub type Element = T
    val items: FrozenMap<T, Unit>
    init(items: FrozenMap<T, Unit>) { this.items = items }

    /// Number of distinct values in the snapshot.
    pub fn size(): Int { items.size() }
    /// Whether the snapshot contains a matching value.
    pub fn contains(item: T): Bool { items.contains(item) }
    /// Open an independent cursor over values in unspecified order.
    pub fn iterator(): IteratorValue<T> {
        val cursor = items.iterator()
        IteratorValue<T>(() => { cursor.next().map { it.key } })
    }
}
