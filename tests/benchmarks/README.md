# 性能基准

在仓库根目录，使用已构建或已安装的 Lyra SDK 运行。脚本使用 Python 3.11 以上版本，应用对照另需本机 Go。Lyra SDK 自带原生编译和链接工具。

## 应用对照

```powershell
python tests/benchmarks/applications.py build/windows-release/bin/lyra.exe --output build/benchmarks/windows-applications.json
```

```sh
python3 tests/benchmarks/applications.py build/release/bin/lyra --output build/benchmarks/linux-applications.json
```

Lyra 和 Go 分别生成本机 Release 应用，以相同的 64 位整数结果核对 CLI；HTTP 应用使用相同的路径、状态码、JSON 正文和 HTTP/1 长连接。两端都限制同时处理的 handler 为 64。Lyra 复用预先构造的固定响应，避免把每请求 UTF-8 转字节算成服务端成本。负载由同一个 Python asyncio 客户端产生，每条连接顺序发送请求，校验响应状态、长度与正文。

- 构建使用包含 200 个函数的程序，分别记录冷缓存、无修改、函数体修改及再次无修改的耗时。临时 `LYRA_CACHE` 和 `GOCACHE` 相互隔离，Go 冷缓存阶段包含标准库编译。`--functions` 可以扩大输入规模。
- 启动测量包含创建进程、输出一个已验证结果和退出，以预热后样本报告 p50/p95。默认记录 10 次，`--runs` 可调整。
- HTTP 默认测 1、16、64 条连接，各启动五个全新的服务进程。每条连接先预热 10 次，再记录 1000 次请求。报告各轮吞吐、单请求延迟 p50/p95/p99，以及吞吐的样本分布。可用 `--http-runs`、`--requests`、`--warmups` 调整。
- `--lyra-http-mode with-accepted` 用 `Listener.withAccepted`，`--lyra-http-mode accept` 用手动 `Listener.accept` 循环；二者都绕过 `Router.serve` 并返回同一个固定响应。与默认 `router` 模式对比，可观察路由分派和每请求任务作用域的额外成本；Go 服务保持不变。`--lyra-http-capacity` 可调整 Lyra 的 handler 容量（1..64），默认 64。
- 内存记录服务接入负载前后的 RSS 和峰值 RSS。Windows 读取进程 Working Set，Linux 读取 `/proc/<pid>/status`。HTTP 样本另记录服务进程 CPU 时间和等效 CPU 核数。可执行文件大小单独记录。
- JSON 报告包含工具版本、编译器 SHA-256、Python 版本、平台和负载参数。脚本正常结束时通过应用的停机入口回收服务。

该负载的并发连接数固定，结果包含 Python 客户端和 loopback 开销。比较时保留同一台机器、相同参数和同一客户端，独立运行各平台基准，保存完整 JSON。需要研究最大吞吐时，应另用独立压测机提高到达率并观察服务端与客户端 CPU。

传入 `--gc-stats` 可以给每轮 Lyra HTTP 样本附上 `gc` 指标，涵盖预热、正式请求及停机。Go 仍按原方式运行。比较两次 Lyra 结果时使用同一开关设定。

要复验 HTTP 吞吐和 GC，可直接使用上述默认 5 轮 / 每连接 1000 请求，并添加 `--gc-stats`；Windows 与 Linux 分开运行，各自在同一台机器、低负载条件下比较两个实现。

## GC 基准

```powershell
python tests/benchmarks/managed_gc.py build/windows-release/bin/lyra.exe --output build/benchmarks/windows-gc.json
```

```sh
python3 tests/benchmarks/managed_gc.py build/release/bin/lyra --output build/benchmarks/linux-gc.json
```

脚本用包含 GC 观测的 SDK 编译一次 Release 应用，之后每轮从新进程运行。不需要 Go。每轮都核对整数求和结果，构建时间不计入，墙钟时间含进程启动与输出。结果保留每一轮原始数据、平台、版本和应用 SHA-256，不设固定性能门槛。

- `lists`：反复构造、读取并丢弃 `List<Int>`，默认 400 批，每批 4096 个整数。用 `--list-batches` 和 `--list-size` 调节。
- `tasks`：每批启动一组 Task，每个 Task 持有一个在挂起后才读取的对象。收到所有 Task 的就绪信号后才放行，不依赖睡眠。默认 5 批，每批 2000 个 Task；用 `--task-batches` 和 `--tasks-per-batch` 调节。
- `cache`：用 `--workloads cache` 运行，保留固定大小的缓存，不断替换其中的引用并验证读回的校验和。扩大 `--cache-batches` 可以在缓存大小不变的情况下观察稳态回收，`--cache-size` 控制同时存活的条目数。
- `cache-sparse`：保留一个大的引用列表，每批只替换末尾 64 项并校验读回结果。用 `--sparse-cache-size` 和 `--sparse-cache-batches` 控制列表长度和刷新批数，默认 250000 项、24000 批。
- `mixed`：用 `--workloads mixed` 运行，每批改写同一个缓存，并用临时列表和挂起任务计算并核对同一结果；缓存需要跨 `await` 保活。用 `--mixed-batches` 和 `--mixed-size` 控制批数和同时存活的条目数。

也可以直接给编译好的 Lyra 应用设置 `LYRA_GC_STATS=1`。应用用到 GC 时，会在正常退出时向 stderr 写一行以 `LYRA_GC_STATS ` 开头的 JSON；未开启时不采样。这个开关不主动触发收集，也不改变收集策略。

- `allocatedBytes` 是累计分配字节数；`heapBytes` 和 `heapFreeBytes` 是退出时的 GC 堆快照，不含已归还给系统的页。BDWGC 按自己的分配大小记账，精确后端按对象实际大小记账。`heapFreeBytes` 不用来推算存活对象大小。
- `minorCollections`、`majorCollections`、`promotedBytes` 和 `reclaimedBytes` 由精确后端报告，分别统计小回收、整堆回收、晋升和回收字节。
- `collections` 是初始化后的收集周期数。`pauseNs` 单独统计从开始暂停线程到恢复线程的窗口，记总耗时、最长停顿以及最近至多 4096 窗口的 p50/p95/p99。没有停顿时样本数为 0。
- 精确后端的 `allocation` 统计总分配次数、缓存命中和共享堆慢路径。`pausePhaseNs` 累计等待线程到达安全点、准备缓存和根、执行年轻代和整堆回收的耗时。`rememberedScanNs` 是年轻代回收耗时中用于扫描老代脏卡的部分。`pacing` 记录退出时两代分配预算、页与元数据容量和堆软目标。
- `peakRssBytes` 是整个应用进程的峰值常驻内存（Windows 为峰值 Working Set），与 GC 堆快照是不同指标。

## 多包 LSP

```powershell
python tests/benchmarks/lsp.py build/windows-release/bin/lyra.exe --output build/benchmarks/windows-lsp.json
```

```sh
python3 tests/benchmarks/lsp.py build/release/bin/lyra --packages 2 8 24 --functions 40 --runs 10
```

脚本创建有 2、8、24 个本地依赖包的应用，每个依赖公开 40 个函数。编辑器同时打开调用者和一个依赖文件，连续发送未保存的函数体修改，测量 `didChange` 到对应文档版本诊断发布的 p50/p95，计入服务端防抖。开始和结束时都用 CLI 全量检查确认程序有效；诊断出现错误、版本不符或服务退出会使测量失败。`--packages` 和 `--functions` 控制项目规模，完整检查耗时一并写入 JSON。

## 并行计算

```powershell
python tests/benchmarks/parallel_for.py build/windows-release/bin/lyra.exe
```

```sh
python3 tests/benchmarks/parallel_for.py build/release/bin/lyra --workers 1 2 4 --warmups 2 --runs 5
```

脚本在临时目录中编译一次 Release 应用，同一可执行文件依次在多个进程运行，每个进程只变更 `LYRA_PARALLEL_WORKERS`。每次运行用试除法统计 `[2, 2000000)` 中的素数，分块负责不重叠的区间，只在每块结束时用原子操作合并结果。每轮（包括预热）必须得到 **148,933** 个素数、总和 **142,913,828,922**，并核对进程实际报告的 Worker 容量。

使用随 SDK 链接的 libuv 单调时钟，测量从启动 `parallelFor` 到任务组完成的墙钟时间，包含调度与结果归并，不包含编译、进程启动、输入和打印。每个进程先丢弃预热样本，正式样本复用已启动的 Worker 池。输出中位数、最值及相对于第一组的加速比；`--workers 1 2 4 8` 可扩大对照范围。建议在同一台机器上关闭其他高占用任务后比较，结果会受可用 CPU、系统负载和频率调节影响。该脚本不注册到 CTest，也不设固定性能门槛。
