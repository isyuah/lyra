import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
from statistics import median
import subprocess
import tempfile
from time import perf_counter


PACKAGE = Path(__file__).with_name('managed-gc')
PROFILE_PREFIX = b'LYRA_GC_STATS '
SPARSE_UPDATES = 64


def read_gc_profile(stderr):
    lines = stderr.splitlines()
    if len(lines) != 1 or not lines[0].startswith(PROFILE_PREFIX):
        raise ValueError(f'expected one LYRA_GC_STATS report, got {stderr.decode(errors="replace")!r}')
    return json.loads(lines[0][len(PROFILE_PREFIX):])


def positive(value):
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError('expected a positive integer')
    return number


def measure(executable, workload, batches, size, expected, timeout, environment):
    start = perf_counter()
    result = subprocess.run([executable, workload, str(batches), str(size)], capture_output=True, timeout=timeout,
                            env={**environment, 'LYRA_GC_STATS': '1'})
    elapsed = (perf_counter() - start) * 1000
    if result.returncode or result.stdout != f'{expected}\n'.encode():
        raise ValueError(f'{workload}: expected checksum {expected}, got exit {result.returncode} '
                         f'and {result.stdout!r}: {result.stderr.decode(errors="replace")}')
    return {'wallMs': elapsed, 'gc': read_gc_profile(result.stderr)}


def main():
    parser = argparse.ArgumentParser(description='Measure Lyra GC under lists, tasks, a retained cache and mixed workloads.')
    parser.add_argument('compiler', type=Path)
    parser.add_argument('--list-batches', type=positive, default=400)
    parser.add_argument('--list-size', type=positive, default=4096)
    parser.add_argument('--task-batches', type=positive, default=5)
    parser.add_argument('--tasks-per-batch', type=positive, default=2000)
    parser.add_argument('--cache-batches', type=positive, default=400)
    parser.add_argument('--cache-size', type=positive, default=4096)
    parser.add_argument('--sparse-cache-batches', type=positive, default=24000)
    parser.add_argument('--sparse-cache-size', type=positive, default=250000)
    parser.add_argument('--mixed-batches', type=positive, default=300)
    parser.add_argument('--mixed-size', type=positive, default=256)
    parser.add_argument('--workloads', nargs='+', choices=('lists', 'tasks', 'cache', 'cache-sparse', 'mixed'), default=('lists', 'tasks'))
    parser.add_argument('--runs', type=positive, default=5)
    parser.add_argument('--timeout', type=positive, default=120, help='seconds allowed per build or run')
    parser.add_argument('--output', type=Path, help='write the JSON report to this file')
    options = parser.parse_args()
    sizes = {'lists': (options.list_batches, options.list_size), 'tasks': (options.task_batches, options.tasks_per_batch),
             'cache': (options.cache_batches, options.cache_size), 'cache-sparse': (options.sparse_cache_batches, options.sparse_cache_size),
             'mixed': (options.mixed_batches, options.mixed_size)}
    workloads = {workload: sizes[workload] for workload in options.workloads}
    if 'cache-sparse' in workloads and options.sparse_cache_size < SPARSE_UPDATES:
        parser.error(f'the sparse cache must have at least {SPARSE_UPDATES} entries')
    if any(batches * (SPARSE_UPDATES if workload == 'cache-sparse' else size) > 2**32
           for workload, (batches, size) in workloads.items()):
        parser.error('each workload checksum must fit in an Int')

    compiler = options.compiler.resolve()
    try:
        report = {'platform': platform.platform(), 'machine': platform.machine(), 'cpuCount': os.cpu_count(),
                  'compilerVersion': subprocess.check_output([compiler, '--version'], text=True, timeout=options.timeout).strip(),
                  'workloads': {}}
        with tempfile.TemporaryDirectory(prefix='lyra-gc-bench-') as temporary:
            root = Path(temporary)
            package = root / 'package'
            shutil.copytree(PACKAGE, package)
            executable = root / ('benchmark.exe' if os.name == 'nt' else 'benchmark')
            environment = {**os.environ, 'LYRA_CACHE': str(root / 'cache')}
            build = subprocess.run([compiler, 'build', package, '--release', '--offline', '-o', executable],
                                   env=environment, capture_output=True, timeout=options.timeout)
            if build.returncode:
                raise ValueError(build.stderr.decode(errors='replace'))
            with executable.open('rb') as binary:
                report['applicationSha256'] = hashlib.file_digest(binary, 'sha256').hexdigest()
            for workload, (batches, size) in workloads.items():
                updates = SPARSE_UPDATES if workload == 'cache-sparse' else size
                count = batches * updates
                expected = count * (count - 1) // 2
                samples = [measure(executable, workload, batches, size, expected, options.timeout, environment)
                           for _ in range(options.runs)]
                report['workloads'][workload] = {'batches': batches, 'batchSize': size, 'checksum': expected,
                                                 'medianWallMs': median(sample['wallMs'] for sample in samples), 'runs': samples}
                if workload == 'cache-sparse':
                    report['workloads'][workload]['updatesPerBatch'] = updates
        text = json.dumps(report, ensure_ascii=False, indent=2) + '\n'
        if options.output:
            options.output.parent.mkdir(parents=True, exist_ok=True)
            options.output.write_text(text, encoding='utf-8')
        print(text, end='')
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(1, f'benchmark failed: {error}\n')


if __name__ == '__main__':
    main()
