class OrderedNode<K, V>(val key: K, val value: V, val left: OrderedNode<K, V>?, val right: OrderedNode<K, V>?) {
    val height: Int = 1 + higher(nodeHeight(left), nodeHeight(right))
    val size: Int = 1 + nodeSize(left) + nodeSize(right)
}

fn higher(first: Int, second: Int): Int { if first > second { first } else { second } }
fn nodeHeight<K, V>(node: OrderedNode<K, V>?): Int { node.map { it.height } ?? 0 }
fn nodeSize<K, V>(node: OrderedNode<K, V>?): Int { node.map { it.size } ?? 0 }

fn balanced<K, V>(key: K, value: V, left: OrderedNode<K, V>?, right: OrderedNode<K, V>?): OrderedNode<K, V> {
    val skew = nodeHeight(left) - nodeHeight(right)
    if skew > 1 {
        val parent = left.unwrap()
        if nodeHeight(parent.right) > nodeHeight(parent.left) {
            val middle = parent.right.unwrap()
            return OrderedNode(middle.key, middle.value,
                Some(OrderedNode(parent.key, parent.value, parent.left, middle.left)),
                Some(OrderedNode(key, value, middle.right, right)))
        }
        return OrderedNode(parent.key, parent.value, parent.left, Some(OrderedNode(key, value, parent.right, right)))
    }
    if skew < -1 {
        val parent = right.unwrap()
        if nodeHeight(parent.left) > nodeHeight(parent.right) {
            val middle = parent.left.unwrap()
            return OrderedNode(middle.key, middle.value,
                Some(OrderedNode(key, value, left, middle.left)),
                Some(OrderedNode(parent.key, parent.value, middle.right, parent.right)))
        }
        return OrderedNode(parent.key, parent.value, Some(OrderedNode(key, value, left, parent.left)), parent.right)
    }
    OrderedNode(key, value, left, right)
}

fn insertOrdered<K: Ord, V>(tree: OrderedNode<K, V>?, key: K, value: V): OrderedNode<K, V> {
    if let Some(node) = tree {
        val order = key.compareTo(node.key)
        if order < 0 { return balanced(node.key, node.value, Some(insertOrdered(node.left, key, value)), node.right) }
        if order > 0 { return balanced(node.key, node.value, node.left, Some(insertOrdered(node.right, key, value))) }
        return OrderedNode(node.key, value, node.left, node.right)
    }
    OrderedNode(key, value, None, None)
}

fn firstNode<K, V>(tree: OrderedNode<K, V>): OrderedNode<K, V> {
    var first = tree
    while let Some(child) = first.left { first = child }
    first
}

fn deleteOrdered<K: Ord, V>(tree: OrderedNode<K, V>, key: K): OrderedNode<K, V>? {
    val order = key.compareTo(tree.key)
    if order < 0 { return Some(balanced(tree.key, tree.value, deleteOrdered(tree.left.unwrap(), key), tree.right)) }
    if order > 0 { return Some(balanced(tree.key, tree.value, tree.left, deleteOrdered(tree.right.unwrap(), key))) }
    if tree.left == None { return tree.right }
    if let Some(right) = tree.right {
        val next = firstNode(right)
        Some(balanced(next.key, next.value, tree.left, deleteOrdered(right, next.key)))
    } else { tree.left }
}

fn pushLeft<K, V>(stack: List<OrderedNode<K, V>>, tree: OrderedNode<K, V>?): Unit {
    var current = tree
    while let Some(node) = current {
        stack.add(node)
        current = node.left
    }
}

/// A map ordered by `Ord`. Lookups and updates take logarithmic time.
pub class OrderedMap<K: Ord, V> {
    /// Keys whose `Ord` comparison defines ordering and equivalence.
    pub type KeyType = K
    /// Type stored for each key.
    pub type ValueType = V
    var root: OrderedNode<K, V>? = None
    /// Create an empty mapping ordered by the key's `Ord` implementation.
    pub init() {}

    /// Number of entries in the map.
    pub fn size(): Int { nodeSize(root) }

    /// Value for a key that compares equal, or `None` when it is absent.
    pub fn get(key: K): V? {
        var current = root
        while let Some(node) = current {
            val order = key.compareTo(node.key)
            if order == 0 { return Some(node.value) }
            current = if order < 0 { node.left } else { node.right }
        }
        None
    }

    /// Whether a stored key compares equal to `key`.
    pub fn contains(key: K): Bool { get(key) != None }

    /// Return the previous value if the key already existed.
    pub fn put(key: K, value: V): V? {
        val previous = get(key)
        root = Some(insertOrdered(root, key, value))
        previous
    }

    /// Remove the matching entry and return its old value, or `None` when absent.
    pub fn remove(key: K): V? {
        val previous = get(key)
        if previous != None { root = deleteOrdered(root.unwrap(), key) }
        previous
    }

    /// Remove all entries. Existing cursors can still traverse their snapshots.
    pub fn clear(): Unit { root = None }

    /// Find the first entry whose key is greater than or equal to `key`.
    pub fn lowerBound(key: K): MapEntry<K, V>? {
        var current = root
        var candidate: OrderedNode<K, V>? = None
        while let Some(node) = current {
            if node.key.compareTo(key) < 0 { current = node.right }
            else { candidate = Some(node); current = node.left }
        }
        candidate.map { MapEntry(it.key, it.value) }
    }

    /// Iterate a shallow snapshot in key order. The cursor retains only the current tree and a logarithmic stack.
    pub fn iterator(): IteratorValue<MapEntry<K, V>> {
        val pending: List<OrderedNode<K, V>> = []
        pushLeft(pending, root)
        IteratorValue<MapEntry<K, V>>(() => {
            if pending.size == 0 { return None }
            val node = pending.removeAt(pending.size - 1)
            pushLeft(pending, node.right)
            Some(MapEntry(node.key, node.value))
        })
    }
}

/// A logarithmic-time set with stable ascending iteration by `Ord`.
pub class OrderedSet<T: Ord> {
    /// Values whose `Ord` comparison defines ordering and equivalence.
    pub type Element = T
    val items: OrderedMap<T, Unit> = OrderedMap<T, Unit>()
    /// Create an empty set ordered by the element's `Ord` implementation.
    pub init() {}

    /// Number of distinct values in the set.
    pub fn size(): Int { items.size() }
    /// Whether a stored value compares equal to `item`.
    pub fn contains(item: T): Bool { items.contains(item) }
    /// Insert the value and return `true` if no equivalent value was present.
    pub fn add(item: T): Bool { items.put(item, {}) == None }
    /// Remove the equivalent value and report whether it was present.
    pub fn remove(item: T): Bool { items.remove(item) != None }
    /// Remove all values. Existing cursors can still traverse their snapshots.
    pub fn clear(): Unit { items.clear() }
    /// Return the smallest element greater than or equal to `item`, or `None` if absent.
    pub fn lowerBound(item: T): Option<T> { items.lowerBound(item).map { it.key } }
    /// Iterate a shallow snapshot in ascending order.
    pub fn iterator(): IteratorValue<T> {
        val cursor = items.iterator()
        IteratorValue<T>(() => { cursor.next().map { it.key } })
    }
}
