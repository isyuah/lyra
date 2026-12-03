# std.os：程序参数与环境

- `args(): Result<List<String>, IoError>` 返回独立的参数列表，不含程序名。空参数和参数边界原样保留；不能解码的参数返回 `InvalidUtf8`。
- `env(name): Result<String?, IoError>` 区分未设置 `Ok(None)`、已设置为空 `Ok(Some(""))` 和读取失败。名称不能是空字符串或含 `=`／NUL。错误不包含环境变量的值。
- 使用 `fn main(): Int` 或 `async fn main(): Int` 返回 `0..255`。先执行 `defer`，异步入口还会等待结构化子任务收尾；范围外的结果打印诊断并退出 `1`。
- `platform()` 和编译期常量 `architecture` 由编译目标决定。平台为 `Platform.Windows` 或 `Platform.Linux`，架构为 `"x86_64"` 或 `"aarch64"`。
- `executablePath()`、`homeDir()` 和 `tempDir()` 查询宿主路径，并提供对应的 `Bytes` 入口以保留 Linux 非 UTF-8 路径。`hostname()`、`processId()` 和 `parentProcessId()` 查询宿主及进程信息。
- `cpuCount()` 返回宿主在线逻辑 CPU 数。`memoryInfo()` 返回物理内存总量与宿主估算的可用量，单位为字节。`uptime()` 返回自开机以来的 `Duration`，包含挂起时间。指定路径的磁盘容量由 `std.fs.diskSpace(path)` 查询。
- `waitSignal(signal)` 是一次性冷 Task。Linux 支持 `Interrupt`（SIGINT）、`Terminate`（SIGTERM）；Windows 控制台支持 `Interrupt`（Ctrl+C）、`Break`（Ctrl+Break）。其他组合返回 `Err(Unsupported)`。任务激活后才订阅；收到信号或取消时先移除监听再完成任务。Windows 强制结束进程不会发送可捕获的信号。

`await runProcess(["git", "status"], ProcessOptions(timeoutMs: 5000))` 把程序和参数分别交给 libuv，不把参数拼成 shell 命令；程序查找和可执行文件格式遵循宿主规则。子进程继承环境，默认 stdin 关闭。指定 `ProcessOptions(stdin: bytes)` 后，输入与 stdout / stderr 同时传输，写完自动发送 EOF；子进程提前关闭 stdin 不会替代它本身的退出状态。stdout 和 stderr 分别以 `Bytes` 返回，合计最多 `maxOutputBytes`。非零退出码和信号属于 `Ok(ProcessResult)`，启动、管道、超时和超限属于 `Err(ProcessError)`。

`runProcess` 返回冷任务，激活时获取参数快照。默认超时 30 秒、输出预算 1 MiB；允许 1 毫秒至 7 天和 1 字节至 64 MiB，可设置 `cwd`。超时包含等待阻塞池的时间；超时、取消和超限会关闭捕获管道，终止并回收已经启动的直接子进程。不管理子进程自己创建的后代。主动取消使用 Task 的取消终态，由 `awaitOutcome` 观察。

`environment()` 返回当前环境的快照。`ProcessOptions.environment` 和 `ChildOptions.environment` 可使用 `Inherit`、`Replace(entries)` 或 `Overlay(changes)`。`Overlay` 的 `None` 删除该变量，多次变更以最后一次为准。Windows 可能从父进程补入 libuv 所需的系统变量，例如 `SystemRoot` 和 `PATH`。启动子进程不会修改父进程的环境。

`withProcess(argv, body, options)` 传递带有 `stdin`、`stdout` 和 `stderr` 的子进程句柄。可用 `writeAllAsync` 向 stdin 传输，写完调用 `stdin.close()` 发送 EOF。两个输出接口都可用于 `copyAsync` 和 `readExactAsync`。每条管道允许一个在途传输。构建双向管道程序时可以同时驱动三个方向，避免一端填满缓冲后互相等待。

`wait()` 只等待进程退出，输出管道仍可读到 EOF。作用域结束后关闭管道，终止仍运行的子进程并等待系统回收。手动管理共享作用域时可调用 `startProcess(scope, argv, options)`。启动、等待和管道操作均可取消。读到数据但尚未交付的读操作可由下次读取取回，未知进度的写操作则关闭 stdin。

`ChildOptions(isolated: true)` 让作用域管理 Linux 进程组或 Windows Job Object。作用域退出时，即使首个进程已退出，仍会终止组内的进程。Linux 上主动迁出进程组的进程拥有自己的生命周期。Windows 在子进程开始运行前把它绑定到 Job。

`ChildProcess.pid` 提供启动时分配的 PID。`processPriority()` 和 `setProcessPriority()` 使用 `-20..19` 的优先级范围，数值越小优先级越高。`processAffinity()` 和 `setProcessAffinity()` 读写逻辑 CPU 列表。这些函数默认使用当前进程 ID，也可显式指定仍在运行的目标。Linux 的内核接口按线程生效，进程 ID 指向主线程，CPU 集还受系统及 cgroup 约束。Windows 把优先级映射到系统优先级类，亲和性支持单个处理器组，CPU ID 为 `group * 64 + index`。跨多个处理器组的进程返回 `Unsupported`。

`withPipeline(commands, body)` 把相邻命令的输出与输入连接起来。回调可使用首个命令的 `stdin`、最后一个命令的 `stdout` 和各个命令的 `stderr`。`wait()` 按命令顺序返回退出状态，并报告转发失败。按需并行消费输出。一条命令启动失败或回调被取消时，作用域回收已启动的各段。`ProcessCommand` 默认启用隔离进程组。

## 终端

`terminalSize(stream)` 查询标准终端窗口的行列数。`withTerminalMode(stream, mode, body)` 为回调及其子任务临时修改终端状态，并在正常返回、异常或取消后恢复原始模式。输入可使用 `Raw` 或 `Cbreak`，后者保留终端的控制信号设置。输出和错误流可使用 `VirtualTerminal`，在 Windows 控制台启用 VT 处理。Linux 终端直接接收 VT 序列。标准流被重定向时返回 `NotTerminal`。同时修改同类端点会得到 `Busy`。

`withPseudoTerminal(argv, body, options)` 在 Linux PTY 或 Windows ConPTY 中启动子进程。回调可并行调用 `readInto` 和 `writeSome`，通过 `resize` 更新行列数，通过 `wait` 等待直接子进程退出。stdout 与 stderr 合并为原始终端字节流，其中可能有终端控制序列。`startPseudoTerminal(scope, argv, options)` 可登记到已有资源作用域。作用域结束时关闭终端、终止所属进程组或 Job Object，并回收直接子进程。使用 Linux 作业控制时，进程可建立独立的进程组。Windows 系统未提供 ConPTY 时返回 `Unsupported`。

## 用户、组和 Windows 文件权限

`currentUserId()` 和 `currentGroupId()` 返回 Linux 有效 UID、GID 或 Windows 进程访问令牌中的用户与主组 SID。`findUserByName`、`findUserById`、`findGroupByName`、`findGroupById` 查询宿主账户服务，查无对应记录时返回 `Ok(None)`。返回的 Windows SID 使用规范化文本，账户名称携带宿主提供的域名。

Windows 目标提供 DACL API。跨平台包可用 `[cfg(windows)]` 限定导入，再用 `#if(windows)` 选择调用。`readWindowsDacl(path)` 读取文件或目录的自主访问控制列表及继承保护位。结果区分省略 DACL、允许全部自主访问的空指针 DACL，以及按原生顺序排列的 ACE 列表。`WindowsAce.allow` 和 `WindowsAce.deny` 接受 SID、Win32 访问掩码和 ACE 标志，查询结果也可通过 `nativeBytes` 保留对象、回调等 ACE 的原始数据。`applyWindowsDacl` 写入列表或空指针 DACL，可保留、阻止或启用从父目录继承。文件系统缺少 DACL 支持时返回 `Unsupported`。
