# std.gc

`stats()` 返回当前进程的 GC 快照。`allocatedBytes` 记录累计托管分配量，`heapBytes` 和 `heapFreeBytes` 分别记录 GC 管理的对象空间和其中的空闲空间。`collections`、`totalPauseNanoseconds` 和 `maxPauseNanoseconds` 可用于应用的监控和诊断。精确 GC 还通过 `generations` 提供年轻代与全堆回收次数；BDWGC 返回 `None`。

快照无需开启 `LYRA_GC_STATS`。该环境变量仍用于在进程退出时输出详细的分析报告，包括停顿分位数。手动请求回收可用内置 `gcCollect()`。
