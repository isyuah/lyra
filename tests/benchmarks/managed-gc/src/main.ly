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
class CacheSlot(var value: RetainedValue?)

fn makeCache(size: Int): List<CacheSlot> {
    val cache: List<CacheSlot> = []
    for _ in 0..<size { cache.add(CacheSlot(None)) }
    cache
}

fn refreshCache(cache: List<CacheSlot>, start: Int): Int {
    for index in 0..<cache.size { cache[index].value = Some(RetainedValue(start + index)) }
    var total = 0
    for slot in cache { total += slot.value.unwrap().number }
    total
}

fn refreshCacheTail(cache: List<RetainedValue>, start: Int): Int {
    val tail = cache.size - 64
    for index in 0..<64 { cache[tail + index] = RetainedValue(start + index) }
    var total = 0
    for index in 0..<64 { total += cache[tail + index].number }
    total
}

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
    if parameters.size != 3 { throw Exception("expected <lists|tasks|cache|cache-sparse|mixed> <batches> <size>") }
    val workload = parameters[0]
    val batches = parameters[1].parseInt().expect("invalid batch count")
    val size = parameters[2].parseInt().expect("invalid batch size")
    if batches < 1 || size < 1 { throw Exception("batch dimensions must be positive") }
    val cache = makeCache(if workload == "cache" || workload == "mixed" { size } else { 0 })
    val sparseCache: List<RetainedValue> = []
    if workload == "cache-sparse" {
        if size < 64 { throw Exception("sparse cache needs at least 64 entries") }
        for index in 0..<size { sparseCache.add(RetainedValue(index)) }
    }
    var total = 0
    for batch in 0..<batches {
        val start = batch * size
        total += match workload {
            "lists" => sumList(start, size),
            "tasks" => await sumTasks(start, size),
            "cache" => refreshCache(cache, start),
            "cache-sparse" => refreshCacheTail(sparseCache, batch * 64),
            "mixed" => {
                val expected = refreshCache(cache, start)
                val lists = sumList(start, size)
                val tasks = await sumTasks(start, size)
                if lists != expected || tasks != expected { throw Exception("mixed workload checksums differ") }
                expected
            },
            _ => throw Exception("expected lists, tasks, cache, cache-sparse or mixed"),
        }
    }
    print(total)
}
