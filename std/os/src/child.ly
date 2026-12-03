import std.io.{ByteView, IoError, IoErrorKind, MutableByteView, ReadResult, TransferFailure}
import std.task.{ResourceScope, withResources}

extern fn lyraChildStart(args: ManagedHandle, count: Int, cwd: String, environment: ManagedHandle,
    environmentCount: Int, environmentMode: Int, scope: ManagedHandle, isolated: Bool): Task<ManagedHandle>;
extern fn lyraChildTransfer(child: ManagedHandle, bytes: ManagedHandle, pipe: Int): Task<ManagedHandle>;
extern fn lyraChildControl(child: ManagedHandle, action: Int, pipe: Int, force: Bool): Task<ManagedHandle>;
extern fn lyraChildHandle(result: ManagedHandle): ManagedHandle;
extern fn lyraChildPid(result: ManagedHandle): Int;
extern fn lyraChildStatus(result: ManagedHandle): Int;
extern fn lyraChildIoStatus(result: ManagedHandle): Int;
extern fn lyraChildCount(result: ManagedHandle): Int;
extern fn lyraChildExitCode(result: ManagedHandle): Int;
extern fn lyraChildExitSignal(result: ManagedHandle): Int;
extern fn lyraChildUncertain(result: ManagedHandle): Bool;

/// Launch configuration for a process with streamed pipes.
pub struct ChildOptions(
    /// Omit to use the parent's working directory.
    pub val cwd: String? = None,
    /// Choose the child's environment without modifying the parent.
    pub val environment: ProcessEnvironment = ProcessEnvironment.Inherit,
    /// Give the child a dedicated Linux process group or Windows Job Object that the scope owns.
    pub val isolated: Bool = false,
) {}

/// Exit status of the direct child. A nonzero code is a normal exit result.
pub struct ProcessExit(
    /// Exit code reported for normal termination.
    pub val exitCode: Int,
    /// Native signal number when the child was terminated by a signal.
    pub val signal: Int?,
) {}

fn pipeError(result: ManagedHandle, operation: String): IoError {
    val kind = match lyraChildIoStatus(result) {
        2 => IoErrorKind.Closed,
        3 => IoErrorKind.Busy,
        _ => IoErrorKind.System(lyraChildStatus(result)),
    }
    IoError(kind, operation)
}

fn pipeClosed(result: ManagedHandle, operation: String): Result<Unit, IoError> {
    if lyraChildStatus(result) == 0 { Ok({}) } else { Err(pipeError(result, operation)) }
}

async fn writeChildInput(child: ManagedHandle, source: ByteView, operation: String): Result<Int, TransferFailure> {
    val result = await lyraChildTransfer(child, source.nativeHandle(), 0)
    val count = lyraChildCount(result)
    if lyraChildStatus(result) == 0 { Ok(count) }
    else { Err(TransferFailure(count, Error(pipeError(result, operation)), lyraChildUncertain(result))) }
}

async fn readChildOutput(child: ManagedHandle, pipe: Int, destination: MutableByteView, operation: String): ReadResult {
    val result = await lyraChildTransfer(child, destination.nativeHandle(), pipe)
    val count = lyraChildCount(result)
    match lyraChildIoStatus(result) {
        0 => ReadResult.Data(count),
        1 => ReadResult.End(count),
        _ => ReadResult.Failed(count, Error(pipeError(result, operation))),
    }
}

async fn waitChildExit(child: ManagedHandle): ProcessExit {
    val result = await lyraChildControl(child, 0, 0, false)
    val signal = lyraChildExitSignal(result)
    ProcessExit(lyraChildExitCode(result), if signal == 0 { None } else { Some(signal) })
}

/// The child's stdin. One write can be active at a time.
pub class ChildInput {
    val child: ManagedHandle

    init(child: ManagedHandle) { this.child = child }

    /// Write a prefix of the caller's bytes and preserve any known progress on failure.
    pub async fn writeSome(source: ByteView): Result<Int, TransferFailure> {
        await writeChildInput(child, source, "child stdin")
    }

    /// Wait for a pending write to finish, then send EOF. Closing is idempotent.
    pub async fn close(): Result<Unit, IoError> {
        pipeClosed(await lyraChildControl(child, 1, 0, false), "close child stdin")
    }
}

/// One output pipe. Reading respects backpressure and one read can be active at a time.
pub class ChildOutput {
    val child: ManagedHandle
    val pipe: Int

    init(child: ManagedHandle, pipe: Int) { this.child = child; this.pipe = pipe }

    /// Read bytes into the caller's buffer. A cancelled read leaves undelivered bytes available.
    pub async fn readInto(destination: MutableByteView): ReadResult {
        await readChildOutput(child, pipe, destination, "child output")
    }

    /// Close this reader and discard any buffered bytes.
    pub async fn close(): Result<Unit, IoError> {
        pipeClosed(await lyraChildControl(child, 1, pipe, false), "close child output")
    }
}

/// The direct child process and its three pipes within a resource scope.
pub class ChildProcess {
    val handle: ManagedHandle
    /// The host PID assigned at launch. The OS may reuse it after exit.
    pub val pid: Int
    /// Write to the child's standard input and close it to signal EOF.
    pub val stdin: ChildInput
    /// Read the child's standard output as raw bytes.
    pub val stdout: ChildOutput
    /// Read the child's standard error as raw bytes.
    pub val stderr: ChildOutput

    init(handle: ManagedHandle, pid: Int) {
        this.handle = handle
        this.pid = pid
        stdin = ChildInput(handle)
        stdout = ChildOutput(handle, 1)
        stderr = ChildOutput(handle, 2)
    }

    /// Wait for process exit. Consume output pipes concurrently if the child may fill them.
    pub async fn wait(): ProcessExit {
        await waitChildExit(handle)
    }

    /// Request termination of the child, or of the entire isolated process group.
    /// `force` selects SIGKILL on Linux. Windows terminates an isolated Job Object directly.
    pub async fn terminate(force: Bool = false): Result<Unit, ProcessError> {
        val status = lyraChildStatus(await lyraChildControl(handle, 2, 0, force))
        if status == 0 { Ok({}) } else { Err(ProcessError.System(-status)) }
    }

    /// Wait for native cleanup after closing the pipes and terminating the child or its isolated group.
    pub async fn close(): Result<Unit, ProcessError> {
        val status = lyraChildStatus(await lyraChildControl(handle, 3, 0, true))
        if status == 0 { Ok({}) } else { Err(ProcessError.System(-status)) }
    }
}

/// Launch a direct child with a cleanup registered in `scope` at the point of delivery.
pub async fn startProcess(scope: ResourceScope, argv: List<String>, options: ChildOptions = ChildOptions()): Result<ChildProcess, ProcessError> {
    await startChild(scope, FrozenList(argv), options)
}

async fn startChild(scope: ResourceScope, argv: FrozenList<String>, options: ChildOptions): Result<ChildProcess, ProcessError> {
    val environment = nativeEnvironment(options.environment)
    val result = await lyraChildStart(nativeArguments(argv), argv.size, options.cwd ?? "", environment.values,
        environment.count, environment.mode, scope.nativeHandle(), options.isolated)
    val status = lyraChildStatus(result)
    if status == -1 { Err(ProcessError.Invalid) }
    else if status != 0 { Err(ProcessError.System(status)) }
    else { Ok(ChildProcess(lyraChildHandle(result), lyraChildPid(result))) }
}

/// Launch a child for a callback and its structured children. Cleanup runs on every exit path.
pub async fn withProcess<T>(argv: List<String>, body: (ChildProcess) -> Task<Result<T, ProcessError>>,
    options: ChildOptions = ChildOptions()): Result<T, ProcessError> {
    await withResources<Result<T, ProcessError>>(async (scope: ResourceScope): Result<T, ProcessError> => {
        val child = (await startProcess(scope, argv, options))?
        await body(child)
    })
}
