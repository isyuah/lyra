/// A double-ended queue with amortized constant-time push and pop at both ends.
pub class Deque<T> {
    var slots: List<T?> = [None, None, None, None]
    var head: Int = 0
    var count: Int = 0

    /// Construct an empty queue.
    pub init() {}

    /// Number of items currently in the queue.
    pub fn size(): Int { count }

    fn reserve(): Unit {
        if count != slots.size { return }
        val expanded: List<T?> = []
        for index in 0..<count { expanded.add(slots[(head + index) % count]) }
        for index in 0..<count { expanded.add(None) }
        slots = expanded
        head = 0
    }

    /// Append an item at the back.
    pub fn pushBack(value: T): Unit {
        reserve()
        slots[(head + count) % slots.size] = Some(value)
        count += 1
    }

    /// Insert an item at the front.
    pub fn pushFront(value: T): Unit {
        reserve()
        head = if head == 0 { slots.size - 1 } else { head - 1 }
        slots[head] = Some(value)
        count += 1
    }

    /// Remove the next item at the front, or return `None` when empty.
    pub fn popFront(): Option<T> {
        if count == 0 { return None }
        val value = slots[head]
        slots[head] = None
        head = (head + 1) % slots.size
        count -= 1
        value
    }

    /// Remove the last item at the back, or return `None` when empty.
    pub fn popBack(): Option<T> {
        if count == 0 { return None }
        count -= 1
        val index = (head + count) % slots.size
        val value = slots[index]
        slots[index] = None
        value
    }

    /// Remove all items and retain the allocated slots for reuse.
    pub fn clear(): Unit {
        val capacity = slots.size
        for offset in 0..<count { slots[(head + offset) % capacity] = None }
        head = 0
        count = 0
    }
}

/// A binary priority queue. `compare(left, right) < 0` gives `left` priority.
pub class Heap<T> {
    val items: List<T> = []
    val compare: (T, T) -> Int

    /// Construct an empty priority queue with the supplied ordering.
    pub init(compare: (T, T) -> Int) { this.compare = compare }

    /// Number of items in the heap.
    pub fn size(): Int { items.size }

    /// View the highest-priority item without removing it.
    pub fn peek(): Option<T> { items.firstOrNone() }

    /// Remove all items and keep the heap's comparison function.
    pub fn clear(): Unit { items.clear() }

    /// Insert an item in logarithmic time.
    pub fn push(value: T): Unit {
        var index = items.size
        items.add(value)
        while index > 0 {
            val parent = (index - 1) / 2
            if compare(items[parent], value) <= 0 { break }
            items[index] = items[parent]
            index = parent
        }
        items[index] = value
    }

    /// Remove the highest-priority item in logarithmic time.
    pub fn pop(): Option<T> {
        if items.size == 0 { return None }
        val first = items[0]
        val last = items.removeAt(items.size - 1)
        if items.size == 0 { return Some(first) }
        var index = 0
        while index < items.size / 2 {
            val left = index * 2 + 1
            val right = left + 1
            val child = if right < items.size && compare(items[right], items[left]) < 0 { right } else { left }
            if compare(last, items[child]) <= 0 { break }
            items[index] = items[child]
            index = child
        }
        items[index] = last
        Some(first)
    }
}

/// Construct a minimum heap using the elements' total order.
pub fn minHeap<T: Ord>(): Heap<T> { Heap<T>((left: T, right: T) => { left.compareTo(right) }) }
