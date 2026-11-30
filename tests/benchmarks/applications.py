import argparse
import asyncio
from contextlib import contextmanager
import ctypes
import hashlib
import json
import math
import os
from pathlib import Path
import platform
from queue import Empty, Queue
import shutil
from statistics import median
import subprocess
import tempfile
from threading import Thread
from time import perf_counter

from managed_gc import read_gc_profile


BODY = b'{"message":"hello","value":42}'
LYRA_HTTP = '''
import std.http.{HttpServerOptions, Request, Response, Router, Shutdown, listen}
import std.io.{readLine}

async fn main(): Unit {
    val listener = match listen(0, options: HttpServerOptions(capacity: 64, maxRequestsPerConnection: Some(10000))) {
        Ok(value) => value, Err(error) => throw Exception(error.message()),
    }
    val shutdown = Shutdown()
    val router = Router()
    val response = Response.bytes(200, "application/json", "{\\"message\\":\\"hello\\",\\"value\\":42}".toBytes())
    router.get("/data", async (request: Request) => {
        response
    })
    spawn blocking { val _ = readLine(); shutdown.request() };
    print(listener.port())
    await router.serve(listener, Some(shutdown))
}
'''
LYRA_HTTP_WITH_ACCEPTED = '''
import std.http.{HttpErrorKind, HttpServerOptions, Request, Response, listen}
import std.io.{readLine}

async fn main(): Unit {
    val listener = match listen(0, options: HttpServerOptions(capacity: 64, maxRequestsPerConnection: Some(10000))) {
        Ok(value) => value, Err(error) => throw Exception(error.message()),
    }
    val response = Response.bytes(200, "application/json", "{\\"message\\":\\"hello\\",\\"value\\":42}".toBytes())
    spawn blocking { val _ = readLine(); listener.close() };
    print(listener.port())
    while true {
        match await listener.withAccepted(-1, async (request: Request) => {
            match await request.respond(response) {
                Ok(_) => true, Err(error) => throw Exception(error.message()),
            }
        }) {
            Ok(_) => {},
            Err(error) => {
                if error.kind == HttpErrorKind.Closed { break }
                throw Exception(error.message())
            },
        }
    }
}
'''
LYRA_HTTP_ACCEPT = '''
import std.http.{HttpErrorKind, HttpServerOptions, Response, listen}
import std.io.{readLine}

async fn main(): Unit {
    val listener = match listen(0, options: HttpServerOptions(capacity: 64, maxRequestsPerConnection: Some(10000))) {
        Ok(value) => value, Err(error) => throw Exception(error.message()),
    }
    val response = Response.bytes(200, "application/json", "{\\"message\\":\\"hello\\",\\"value\\":42}".toBytes())
    spawn blocking { val _ = readLine(); listener.close() };
    print(listener.port())
    while true {
        match await listener.accept() {
            Ok(request) => match await request.respond(response) {
                Ok(_) => {}, Err(error) => throw Exception(error.message()),
            },
            Err(error) => {
                if error.kind == HttpErrorKind.Closed { break }
                throw Exception(error.message())
            },
        }
    }
}
'''
GO_HTTP = '''package main

import (
    "bufio"
    "context"
    "fmt"
    "net"
    "net/http"
    "os"
    "time"
)

func main() {
    listener, err := net.Listen("tcp4", "127.0.0.1:0")
    if err != nil { panic(err) }
    capacity := make(chan struct{}, 64)
    server := &http.Server{
        ReadHeaderTimeout: 30 * time.Second,
        IdleTimeout: 5 * time.Second,
        Handler: http.HandlerFunc(func(response http.ResponseWriter, request *http.Request) {
            capacity <- struct{}{}
            defer func() { <-capacity }()
            if request.Method != "GET" || request.URL.Path != "/data" {
                http.NotFound(response, request)
                return
            }
            response.Header().Set("Content-Type", "application/json")
            fmt.Fprint(response, "{\\"message\\":\\"hello\\",\\"value\\":42}")
        }),
    }
    go func() {
        bufio.NewReader(os.Stdin).ReadString('\\n')
        server.Shutdown(context.Background())
    }()
    fmt.Println(listener.Addr().(*net.TCPAddr).Port)
    if err := server.Serve(listener); err != http.ErrServerClosed { panic(err) }
}
'''


def positive(value):
    number = int(value)
    if number < 1:
        raise argparse.ArgumentTypeError('expected a positive integer')
    return number


def distribution(samples):
    ordered = sorted(samples)
    return {'samples': len(samples), 'p50': median(ordered), 'p95': ordered[math.ceil(len(ordered) * 0.95) - 1],
            'p99': ordered[math.ceil(len(ordered) * 0.99) - 1], 'min': ordered[0], 'max': ordered[-1]}


def command(arguments, environment, timeout):
    start = perf_counter()
    result = subprocess.run(arguments, capture_output=True, env=environment, timeout=timeout)
    elapsed = (perf_counter() - start) * 1000
    if result.returncode:
        raise ValueError(f'{arguments[0]} exited with {result.returncode}: {result.stderr.decode(errors="replace")}')
    return elapsed, result


def memory(process):
    if os.name == 'nt':
        class Counters(ctypes.Structure):
            _fields_ = [('size', ctypes.c_ulong), ('faults', ctypes.c_ulong),
                        *[(name, ctypes.c_size_t) for name in ('peakRss', 'rss', 'peakPaged', 'paged', 'peakNonPaged',
                                                             'nonPaged', 'pagefile', 'peakPagefile', 'private')]]

        kernel = ctypes.WinDLL('kernel32', use_last_error=True)
        kernel.OpenProcess.argtypes = [ctypes.c_ulong, ctypes.c_int, ctypes.c_ulong]
        kernel.OpenProcess.restype = ctypes.c_void_p
        kernel.CloseHandle.argtypes = [ctypes.c_void_p]
        psapi = ctypes.WinDLL('psapi', use_last_error=True)
        psapi.GetProcessMemoryInfo.argtypes = [ctypes.c_void_p, ctypes.POINTER(Counters), ctypes.c_ulong]
        handle = kernel.OpenProcess(0x410, False, process.pid)
        if not handle:
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            counters = Counters()
            counters.size = ctypes.sizeof(counters)
            if not psapi.GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.size):
                raise ctypes.WinError(ctypes.get_last_error())
            return {'rssBytes': counters.rss, 'peakRssBytes': counters.peakRss}
        finally:
            kernel.CloseHandle(handle)
    fields = dict(line.split(':', 1) for line in Path(f'/proc/{process.pid}/status').read_text().splitlines())
    return {'rssBytes': int(fields['VmRSS'].split()[0]) * 1024, 'peakRssBytes': int(fields['VmHWM'].split()[0]) * 1024}


def cpu_time_ms(process):
    if os.name == 'nt':
        class FileTime(ctypes.Structure):
            _fields_ = [('low', ctypes.c_ulong), ('high', ctypes.c_ulong)]

        kernel = ctypes.WinDLL('kernel32', use_last_error=True)
        kernel.OpenProcess.argtypes = [ctypes.c_ulong, ctypes.c_int, ctypes.c_ulong]
        kernel.OpenProcess.restype = ctypes.c_void_p
        kernel.CloseHandle.argtypes = [ctypes.c_void_p]
        kernel.GetProcessTimes.argtypes = [ctypes.c_void_p, ctypes.POINTER(FileTime), ctypes.POINTER(FileTime),
                                           ctypes.POINTER(FileTime), ctypes.POINTER(FileTime)]
        handle = kernel.OpenProcess(0x1000, False, process.pid)
        if not handle:
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            created, exited, kernel_time, user_time = FileTime(), FileTime(), FileTime(), FileTime()
            if not kernel.GetProcessTimes(handle, ctypes.byref(created), ctypes.byref(exited),
                                          ctypes.byref(kernel_time), ctypes.byref(user_time)):
                raise ctypes.WinError(ctypes.get_last_error())
            ticks = lambda value: (value.high << 32) | value.low
            return (ticks(kernel_time) + ticks(user_time)) / 10000
        finally:
            kernel.CloseHandle(handle)
    stat = Path(f'/proc/{process.pid}/stat').read_text().rsplit(')', 1)[1].split()
    ticks_per_second = os.sysconf('SC_CLK_TCK')
    return (int(stat[11]) + int(stat[12])) * 1000 / ticks_per_second


@contextmanager
def server(executable, environment, timeout, gc_profile):
    with subprocess.Popen([executable], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          env=environment) as process:
        lines = Queue()
        reader = Thread(target=lambda: lines.put(process.stdout.readline()), daemon=True)
        reader.start()
        try:
            try:
                line = lines.get(timeout=timeout)
            except Empty as error:
                raise TimeoutError('HTTP server did not report its listening port') from error
            if not line:
                raise ValueError(f'HTTP server exited before listening: {process.stderr.read().decode(errors="replace")}')
            shutdown = {}
            yield process, int(line), shutdown
            process.stdin.write(b'stop\n')
            process.stdin.flush()
            _, error = process.communicate(timeout=timeout)
            if process.returncode or (error and not gc_profile):
                raise ValueError(f'HTTP server shutdown failed: {process.returncode}: {error.decode(errors="replace")}')
            if gc_profile:
                shutdown['gc'] = read_gc_profile(error)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=timeout)
            reader.join(timeout=timeout)


async def http_load(port, connections, requests, warmups, timeout):
    ready = asyncio.Queue()
    begin = asyncio.Event()
    request = b'GET /data HTTP/1.1\r\nHost: localhost\r\n\r\n'

    async def worker(connection_index):
        reader, writer = await asyncio.open_connection('127.0.0.1', port)
        try:
            async def exchange(request_index):
                try:
                    writer.write(request)
                    await writer.drain()
                    head = await reader.readuntil(b'\r\n\r\n')
                    fields = head.split(b'\r\n')
                    if fields[0].split()[1] != b'200':
                        raise ValueError(f'unexpected HTTP response: {head!r}')
                    lengths = [int(field.split(b':', 1)[1]) for field in fields[1:] if field.lower().startswith(b'content-length:')]
                    if lengths != [len(BODY)] or await reader.readexactly(lengths[0]) != BODY:
                        raise ValueError('HTTP benchmark produced a different response body')
                except asyncio.IncompleteReadError as error:
                    raise ValueError(f'connection {connection_index}, request {request_index}: received '
                                     f'{error.partial[:160]!r} before EOF') from error

            for request_index in range(warmups):
                await exchange(request_index + 1)
            await ready.put(True)
            await begin.wait()
            samples = []
            for request_index in range(requests):
                start = perf_counter()
                await exchange(warmups + request_index + 1)
                samples.append((perf_counter() - start) * 1000)
            return samples
        finally:
            writer.close()
            await writer.wait_closed()

    async with asyncio.timeout(timeout):
        workers = [asyncio.create_task(worker(index + 1)) for index in range(connections)]
        all_ready = asyncio.create_task(ready.get())
        try:
            for _ in range(connections):
                done, _ = await asyncio.wait([all_ready, *workers], return_when=asyncio.FIRST_COMPLETED)
                for result in done:
                    result.result()
                await all_ready
                all_ready = asyncio.create_task(ready.get())
            start = perf_counter()
            begin.set()
            samples = [sample for result in await asyncio.gather(*workers) for sample in result]
            elapsed = perf_counter() - start
            return {'requests': len(samples), 'seconds': elapsed, 'requestsPerSecond': len(samples) / elapsed,
                    'latencyMs': distribution(samples)}
        finally:
            all_ready.cancel()
            for task in workers:
                task.cancel()
            await asyncio.gather(all_ready, *workers, return_exceptions=True)


def main():
    parser = argparse.ArgumentParser(description='Compare native Lyra and Go application startup, memory, builds, and HTTP/1 keep-alive.')
    parser.add_argument('compiler', type=Path)
    parser.add_argument('--go', default=shutil.which('go'), help='Go compiler, required for the comparison')
    parser.add_argument('--runs', type=positive, default=10)
    parser.add_argument('--http-runs', type=positive, default=5, help='fresh server processes per connection count')
    parser.add_argument('--requests', type=positive, default=1000, help='measured requests per connection')
    parser.add_argument('--lyra-http-mode', choices=('router', 'with-accepted', 'accept'), default='router',
                        help='compare Router.serve with scoped or manual listener accept loops')
    parser.add_argument('--lyra-http-capacity', type=positive, default=64,
                        help='Lyra HTTP server handler capacity (1..64)')
    parser.add_argument('--connections', nargs='+', type=positive, default=[1, 16, 64])
    parser.add_argument('--warmups', type=positive, default=10)
    parser.add_argument('--functions', type=positive, default=200)
    parser.add_argument('--gc-stats', action='store_true', help='collect GC metrics from each Lyra HTTP server')
    parser.add_argument('--timeout', type=positive, default=120)
    parser.add_argument('--output', type=Path, help='write the measured JSON report to this file')
    options = parser.parse_args()
    if not options.go or max(options.connections) > 64 or options.lyra_http_capacity > 64 or options.requests + options.warmups > 10000:
        parser.error('provide --go, capacities and connections in 1..64, and at most 10000 total requests per connection')
    report = {'platform': platform.platform(), 'machine': platform.machine(), 'cpuCount': os.cpu_count(),
              'pythonVersion': platform.python_version(),
              'configuration': {'runs': options.runs, 'httpRuns': options.http_runs, 'requestsPerConnection': options.requests,
                                'connections': options.connections, 'warmups': options.warmups, 'functions': options.functions,
                                'gcStats': options.gc_stats, 'lyraHttpMode': options.lyra_http_mode,
                                'lyraHttpCapacity': options.lyra_http_capacity},
              'languages': {}}
    try:
        compiler_image = options.compiler.resolve()
        if compiler_image.with_name(compiler_image.name + '.real').is_file():
            compiler_image = compiler_image.with_name(compiler_image.name + '.real')
        with compiler_image.open('rb') as binary:
            report['compilerSha256'] = hashlib.file_digest(binary, 'sha256').hexdigest()
        with tempfile.TemporaryDirectory(prefix='lyra-app-bench-') as temporary:
            root = Path(temporary)
            suffix = '.exe' if os.name == 'nt' else ''
            environment = {**os.environ, 'LYRA_CACHE': str(root / 'cache'), 'GOCACHE': str(root / 'go-cache'),
                           'GOPROXY': 'off', 'GOTOOLCHAIN': 'local', 'CGO_ENABLED': '0'}
            environment.pop('LYRA_GC_STATS', None)
            for language in ('lyra', 'go'):
                package = root / language
                package.mkdir()
                executable = package / ('startup' + suffix)
                http = package / ('http' + suffix)
                if language == 'lyra':
                    (package / 'src').mkdir()
                    (package / 'lyra.json').write_text('{"name":"bench/app","version":"0.1.0"}', encoding='utf-8')
                    source = package / 'src/main.ly'
                    declarations = ''.join(f'fn value{index}(input: Int): Int {{ input + {index} }}\n' for index in range(options.functions))
                    code = declarations + 'fn main(): Unit { print(value0(42)) }\n'
                    build = [str(options.compiler.resolve()), 'build', str(package), '--release', '--offline', '-o']
                    version = subprocess.check_output([options.compiler.resolve(), '--version'], text=True).strip()
                else:
                    source = package / 'main.go'
                    declarations = ''.join(f'func value{index}(input int64) int64 {{ return input + {index} }}\n' for index in range(options.functions))
                    code = 'package main\nimport "fmt"\n' + declarations + 'func main() { fmt.Println(value0(42)) }\n'
                    build = [str(options.go), 'build', '-trimpath', '-o']
                    version = subprocess.check_output([options.go, 'version'], text=True).strip()
                source.write_text(code, encoding='utf-8')
                arguments = [*build, str(executable), *([str(source)] if language == 'go' else [])]
                cold, _ = command(arguments, environment, options.timeout)
                unchanged, _ = command(arguments, environment, options.timeout)
                source.write_text(code.replace('input + 0', 'input + 1'), encoding='utf-8')
                changed, _ = command(arguments, environment, options.timeout)
                restored, _ = command(arguments, environment, options.timeout)
                startup = []
                for index in range(options.runs + options.warmups):
                    elapsed, result = command([executable], environment, options.timeout)
                    if result.stdout != b'43\n' or result.stderr:
                        raise ValueError(f'{language} startup returned an unexpected value: {result.stdout!r} {result.stderr!r}')
                    if index >= options.warmups:
                        startup.append(elapsed)
                lyra_http = {'router': LYRA_HTTP, 'with-accepted': LYRA_HTTP_WITH_ACCEPTED,
                             'accept': LYRA_HTTP_ACCEPT}[options.lyra_http_mode]
                lyra_http = lyra_http.replace('capacity: 64', f'capacity: {options.lyra_http_capacity}')
                source.write_text(lyra_http if language == 'lyra' else GO_HTTP, encoding='utf-8')
                http_arguments = [*build, str(http), *([str(source)] if language == 'go' else [])]
                command(http_arguments, environment, options.timeout)
                result = {'version': version, 'binaryBytes': executable.stat().st_size, 'httpBinaryBytes': http.stat().st_size,
                          'buildMs': {'cold': cold, 'unchanged': unchanged, 'bodyEdit': changed, 'unchangedAfterEdit': restored},
                          'startupMs': distribution(startup), 'http': []}
                gc_profile = language == 'lyra' and options.gc_stats
                server_environment = {**environment, 'LYRA_GC_STATS': '1'} if gc_profile else environment
                for connections in options.connections:
                    measurements = []
                    for run_index in range(options.http_runs):
                        with server(http, server_environment, options.timeout, gc_profile) as (process, port, shutdown):
                            before = memory(process)
                            cpu_before = cpu_time_ms(process)
                            try:
                                load = asyncio.run(http_load(port, connections, options.requests, options.warmups, options.timeout))
                            except (asyncio.IncompleteReadError, ValueError) as error:
                                raise ValueError(f'{language} HTTP run {run_index + 1}/{options.http_runs} with '
                                                 f'{connections} connections failed: {error}') from error
                            cpu_ms = cpu_time_ms(process) - cpu_before
                            measurement = {'memoryBefore': before, 'memoryAfter': memory(process), 'serverCpuMs': cpu_ms,
                                           'serverCpuCores': cpu_ms / (load['seconds'] * 1000), **load}
                        measurements.append({**measurement, **shutdown})
                    result['http'].append({'connections': connections, 'runs': measurements,
                                           'requestsPerSecond': distribution([item['requestsPerSecond'] for item in measurements])})
                report['languages'][language] = result
        text = json.dumps(report, ensure_ascii=False, indent=2) + '\n'
        if options.output:
            options.output.parent.mkdir(parents=True, exist_ok=True)
            options.output.write_text(text, encoding='utf-8')
        print(text, end='')
    except (OSError, ValueError, subprocess.SubprocessError, TimeoutError, asyncio.IncompleteReadError) as error:
        parser.exit(1, f'benchmark failed: {error}\n')


if __name__ == '__main__':
    main()
