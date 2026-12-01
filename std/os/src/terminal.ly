import std.task.{ResourceScope, withResources}

extern fn lyraTerminalModeEnter(stream: Int, mode: Int, owner: ManagedHandle): Int;
extern fn lyraTerminalSize(stream: Int): ManagedHandle;
extern fn lyraTerminalSizeStatus(result: ManagedHandle): Int;
extern fn lyraTerminalSizeColumns(result: ManagedHandle): Int;
extern fn lyraTerminalSizeRows(result: ManagedHandle): Int;

/// 当前进程的标准终端端点。
pub enum TerminalStream {
    /// 标准输入。
    Input,
    /// 标准输出。
    Output,
    /// 标准错误。
    Error,
}

/// 可在回调期间切换的终端模式。
pub enum TerminalMode {
    /// 输入端逐字节读取，关闭回显、行缓冲和终端控制信号处理。
    Raw,
    /// 输入端逐字节读取，关闭回显和行缓冲，保留已有的信号处理设置。
    Cbreak,
    /// 输出端处理虚拟终端序列。Linux 终端可直接接收这些序列。
    VirtualTerminal,
}

/// 终端窗口以字符单元表示的尺寸。
pub struct TerminalSize(
    /// 字符列数。
    pub val columns: Int,
    /// 字符行数。
    pub val rows: Int,
) {}

/// 终端操作失败的原因。
pub enum TerminalError {
    /// 所选标准流当前未连接到终端。
    NotTerminal,
    /// 同类终端端点已有一个活动的模式作用域。
    Busy,
    /// 模式与端点不匹配，或伪终端的启动参数、尺寸无效。
    Invalid,
    /// 当前系统版本不提供伪终端。
    Unsupported,
    /// 伪终端已关闭。
    Closed,
    /// 宿主终端或伪终端操作失败，载荷为系统或 libuv 错误码。
    System(Int),
}

fn terminalStream(stream: TerminalStream): Int { match stream { Input => 0, Output => 1, TerminalStream.Error => 2 } }

fn terminalStatus(status: Int): Result<Unit, TerminalError> {
    match status {
        0 => Ok({}),
        -1 => Err(TerminalError.NotTerminal),
        -2 => Err(TerminalError.Busy),
        -3 => Err(TerminalError.Invalid),
        -4 => Err(TerminalError.Unsupported),
        -5 => Err(TerminalError.Closed),
        _ => Err(TerminalError.System(status)),
    }
}

/// 读取标准流连接的终端窗口尺寸。Linux 允许终端报告尚未设置的零行或零列。
pub fn terminalSize(stream: TerminalStream = TerminalStream.Output): Result<TerminalSize, TerminalError> {
    val result = lyraTerminalSize(terminalStream(stream))
    terminalStatus(lyraTerminalSizeStatus(result))?
    Ok(TerminalSize(lyraTerminalSizeColumns(result), lyraTerminalSizeRows(result)))
}

/// 切换所选终端模式，回调及其结构化子任务结束后恢复。正常返回、异常和取消均等待恢复。
/// `Raw` 和 `Cbreak` 用于输入，`VirtualTerminal` 用于输出或错误流。
/// 输入为一组，Windows 输出和错误流为另一组。组内同时请求改动会得到 `Busy`。
pub async fn withTerminalMode<T>(stream: TerminalStream, mode: TerminalMode, body: () -> Task<T>): Result<T, TerminalError> {
    val setting = match mode { Raw => 0, Cbreak => 1, VirtualTerminal => 2 }
    await withResources<Result<T, TerminalError>>(async (scope: ResourceScope): Result<T, TerminalError> => {
        val status = await blocking { lyraTerminalModeEnter(terminalStream(stream), setting, scope.nativeHandle()) }
        terminalStatus(status)?
        Ok(await body())
    })
}
