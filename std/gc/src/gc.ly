extern fn lyraGcStats(): ManagedHandle;
extern fn lyraGcStatsAllocated(stats: ManagedHandle): UInt;
extern fn lyraGcStatsHeap(stats: ManagedHandle): UInt;
extern fn lyraGcStatsFree(stats: ManagedHandle): UInt;
extern fn lyraGcStatsCollections(stats: ManagedHandle): UInt;
extern fn lyraGcStatsTotalPause(stats: ManagedHandle): UInt;
extern fn lyraGcStatsMaxPause(stats: ManagedHandle): UInt;
extern fn lyraGcStatsGenerational(stats: ManagedHandle): Bool;
extern fn lyraGcStatsMinor(stats: ManagedHandle): UInt;
extern fn lyraGcStatsMajor(stats: ManagedHandle): UInt;

/// Collection counts by generation, when the collector reports them.
pub struct GcGenerations(
    /// Collections limited to young objects.
    pub val minorCollections: UInt,
    /// Collections of the entire heap.
    pub val majorCollections: UInt,
) {}

/// Process-wide counters and current heap usage sampled from the garbage collector.
pub struct GcStats(
    /// Cumulative bytes allocated by the collector. Accounting can include allocator rounding.
    pub val allocatedBytes: UInt,
    /// Bytes reserved by the collector for object storage.
    pub val heapBytes: UInt,
    /// Unoccupied bytes within `heapBytes`. Allocation sizes and thread caches affect reuse.
    pub val heapFreeBytes: UInt,
    /// Completed collection cycles since collector startup.
    pub val collections: UInt,
    /// Sum of collector pause times in nanoseconds.
    pub val totalPauseNanoseconds: UInt,
    /// Longest collector pause in nanoseconds.
    pub val maxPauseNanoseconds: UInt,
    /// Collection breakdown for the precise collector. BDWGC returns `None`.
    pub val generations: GcGenerations?,
) {}

/// Read live GC counters without requesting a collection. Samples include allocations on runtime worker threads.
pub fn stats(): GcStats {
    val sample = lyraGcStats()
    GcStats(lyraGcStatsAllocated(sample), lyraGcStatsHeap(sample), lyraGcStatsFree(sample),
        lyraGcStatsCollections(sample), lyraGcStatsTotalPause(sample), lyraGcStatsMaxPause(sample),
        if lyraGcStatsGenerational(sample) { Some(GcGenerations(lyraGcStatsMinor(sample), lyraGcStatsMajor(sample))) }
        else { None })
}
