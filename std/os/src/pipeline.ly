import std.io.{TransferFailure, copyAsync}
import std.task.{ResourceScope, withResources}

/// One pipeline command, with an isolated process group by default.
pub class ProcessCommand {
    /// Argument snapshot. The first item is the program, followed by its arguments.
    pub val arguments: FrozenList<String>
    /// Working directory, environment and process isolation for this command.
    pub val options: ChildOptions

    /// Snapshot the command line for a pipeline stage. Launch validates the arguments.
    pub init(argv: List<String>, options: ChildOptions = ChildOptions(isolated: true)) {
        arguments = FrozenList(argv)
        this.options = options
    }
}

/// A failure setting up a pipeline or relaying bytes between adjacent stages.
pub enum PipelineError {
    /// The pipeline has no commands to start.
    Empty,
    /// Zero-based index of the command that could not start.
    Start(Int, ProcessError),
    /// Zero-based index of the upstream command and the transfer failure.
    Forward(Int, TransferFailure),
}

/// A chain of child processes. Its pipes and child processes belong to the callback scope.
pub class ProcessPipeline {
    val stages: FrozenList<ChildProcess>
    val connections: FrozenList<Task<Result<Unit, TransferFailure>>>
    /// Write to the first command.
    pub val stdin: ChildInput
    /// Read the last command's output.
    pub val stdout: ChildOutput
    /// Each command's stderr, in pipeline order. Drain outputs that may fill their pipes.
    pub val stderr: FrozenList<ChildOutput>

    init(stages: FrozenList<ChildProcess>, connections: FrozenList<Task<Result<Unit, TransferFailure>>>) {
        this.stages = stages
        this.connections = connections
        stdin = stages[0].stdin
        stdout = stages[stages.size - 1].stdout
        val errors: List<ChildOutput> = []
        for stage in stages { errors.add(stage.stderr) }
        stderr = FrozenList(errors)
    }

    /// Wait for forwarding and all exit statuses. During this wait, drain visible outputs as needed.
    pub async fn wait(): Result<FrozenList<ProcessExit>, PipelineError> {
        for index in 0..<connections.size {
            if let Err(failure) = await connections[index] { return Err(PipelineError.Forward(index, failure)) }
        }
        val statuses: List<ProcessExit> = []
        for stage in stages { statuses.add(await stage.wait()) }
        Ok(FrozenList(statuses))
    }
}

async fn forward(source: ChildOutput, destination: ChildInput): Result<Unit, TransferFailure> {
    val copied = await copyAsync(source, destination)
    val written = await destination.close()
    val closed = await source.close()
    val count = copied?
    if let Err(error) = written { return Err(TransferFailure(count, Error(error))) }
    if let Err(error) = closed { return Err(TransferFailure(count, Error(error))) }
    Ok({})
}

/// Connect each command's stdout to the next command's stdin using bounded, cancellable transfers.
/// Exiting the callback releases all started commands. A launch error also releases earlier stages.
pub async fn withPipeline<T>(commands: List<ProcessCommand>, body: (ProcessPipeline) -> Task<Result<T, PipelineError>>): Result<T, PipelineError> {
    val requested = FrozenList(commands)
    if requested.size == 0 { return Err(PipelineError.Empty) }
    await withResources<Result<T, PipelineError>>(async (scope: ResourceScope): Result<T, PipelineError> => {
        val stages: List<ChildProcess> = []
        for index in 0..<requested.size {
            val command = requested[index]
            match await startChild(scope, command.arguments, command.options) {
                Ok(child) => { stages.add(child) },
                Err(error) => { return Err(PipelineError.Start(index, error)) },
            }
        }
        val connections: List<Task<Result<Unit, TransferFailure>>> = []
        for index in 0..<(stages.size - 1) {
            connections.add(spawn forward(stages[index].stdout, stages[index + 1].stdin))
        }
        val result = await body(ProcessPipeline(FrozenList(stages), FrozenList(connections)))
        for connection in connections { connection.cancel() }
        for index in 0..<connections.size {
            if let Completed(Err(failure)) = awaitOutcome(connections[index]) {
                if result.isOk() { return Err(PipelineError.Forward(index, failure)) }
            }
        }
        result
    })
}
