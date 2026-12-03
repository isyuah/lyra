import std.io.{IoError}
import std.time.{Duration}

extern fn lyraOsCpuCount(): Int;
extern fn lyraOsMemoryInfo(): ManagedHandle;
extern fn lyraOsMemoryStatus(sample: ManagedHandle): Int;
extern fn lyraOsMemoryTotal(sample: ManagedHandle): UInt;
extern fn lyraOsMemoryAvailable(sample: ManagedHandle): UInt;
extern fn lyraOsUptimeMillis(): Int;

/// The number of online logical processors on the host, before process affinity restrictions.
pub fn cpuCount(): Result<Int, IoError> {
    val count = lyraOsCpuCount()
    if count < 0 { Err(osError("cpuCount", -count)) } else { Ok(count) }
}

/// A sample of host physical memory in bytes.
pub struct MemoryInfo(
    /// Physical memory visible to the host operating system.
    pub val totalBytes: UInt,
    /// Memory the host estimates it can make available for new allocations.
    pub val availableBytes: UInt,
) {}

/// Read host memory totals. Process limits and container quotas are outside this measurement.
pub fn memoryInfo(): Result<MemoryInfo, IoError> {
    val sample = lyraOsMemoryInfo()
    val status = lyraOsMemoryStatus(sample)
    if status != 0 { Err(osError("memoryInfo", -status)) }
    else { Ok(MemoryInfo(lyraOsMemoryTotal(sample), lyraOsMemoryAvailable(sample))) }
}

/// Elapsed time since system boot, including suspend time, reported in whole milliseconds.
pub fn uptime(): Result<Duration, IoError> {
    val millis = lyraOsUptimeMillis()
    if millis < 0 { Err(osError("uptime", -millis)) } else { Ok(Duration.fromMilliseconds(millis)) }
}
