# 原生 GC 与 Task 接口

本页面向编译器后端和原生库作者，描述 [managed.h](managed.h)、[tasks.h](tasks.h) 的实验性 C ABI，以及 LLVM 后端用它生成的 Task 状态机。C++ 测试直接驱动 Runtime；下文列出的源码测试另从 `.ly` 文件构建并运行可执行程序。

## M2：谁保活对象？

- `lyraGcAllocTyped<T, Offsets...>(count)` 为原生对象或连续数组登记托管引用字段的偏移，`lyraGcAllocRefs<Pointer>(count)` 专用于引用数组。`lyraGcAlloc(bytes)` 是 BDWGC 的无布局分配入口；`lyraGcAllocAtomic(bytes)` 用于不含托管引用的对象和字节区。带布局的分配清零，原子分配不保证清零。零字节对象仍有独立身份。普通分配失败是致命错误。
- 默认构建第一次在主线程分配时初始化 BDWGC。阻塞池、并行执行器和 `CCallback` 入口登记调用线程；`CCallback.close()` 前，调用方须停止并等待该登记的原生调用。两种后端都不搬移对象。
- 普通 C `malloc` 区域不是 GC 根。要在原生容器内长期持有对象，用 `lyraGcRootCreate(value)` 创建被扫描的强根；`lyraGcRootGet(root)` 取回对象，`lyraGcRootDrop(root)` 解除保活。丢弃根不表示立即回收，更不负责关闭外部资源。
- 原生模块通过 `lyraGcKeepAlive` 保活借用期的所有者，通过 `lyraGcFinalizeUnordered` 登记无序终结器；收集器头文件只在 `managed.cpp` 使用。

设置 `LYRA_GC_STATS=1` 可在进程正常退出时输出累计分配、收集停顿与峰值 RSS，默认关闭。统计字段和可重复的负载见 [GC 基准](../tests/benchmarks/README.md#gc-基准)。

### 精确根探针（仅测试）

`LYRA_TEST_PRECISE_ROOTS=ON` 给生成代码的类、闭包、枚举载荷、装箱值和异步帧附带布局描述，并读取运行时的原生对象布局。引用字段由 Lyra 类型和值来源决定，偏移由目标 `DataLayout` 计算。探针从当前线程显式登记的栈根和单执行器的 Task 图出发，不把登记表或原生栈当作根。同步调用和正在运行的异步 `step` 按活跃性登记槽地址及 SSA 临时值；传入 `ref` 或结果槽时登记实际位置，因此被调用者改写后可以读到新值。

冷任务只扫描已求值的参数；挂起任务按恢复点扫描接下来仍会读到的引用槽，包括重试 `await` 的目标；只剩收尾时，帧只保留 `defer` 链。跨 `await` 的赋值和 `in/ref` 实参保留原求值位置，按帧槽或托管基址及字段偏移重建地址，不重复求值接收者。SDK 内部用 `ManagedHandle` 表示原生实现分配的托管对象，C ABI 仍传指针；真正的 `CPtr` 不参与追踪。探针遇到活跃但不可描述的布局或未登记对象就报错。应用程序仍用 BDWGC 回收；探针不停止其他线程，也不遍历并发运行的原生队列。

在 Linux 使用 `dev`，在 Windows 使用 `windows-dev`，按平常方式设置工具链，但使用独立的构建目录：

```sh
cmake --preset dev -B build/precise-roots -DLYRA_TEST_PRECISE_ROOTS=ON
cmake --build build/precise-roots --target lyra
ctest --test-dir build/precise-roots -R '^precise-roots$' --output-on-failure
```

[探针用例](../tests/precise_roots_cli.py)使用隔离的 `LYRA_CACHE`，分别以 Debug、`--release` 和 `--release --debug-info` 构建 Lyra 程序。用例核对同步调用和异步恢复点的可达对象数、读写槽与地址重建、`defer` 收尾，以及等于真实对象地址的整数不被访问。探针构建不用于发版。

### 非移动精确分代 GC（实验性）

用单独的构建目录启用 `LYRA_PRECISE_GC=ON`，不要同时启用 `LYRA_TEST_PRECISE_ROOTS`。这个构建收集真实对象，不链接或打包 BDWGC，也不扫描 C/C++ 栈。发布构建仍默认使用 BDWGC。

```sh
cmake --preset dev -B build/precise-gc -DLYRA_PRECISE_GC=ON
cmake --build build/precise-gc
ctest --test-dir build/precise-gc --output-on-failure
```

Windows 用 `windows-dev` preset。小对象从线程缓存领取同尺寸空槽，补货时才访问共享堆。存活两次小回收后原地晋升；达到 64 KiB 的对象直接进老代。小回收从显式根和写屏障记录的老对象标记年轻对象，按页位图清扫；`gcCollect()` 扫描整堆。终结器的对象及引用图在任务恢复后仍保活，终结器在停顿外执行，结束后解除保活。

- 编译器只在显式安全点请求回收；原生分配可在短临界区内使用，不会在分配中停车。没有回收时，已登记的线程进入、退出托管代码不用拿堆锁。线程阻塞时可以保留未用的缓存槽；回收开始和线程注销时会退回未使用的槽。原生代码修改托管引用时先用 `gcWrite` 记录目标地址，包括对象内部的字段与写入引用的批量复制。记录在回收前、线程注销或缓冲区满时合并；小回收扫描旧对象时同时判断它是否还指向下一轮的年轻对象。
- 编译器不给已知不会到达安全点、挂起或回调 Lyra 的运行时调用登记临时栈根，分配前的显式安全点和外部 FFI 保留原规则。清空引用不需要写屏障；同一基本块内，新分配的对象要么在年轻代，要么已登记为待扫描的老对象，因此初始化写入可以省略屏障。遇到可能回收的调用或跨基本块时重新保守判断，异步帧切换恢复点的屏障独立保留。
- 年轻代按近期分配速度、停顿和堆内存余量动态调整分配预算。老代单独计算晋升和直接进入老代的容量增长，以整堆回收后的老代存活量更新预算；页和元数据达到堆的软目标时也会触发整堆回收。
- 原生代码跨阻塞调用保活的托管值用 `GcNativeRoots` 登记。`GcBlocking` 只包围不访问托管图的等待或对已保活缓冲区的借用；需要重新访问托管对象的 libuv 或 C 回调用 `GcCallbackScope` 进入。长寿命的原生队列用 `lyraGcRootCreate` 持有托管基址，不能把原生地址或托管对象内部地址登记为根。
- `LYRA_GC_STRESS=1` 将分配触发阈值降到 4 KiB；`LYRA_GC_VERIFY_YOUNG=1` 用整堆可达图交叉检查小回收，漏记老→年轻引用时直接失败。`LYRA_GC_FULL_ONLY=1` 可独立验证整堆回收；开启交叉检查时仍使用两代。
- `LYRA_GC_MARK_THREADS=2` 可试用双线程整堆标记，数字包含触发回收的线程，默认 `1`。辅助线程按需创建，只在托管线程已停下、待扫描对象够多时工作；小回收、清扫和终结器不改为并行。

运行时用顺序一致的 `active` / `requested` 握手：线程先声明自己已进入，再确认没有回收请求；收集器先发布请求，再检查所有线程都已让出。快路径只初始化线程自己领取的槽；回收时等所有线程让出后，再收回空槽、合并写屏障、读取根和清扫。已完成的异步帧切换到清理布局，普通原生任务的载荷不做这个切换。

## M5：生成的状态机怎样挂起和恢复？

| 操作 | ABI 约定 |
|---|---|
| 创建与启动 | `lyraTaskCreate(step, frame)` 只记录入口和已求值的帧，不执行用户代码。首次 `lyraTaskStart(domain, task)` 入队并建强根，至终态才撤销。后来再次启动不重跑、不改域。 |
| 推进域 | `lyraDomainRun(domain)` 在该域的执行器上驱动 libuv，串行调用就绪的 `step(task, frame)`，返回本次执行的步数。没有就绪任务、活动 libuv 工作或来自 Worker 域的待交付结果时返回；手动门闩未放行的任务可以仍挂起。只在回调外泵循环，域中没有存活任务时再 `lyraDomainDestroy`。 |
| 显式换域 | `lyraTaskParallel(parent, target)` 接收当前运行任务和一个冷 Task，在不同执行器上的新域登记并启动子任务；若目标已激活则只返回原句柄。`lyraTaskSpawn` 则仍把冷子任务放进父域。两者都从首次激活处继承 Context，子任务的收尾由登记它的父任务负责。 |
| 局部上下文 | `lyraTaskWithLocal(key, boxed, body)` 创建冷包装任务，首次激活时在继承的 Context 中加入该键和值，再等待 `body`。冷 `body` 获得扩展后的 Context；已激活的 `body` 保留原 Context 和归属。键和值盒都由 GC 保活，包装任务转发结果、异常与取消。 |
| 等待 | 正在运行的 `step` 调用 `lyraTaskAwaitValue(self, target, &error)`。冷目标在等待者域启动；活跃目标保持原域。返回 `LYRA_AWAIT_PENDING` 时保存过恢复点的回调须立即返回；`LYRA_AWAIT_VALUE` 才能读 `lyraTaskOutcome`，`LYRA_AWAIT_EXCEPTION` 从 `error` 取原因。等待者总是入**自身**域的队列。 |
| 手动门闩 | 设置恢复点后调用 `lyraTaskSuspend(self)` 并返回；域线程可用 `lyraTaskWake(task)` 解除本次门闩。真实外部事件应在清理时撤销旧回调，不把上一轮的通知复用到下一次挂起。 |
| 完成 | `lyraTaskComplete(self, value)`、`lyraTaskFail(self, error)` 等已登记子任务完成后，逆序执行剩余清理，再发布终态并唤醒等待者。`Unit` 可用空指针；其他载荷应存在可追踪的受管理存储中，不能传短命的栈地址。句柄存活时，多次等到同一终态；需要按值复制的结果由调用端读取。 |
| 取消 | `lyraTaskRequestCancel(task)` 设置请求，唤醒可取消的挂起点。回调在恢复入口用 `lyraTaskCancelRequested` 检查；`lyraTaskFinishCancelled` 与其余退出路径共用任务清理。取消一个等待者会撤销它自己的订阅，不替它取消别人已启动的任务。 |

### Lyra 源码如何接入

`async fn work(value: Int): Int` 的函数体返回 `Int`，调用表达式 `work(4)` 则返回 `Task<Int>`。调用时求值实参并保存在受 GC 扫描的堆帧中，不运行函数体。`await` 和 `spawn` 只能写在 `async fn` 中；`spawn` 在当前域启动并返回原句柄，`await` 观察此次任务的结果。不写 `await` 的 `spawn` 仍由异步入口的根域等到结束；只创建未启动的 Task 则不运行。

LLVM 后端给每个异步函数生成一个用于创建冷 Task 的普通函数，以及一个根据恢复点分派的 `step` 回调。局部变量、赋值目标、已求值的实参和跨基本块使用的临时值保存在堆帧上。等待就绪时直接读取结果，否则保存恢复点并返回调度循环；恢复后重新观察终态，不需要嵌套执行事件循环。一次完成值装入受管理的结果盒：重复 `await` 得到独立的 Struct 值或同一 Class 引用。

`async fn main(): Unit` 和返回 `Result<Unit,String>` 或 `Result<Unit,Error>` 的异步入口都由 `lyraTaskRunRoot` 建立串行域并启动。首次 `await`/`spawn` 激活的冷任务登记到当前任务；已启动的目标不改归属。父任务在自己的子任务全部收尾后才进入终态。根入口返回 `Ok({})` 时退出码为 0，`Err` 时先等子任务收尾，再向标准错误输出完整 UTF-8 消息（含内嵌 NUL），共同 `Error` 还输出原因和附加失败。业务 `Err` 非零退出，但不是普通异常，也不触发组取消。

[源码用例](../tests/async_cli.py)在 Debug 和 `--release` 下验证冷实参求值、未启动 Task、丢弃句柄后的收尾、跨挂起 GC 与赋值顺序、重复读取结果、5,000 层递归等待及上述两种入口。[泛型 Task 用例](../tests/generics_tasks_cli.py)验证跨模块的 `Task<Task<T>>` 与类型诊断。

### 词法清理与显式取消

`defer expr` 或 `defer { ... }` 在执行到该语句时登记回调，退出词法块时后进先出。回调捕获绑定，`defer print(number)` 打印清理时的 `number`；块的返回值则在执行清理前求值。正常块尾、`return`、`?`、`break` 和 `continue` 均按退出范围清理。`defer` 内不能 `await`、`spawn` 或请求取消；同步的阻塞 Worker 也可以在自己的线程上登记清理。

异步函数退出时尚未运行的清理保存在堆帧。任务通过 `lyraTaskSetCleanupOffset` 记录清理槽相对于帧基址的字节偏移，等本任务所有子任务（含不可中断的 C 工作）安全结束后才找回清理槽并执行，再把终态交给等待者。`task.cancel()` 只能直接写在 `async fn` 中；重复请求不重复清理，不会连带取消兄弟。对冷 Task 请求取消后再启动，不会进入函数体，也就不会运行体内未登记的清理。语言层用[源码用例](../tests/defer_cli.py)验证逆序、绑定更新、跨挂起 GC、工作线程中 SQLite 句柄释放与重复等待。

### 普通异常如何跨过 `await`？

生成的状态机使用 `lyraTaskAwaitValue`：挂起时返回调度循环，成功时读取结果盒，普通异常时从独立的错误槽进入当前 `catch`。被等待者取消时则直接收尾，不经过普通 `catch`。`lyraTaskFail` 接受 `LyraException`，原生错误需显式适配；不把 C 指针当异常，不让 C++ 异常或 `longjmp` 越过 Worker 回调。Worker 通过异常输出参数交回失败，`defer` 回调直接返回异常或空指针。

`lyraTaskAwaitOutcome` 使用相同等待队列和归组规则；目标失败时读目标的终态异常，目标取消且已完成清理时返回 `LYRA_AWAIT_CANCELLED`，不取消等待者。`LYRA_AWAIT_CYCLE` 才写入 `error`，表示本次等待不能登记，与目标终态无关；普通等待直接从其错误槽传播 `TaskCycleError`。等待者自身收到取消时仍从状态机取消入口收尾。

每次调用清理前先弹栈。正常退出时第一个清理失败成为主异常；已有异常或取消时保留原主因，后续清理仍运行，所有附加原因按实际执行顺序保留。任务缓存不可变的失败记录，附带抛出及创建位置；每个等待者只给自己的异常视图附加 `await` 位置。未处理的普通异常到达根时打印原因链并非零退出。[源码用例](../tests/exceptions_cli.py)覆盖跨挂起重抛、Worker、`?` 和取消收尾。

[多域原生测试](../tests/runtime_task_errors.cpp)用明确放行的失败任务区分三种情况：直接等待冷任务、在失败发布前等待自己 `spawn` 的孩子、从另一组或发布后才观察它。只有前两种可在本地捕获后让所属组正常结束。单独取消孩子不会取消兄弟；因无人观察的异常而取消的兄弟，其清理失败附在组的原失败之后。

### 在 Worker 执行同步代码

`blocking { ... }` 创建冷 `Task<T>`，本身不阻塞，`await` 或 `spawn` 首次启动后将块提交给 libuv 阻塞池。闭包捕获绑定而非当前值：同一个外层 `var` 经同步函数返回、GC 和挂起仍可读写，循环中的新绑定则每轮独立。同步块有自己的返回目标，`return` 和 `?` 均只退出块；没有上下文可推断 `?` 的目标时可给绑定写 `Task<T?>` 或 `Task<Result<T,E>>` 注解。块内不可直接 `await`/`spawn`。对于跨 Worker 共享的捕获与对象字段，编译器对一次读或一次写同步复制；`number += 1` 的读、改、写仍不是一个原子操作。

```text
import std.sqlite.{DbError}
import std.sqlite.{open}
fn readAnswer(): Result<Int?, DbError> {
    val db = open(":memory:")?
    defer db.close()
    val query = db.prepare("SELECT 42")?
    defer query.close()
    if query.next()? == false { return Ok(None) }
    query.readInt(0)
}
async fn main(): Result<Unit, String> {
    val answer = await blocking { readAnswer() }
    match answer {
        Ok(Some(number)) => { print(number); Ok({}) },
        Ok(None) => Err("no answer"),
        Err(error) => Err(error.message()),
    }
}
```

源码验收确认域在 Worker 阻塞读标准输入时仍能推进：测试进程收到同域任务的通知后才写入管道。在 `UV_THREADPOOL_SIZE=1` 时也能推进；另从真实 SQLite 查询读取文本，确定性关闭后触发 GC，最后在原域读取结果。

### 原生阻塞工作

`lyraTaskBlock(self, work, nativeData)` 将同步 C 回调交给 libuv 进程级有界线程池，当前任务挂起，同域仍能执行其他步骤。工作载荷须用带布局的托管分配；运行时在操作期间保活载荷并注册 Worker，允许原生封装分配对象、复制结果（如 [SQLite 文本](sqlite.md)）。普通 `malloc` 载荷内部不扫描。工作线程不调用 Task API；不要同时无同步地修改同一个 C/C++ 字段。被接纳的工作运行中收到取消时，仍等 C 返回才在所属域恢复清理；提交前已经取消则不发起工作。可以用 `UV_THREADPOOL_SIZE=1` 重跑测试，验证不需要额外 Worker 解围。

### 事件驱动的原生工作

SDK 内部的 [`native_async.h`](native_async.h) 为外部事件源创建冷 Task。首次执行时，在提交回调前登记挂起状态、活跃 root 与执行器 lease。提交及撤销回调只投递命令，不同步回调调度器。外部事件在操作释放资源后确认完成；结果按 Lyra 的 ABI 装箱，`Task<Unit>` 的成功值也是一个可读的字节盒。Reactor 只登记完成，Task 在自己的域恢复，不在外部事件线程执行清理或用户代码。

`lyraNativeTryComplete` 在调度锁内与取消竞争；成功交接的原生资源可以同时在拥有者中登记一个原生清理 Task。清理在子任务结束后启动，不继承取消或截止时间，运行结束才发布拥有者终态。它只供 SDK 资源作用域使用，不改变 Lyra `defer` 的规则。HTTP 的断线通知由自己的 Reactor 实现；不在普通 Task 上额外监听 socket。[原生交接用例](../tests/runtime_native_async.cpp)覆盖取消前后的保活与清理顺序。

**任务上下文：**[std.task](../std/task/README.md) 用普通泛型函数提供隐式 trace 和 deadline。冷 Task 创建时没有快照，首次启动时从所有者继承；重复等待不重设。阻塞请求在提交时保留不可变快照，Worker 仅在调用期间可读，不能登记超时或 socket watch。每个更严格的作用域在所属事件循环安装单调时钟定时器；继承同一期限的子任务由上层传播取消，无需另建定时器。只有已经激活的所有者承担收尾责任。[源码用例](../tests/context_cli.py)用单 Worker 和受测试进程控制的标准输入固定等待顺序；[原生用例](../tests/runtime_context.cpp)验证任务局部的 GC 保活、提前结束时撤掉定时器及已挂起任务到期后被唤醒。

### 显式 CPU 并行

原生 `lyraTaskParallel` 懒建一个与 libuv 阻塞池分开的有界池。默认启动两个 Worker，可用 `LYRA_PARALLEL_WORKERS` 配置 1–64 个；每个 Worker 驱动自己的 libuv 循环，复用给多个逻辑域。挂起的域不独占 Worker，因此嵌套启动和等待不需要再创建线程。分配时避开调用者所在的执行器。就绪且没有活动 libuv 句柄的域进入可迁移队列，Worker 空闲时从其他 Worker 窃取最旧的可迁移域；运行中或仍持有定时器、断连监听、阻塞池工作等 loop 资源的域不会被并发迁移。任务域串行性不变：只有显式换域会带来同时执行的用户代码，同域的 `spawn` 仍串行。

跨线程发布只同步任务状态、父子关系和就绪队列，再通过 `uv_async_send` 唤醒目标执行器。运行用户步骤和执行 `defer` 时不持调度锁；父任务清理由它自己的执行器执行。loop 句柄的 pin 覆盖到 libuv 关闭回调完成，避免句柄关闭期间逻辑域提前迁移。根执行器等待已启动的 Worker 子任务及其句柄收尾后再销毁，Worker 退出前清完 libuv 句柄并注销 GC 栈。

[原生门闩用例](../tests/runtime_tasks.cpp)让两个 Worker 和调用者在不同 OS 线程到达同一个门闩，随后跨域 `await` 回到调用者，保留各自的 Context 和只由挂起线程栈持有的对象。用例也覆盖超过池大小的嵌套等待、取消后等不透明 C 调用返回、父域清理和跨域失败排序。`taskGroup` 和 `parallel` 通过[异步源码用例](../tests/async_cli.py)验证块尾值和组收尾、锁的异常安全及跨域上下文。

[原生同步 ABI](sync.md)提供可重入互斥锁与顺序一致的原子整数，用于跨域复合更新。

## 独立验证（Linux）

以下原生测试需要 Ubuntu `libgc-dev`、`libuv1-dev`、Clang 18。它们使用系统提供的 GC/libuv；发布程序则由编译驱动静态打入所需的运行时归档，可用 `readelf -d` 检查目标产物的 `DT_NEEDED`。

```sh
out=$(mktemp -d)
clang++-18 -std=c++23 -O2 -I runtime -I include runtime/managed.cpp runtime/exceptions.cpp runtime/backtrace.cpp runtime/strings.cpp tests/runtime_managed.cpp $(pkg-config --cflags --libs bdw-gc) -ldl -o "$out/managed"
clang++-18 -std=c++23 -O2 -I runtime -I include runtime/managed.cpp runtime/tasks.cpp runtime/strings.cpp runtime/context.cpp runtime/exceptions.cpp runtime/backtrace.cpp tests/runtime_tasks.cpp $(pkg-config --cflags --libs bdw-gc libuv) -ldl -o "$out/tasks"
"$out/managed" && "$out/tasks" && UV_THREADPOOL_SIZE=1 "$out/tasks"
readelf -d "$out/tasks" | grep NEEDED
```

[GC 用例](../tests/runtime_managed.cpp)覆盖优化后的局部、闭包捕获、集合中的引用及身份。[Task 用例](../tests/runtime_tasks.cpp)包含只由挂起帧保活的对象、冷启动、多个/晚到的等待者、跨域恢复、异常载荷、取消，以及用条件变量停在 C 调用中的资源；成功路径不靠睡眠猜调度顺序。
