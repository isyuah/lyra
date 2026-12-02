import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from platform_cli import executable


COMPILER = Path(sys.argv.pop(1)).resolve()
SOURCE = '''
class Cell(var next: Cell?, val text: String)

fn replace(ref target: Cell?, child: Cell): Unit { target = Some(child) }

fn churn(): Int {
    var total = 0
    for index in 0..<512 {
        val temporary = Cell(None, "number " + index.toString())
        total += temporary.text.byteSize
    }
    total
}

class DelayedInit {
    val child: Cell

    init() {
        val _ = churn()
        child = Cell(None, "after collection")
        val _ = churn()
    }
}

trait TextMeasure { fn size(text: String): Int }
class ByteMeasure {
    pub fn size(text: String): Int { text.byteSize }
}

async fn measureText(measure: dyn TextMeasure): Int {
    var chunk = "a"
    for index in 0..<13 { chunk += chunk }
    measure.size(chunk + chunk)
}

async fn waitForCancellation(ready: Channel<Unit>, gate: Channel<Unit>): Unit {
    val kept = Cell(None, "cancelled")
    defer print(kept.text)
    await ready.send({})
    await gate.receive();
}

async fn completeCell(index: Int): Result<Cell, String> {
    Ok(Cell(None, "outcome " + index.toString()))
}

async fn checkCompletedOutcomes(): Unit {
    for index in 0..<128 {
        match awaitOutcome(completeCell(index)) {
            Completed(Ok(cell)) => { #assert(cell.text == "outcome " + index.toString()) },
            _ => throw Exception("expected completed task with a cell"),
        }
    }
}

struct Entry(var cell: Cell, var revision: Int)
struct Record(var entry: Entry, val tag: Int)

async fn growRecords(records: List<Record>): Cell {
    for index in 1..<48 {
        records.add(Record(Entry(Cell(None, "cell " + index.toString()), index), index))
    }
    records[0].entry.revision = 7
    gcCollect()
    Cell(None, "cell " + 99.toString())
}

fn boxRecords(records: Any...): FrozenList<Any> { FrozenList(records) }

async fn checkInlineListReferences(): Unit {
    val records = [Record(Entry(Cell(None, "old"), 0), 0)]
    records[0].entry.cell = await growRecords(records)
    gcCollect()
    #assert(records[0].entry.revision == 7)
    val removed = records.removeAt(1)
    gcCollect()
    #assert(removed.entry.cell.text == "cell 1" && records[1].entry.cell.text == "cell 2")
    val frozen = FrozenList(records.slice(0..<24))
    val boxed = boxRecords(...records.slice(24..<records.size))
    var index = 0
    for record in frozen {
        gcCollect()
        #assert(record.entry.cell.text == "cell " + (if index == 0 { 99 } else { index + 1 }).toString())
        index += 1
    }
    #assert(index == 24)
    for value in boxed {
        gcCollect()
        val restored = (value as? Record).unwrap()
        #assert(restored.tag == index + 1 && restored.entry.cell.text == "cell " + restored.tag.toString())
        index += 1
    }
    #assert(index == 47)
}

async fn main(): Unit {
    print(await measureText(ByteMeasure() as dyn TextMeasure))
    await checkCompletedOutcomes()
    await checkInlineListReferences()
    print(DelayedInit().child.text)
    val holder = Cell(None, "parent")
    val list = [holder]
    print(churn())
    replace(ref holder.next, Cell(None, "child"))
    list.add(Cell(None, "list"))
    val pipe = Channel<Cell>(1)
    val worker = parallel {
        val message = Cell(None, "parallel")
        await pipe.send(message)
        gcCollect()
        message
    }
    val native = blocking {
        val value = Cell(None, "blocking")
        gcCollect()
        value
    }
    val message = (await pipe.receive()).unwrap()
    defer print(holder.next.unwrap().text)
    print(churn())
    print(message.text)
    print((await worker).text)
    print((await native).text)
    gcCollect()
    print(list[1].text)
    val ready = Channel<Unit>(0)
    val gate = Channel<Unit>(0)
    val child = spawn waitForCancellation(ready, gate)
    await ready.receive();
    gcCollect()
    child.cancel()
    match awaitOutcome(child) { Cancelled(_) => {}, _ => throw Exception("expected cancellation") }
}
'''


class PreciseGc(unittest.TestCase):
    def test_real_collections_preserve_live_data_and_reclaim_dead_allocations(self):
        with tempfile.TemporaryDirectory(prefix='lyra-precise-gc-') as workspace:
            root = Path(workspace)
            (root / 'src').mkdir()
            (root / 'src/main.ly').write_text(SOURCE, encoding='utf-8')
            (root / 'lyra.json').write_text('{"name":"test/precisegc","version":"1.0.0"}', encoding='utf-8')
            environment = {**os.environ, 'LYRA_CACHE': str(root / 'cache'), 'LYRA_GC_STATS': '1', 'LYRA_GC_STRESS': '1',
                           'LYRA_GC_VERIFY_YOUNG': '1', 'LYRA_PARALLEL_WORKERS': '2'}
            for mode in ([], ['--release'], ['--release', '--debug-info']):
                with self.subTest(mode=mode):
                    app = executable(root / 'program')
                    built = subprocess.run([COMPILER, 'build', root, *mode, '-o', app], env=environment,
                                           capture_output=True, text=True, encoding='utf-8', timeout=45)
                    self.assertEqual(built.returncode, 0, built.stderr)
                    run = subprocess.run([app], env=environment, capture_output=True, text=True, encoding='utf-8', timeout=25)
                    self.assertEqual(run.returncode, 0, run.stderr)
                    self.assertEqual(run.stdout.splitlines(), ['16384', 'after collection', '5010', '5010', 'parallel', 'parallel',
                                                               'blocking', 'list', 'cancelled', 'child'])
                    stats_line, = run.stderr.splitlines()
                    self.assertTrue(stats_line.startswith('LYRA_GC_STATS '), stats_line)
                    stats = json.loads(stats_line.removeprefix('LYRA_GC_STATS '))
                    self.assertGreaterEqual(stats['majorCollections'], 4)
                    self.assertGreater(stats['minorCollections'], 1)
                    self.assertGreater(stats['promotedBytes'], 0)
                    self.assertGreater(stats['reclaimedBytes'], 4096)


if __name__ == '__main__':
    unittest.main()
