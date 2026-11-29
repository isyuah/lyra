import std.os.{args}
import std.text.{StringOps}

fn sumList(start: Int, count: Int): Int {
    val values: List<Int> = []
    for offset in 0..<count { values.add(start + offset) }
    var total = 0
    for item in values { total += item }
    total
}

class RetainedValue(val number: Int)

async fn waitForRelease(number: Int, ready: Channel<Int>, gate: Channel<Int>): Int {
    val value = RetainedValue(number)
    if ready.trySend(number) != ChannelSendResult.Sent { throw Exception("could not signal readiness") }
    val _ = await gate.receive()
    value.number
}

async fn sumTasks(start: Int, count: Int): Int {
    val ready = Channel<Int>(count)
    val gate = Channel<Int>(0)
    val tasks: List<Task<Int>> = []
    for offset in 0..<count { tasks.add(spawn waitForRelease(start + offset, ready, gate)) }
    for _ in 0..<count { val _ = await ready.receive() }
    gate.close()
    var total = 0
    for task in tasks { total += await task }
    total
}

async fn main(): Unit {
    val parameters = args().expect("could not read benchmark arguments")
    if parameters.size != 3 { throw Exception("expected <lists|tasks> <batches> <size>") }
    val lists = match parameters[0] {
        "lists" => true,
        "tasks" => false,
        _ => throw Exception("expected lists or tasks"),
    }
    val batches = parameters[1].parseInt().expect("invalid batch count")
    val size = parameters[2].parseInt().expect("invalid batch size")
    if batches < 1 || size < 1 { throw Exception("batch dimensions must be positive") }
    var total = 0
    for batch in 0..<batches {
        val start = batch * size
        total += if lists { sumList(start, size) } else { await sumTasks(start, size) }
    }
    print(total)
}
