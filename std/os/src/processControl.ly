import std.io.{IoError}

extern fn lyraOsProcessPriority(pid: Int): ManagedHandle;
extern fn lyraOsPriorityStatus(sample: ManagedHandle): Int;
extern fn lyraOsPriorityValue(sample: ManagedHandle): Int;
extern fn lyraOsSetProcessPriority(pid: Int, priority: Int): Int;
extern fn lyraOsProcessAffinity(pid: Int): ManagedHandle;
extern fn lyraOsAffinityStatus(sample: ManagedHandle): Int;
extern fn lyraOsAffinityCount(sample: ManagedHandle): Int;
extern fn lyraOsAffinityAt(sample: ManagedHandle, index: Int): Int;
extern fn lyraOsAffinityInput(count: Int): ManagedHandle;
extern fn lyraOsAffinityInputSet(input: ManagedHandle, index: Int, cpu: Int): Unit;
extern fn lyraOsSetProcessAffinity(pid: Int, input: ManagedHandle, count: Int): Int;

/// Read priority on a scale from -20 (highest) to 19 (lowest).
/// Linux reads the thread identified by `pid`. Windows maps the process priority class onto the scale.
pub fn processPriority(pid: Int = processId()): Result<Int, IoError> {
    val sample = lyraOsProcessPriority(pid)
    val status = lyraOsPriorityStatus(sample)
    if status == 0 { Ok(lyraOsPriorityValue(sample)) } else { Err(osError("processPriority", status)) }
}

/// Set priority in `-20..19`. Windows rounds to a supported priority class.
/// Linux sets the thread identified by `pid`, the main thread when given a process ID.
pub fn setProcessPriority(priority: Int, pid: Int = processId()): Result<Unit, IoError> {
    val status = lyraOsSetProcessPriority(pid, priority)
    if status == 0 { Ok({}) } else { Err(osError("setProcessPriority", status)) }
}

/// Read the allowed logical CPU IDs in ascending order.
/// Linux reads the thread identified by `pid`. Windows IDs are `group * 64 + index` for a single processor group.
pub fn processAffinity(pid: Int = processId()): Result<FrozenList<Int>, IoError> {
    val sample = lyraOsProcessAffinity(pid)
    val status = lyraOsAffinityStatus(sample)
    if status != 0 { return Err(osError("processAffinity", status)) }
    val cpus: List<Int> = []
    for index in 0..<lyraOsAffinityCount(sample) { cpus.add(lyraOsAffinityAt(sample, index)) }
    Ok(FrozenList(cpus))
}

/// Replace the affinity mask. The CPU list must be nonempty, and duplicates are treated as one CPU.
/// Linux applies the mask to the thread identified by `pid` and intersects it with OS restrictions.
/// Windows sets a single-group process mask. Processes spanning processor groups return `Unsupported`.
pub fn setProcessAffinity(cpus: FrozenList<Int>, pid: Int = processId()): Result<Unit, IoError> {
    val input = lyraOsAffinityInput(cpus.size)
    for index in 0..<cpus.size { lyraOsAffinityInputSet(input, index, cpus[index]) }
    val status = lyraOsSetProcessAffinity(pid, input, cpus.size)
    if status == 0 { Ok({}) } else { Err(osError("setProcessAffinity", status)) }
}
