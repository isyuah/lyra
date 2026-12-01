import std.io.{ByteView, MutableByteView, ReadResult, TransferFailure}
import std.task.{ResourceScope, withResources}

extern fn lyraPtyStart(args: ManagedHandle, count: Int, cwd: String, environment: ManagedHandle, environmentCount: Int,
    environmentMode: Int, columns: Int, rows: Int, scope: ManagedHandle): Task<ManagedHandle>;
extern fn lyraPtyResize(handle: ManagedHandle, columns: Int, rows: Int): Task<ManagedHandle>;

/// 启动伪终端子进程的配置。
pub struct PtyOptions(
    /// 初始窗口尺寸。行列各允许 `1..32767`。
    pub val size: TerminalSize = TerminalSize(80, 24),
    /// 子进程的工作目录，缺省继承父进程。
    pub val cwd: String? = None,
    /// 子进程的环境，缺省继承父进程。
    pub val environment: ProcessEnvironment = ProcessEnvironment.Inherit,
) {}

/// 连接子进程的 Linux PTY 或 Windows ConPTY。stdout 和 stderr 都通过终端输出。
pub class PseudoTerminal {
    val handle: ManagedHandle

    init(handle: ManagedHandle) { this.handle = handle }

    /// 读取终端输出原始字节，包括宿主发出的控制序列。同一时间允许一个读取。
    pub async fn readInto(destination: MutableByteView): ReadResult {
        await readChildOutput(handle, 1, destination, "pseudo-terminal output")
    }

    /// 写入终端输入，返回已接受的字节前缀。同一时间允许一个写入。
    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        await writeChildInput(handle, source, "pseudo-terminal input")
    }

    /// 更新字符行列数，由宿主向终端程序通知尺寸变化。
    pub async fn resize(size: TerminalSize): Result<Unit, TerminalError> {
        terminalStatus(lyraChildStatus(await lyraPtyResize(handle, size.columns, size.rows)))
    }

    /// 等待直接子进程终止。子进程可能在输出消费之前阻塞，应并行读取输出。
    pub async fn wait(): ProcessExit { await waitChildExit(handle) }

    /// 关闭终端并终止所属进程组，等待系统回收直接子进程。可以重复调用。
    pub async fn close(): Result<Unit, TerminalError> {
        val status = lyraChildStatus(await lyraChildControl(handle, 3, 0, true))
        if status == 0 { Ok({}) } else { Err(TerminalError.System(-status)) }
    }
}

/// 在宿主伪终端中启动程序，按独立参数处理 `argv`，并将终端和子进程登记到 `scope`。
/// Linux 为子进程创建会话和控制终端。Windows 在独立的 Job Object 中启动子进程。
pub async fn startPseudoTerminal(scope: ResourceScope, argv: List<String>, options: PtyOptions = PtyOptions()): Result<PseudoTerminal, TerminalError> {
    val values = FrozenList(argv)
    val environment = nativeEnvironment(options.environment)
    val result = await lyraPtyStart(nativeArguments(values), values.size, options.cwd ?? "", environment.values,
        environment.count, environment.mode, options.size.columns, options.size.rows, scope.nativeHandle())
    terminalStatus(lyraChildStatus(result))?
    Ok(PseudoTerminal(lyraChildHandle(result)))
}

/// 在回调及其结构化子任务完成后关闭终端、终止所属进程组并回收直接子进程。
pub async fn withPseudoTerminal<T>(argv: List<String>, body: (PseudoTerminal) -> Task<Result<T, TerminalError>>,
    options: PtyOptions = PtyOptions()): Result<T, TerminalError> {
    await withResources<Result<T, TerminalError>>(async (scope: ResourceScope): Result<T, TerminalError> => {
        val terminal = (await startPseudoTerminal(scope, argv, options))?
        await body(terminal)
    })
}
