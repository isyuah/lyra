#include "managed.h"
#include "byte_buffer.h"
#include "native_async.h"
#include "process_group.h"
#include "pseudo_terminal.h"
#include "sigpipe.h"
#include "strings.h"
#include "tasks.h"

#include <algorithm>
#include <array>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <uv.h>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

enum Status { invalid = -1, timedOut = -2, outputLimit = -3, cancelled = -4 };

struct LaunchGuard {
#ifdef _WIN32
    static inline std::mutex inheritedHandles;
    std::lock_guard<std::mutex> lock{inheritedHandles};
#endif
};

std::string_view text(const void* value) { return {lyraStringBytes(value), lyraStringLength(value)}; }

void pointers(std::vector<std::string>& values, std::vector<char*>& result) {
    result.reserve(values.size() + 1);
    for (auto& value : values) result.push_back(value.data());
    result.push_back(nullptr);
}

bool sameEnvironmentName(std::string_view left, std::string_view right) {
#ifdef _WIN32
    auto wide = [](std::string_view text) {
        auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
        std::wstring result(count, L'\0');
        if (count) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), result.data(), count);
        return result;
    };
    auto first = wide(left), second = wide(right);
    return CompareStringOrdinal(first.data(), static_cast<int>(first.size()), second.data(), static_cast<int>(second.size()), TRUE) == CSTR_EQUAL;
#else
    return left == right;
#endif
}

struct LaunchOptions {
    std::vector<std::string> arguments, environment;
    std::vector<char*> argv, env;
    std::string cwd;

    int prepare(const void* const* args, std::int64_t count, const void* directory,
                const void* const* changes, std::int64_t changeCount, std::int64_t environmentMode) {
        if (count == 0) return invalid;
        arguments.reserve(count);
        for (std::int64_t index = 0; index < count; ++index) {
            auto value = text(args[index]);
            if (value.find('\0') != value.npos) return invalid;
            arguments.emplace_back(value);
        }
        if (arguments.front().empty()) return invalid;
        cwd = text(directory);
        if (cwd.find('\0') != cwd.npos) return invalid;
        pointers(arguments, argv);
        if (environmentMode == 0) return 0;
        if (environmentMode == 2) {
            uv_env_item_t* items;
            int size;
            if (int status = uv_os_environ(&items, &size)) return -status;
            for (int index = 0; index < size; ++index) {
                environment.emplace_back(items[index].name).append("=").append(items[index].value);
            }
            uv_os_free_environ(items, size);
        }
        for (std::int64_t index = 0; index < changeCount; ++index) {
            auto name = text(changes[index * 2]);
            const auto* change = changes[index * 2 + 1];
            if (name.empty() || name.find_first_of("=\0", 0, 2) != name.npos) return invalid;
            auto sameName = [&](const std::string& entry) {
                return sameEnvironmentName(std::string_view(entry).substr(0, entry.find('=')), name);
            };
            std::erase_if(environment, sameName);
            if (change) {
                auto value = text(change);
                if (value.find('\0') != value.npos) return invalid;
                environment.emplace_back(name).append("=").append(value);
            }
        }
        pointers(environment, env);
        return 0;
    }

    void apply(uv_process_options_t& options) {
        options.file = argv[0];
        options.args = argv.data();
        options.env = env.empty() ? nullptr : env.data();
        options.cwd = cwd.empty() ? nullptr : cwd.c_str();
#ifdef _WIN32
        options.flags = UV_PROCESS_WINDOWS_HIDE;
#endif
    }
};

struct ProcessResult {
    std::int64_t status{}, exitCode{}, signal{};
    const void* output{};
    const void* errors{};
};

struct Process;

struct Capture {
    uv_pipe_t pipe{};
    Process* owner{};
    bool opened{};
    std::array<char, 8192> input;
    std::vector<char> bytes;
};

struct Process {
    uv_loop_t loop{};
    uv_timer_t timer{};
    uv_process_t child{};
    uv_pipe_t input{};
    uv_write_t inputWrite{};
    Capture output, errors;
    ProcessResult result;
    std::size_t bytesLeft;
    const char* inputBytes{};
    std::size_t inputLength{}, inputOffset{};
    std::uint64_t deadline{};
    bool running{}, timerOpen{}, inputOpen{};
};

template <class Handle>
void close(Handle& handle) { uv_close(reinterpret_cast<uv_handle_t*>(&handle), nullptr); }

void closeCapture(Capture& capture) {
    if (!capture.opened) return;
    capture.opened = false;
    close(capture.pipe);
}

void closeInput(Process& process) {
    if (!process.inputOpen) return;
    process.inputOpen = false;
    close(process.input);
}

void finishWhenDrained(Process& process) {
    if (process.timerOpen && !process.running && !process.output.opened && !process.errors.opened) {
        process.timerOpen = false;
        close(process.timer);
    }
}

void fail(Process& process, int status) {
    if (process.result.status) return;
    process.result.status = status;
    closeInput(process);
    closeCapture(process.output);
    closeCapture(process.errors);
    if (process.running) {
        auto stopped = uv_process_kill(&process.child, SIGKILL);
        if (stopped != 0 && stopped != UV_ESRCH) process.result.status = -stopped;
    }
    finishWhenDrained(process);
}

void drain(uv_stream_t* stream, ssize_t count, const uv_buf_t* buffer) {
    auto& capture = *static_cast<Capture*>(stream->data);
    auto& process = *capture.owner;
    if (count == UV_EOF) {
        closeCapture(capture);
        finishWhenDrained(process);
    } else if (count < 0) {
        fail(process, -count);
    } else if (static_cast<std::size_t>(count) > process.bytesLeft) {
        fail(process, outputLimit);
    } else if (count != 0) {
        process.bytesLeft -= static_cast<std::size_t>(count);
        capture.bytes.insert(capture.bytes.end(), buffer->base, buffer->base + count);
    }
}

int openCapture(Capture& capture, Process& owner) {
    auto status = uv_pipe_init(&owner.loop, &capture.pipe, 0);
    if (status == 0) {
        capture.pipe.data = &capture;
        capture.owner = &owner;
        capture.opened = true;
    }
    return status;
}

int startCapture(Capture& capture) {
    return uv_read_start(reinterpret_cast<uv_stream_t*>(&capture.pipe), [](auto* handle, auto, auto* buffer) {
        auto& input = static_cast<Capture*>(handle->data)->input;
        *buffer = uv_buf_init(input.data(), input.size());
    }, drain);
}

void writeInput(Process& process) {
    if (!process.inputOpen) return;
    if (process.inputOffset == process.inputLength) { closeInput(process); return; }
    const auto count = static_cast<unsigned>(std::min<std::size_t>(65536, process.inputLength - process.inputOffset));
    auto buffer = uv_buf_init(const_cast<char*>(process.inputBytes + process.inputOffset), count);
    auto complete = [](uv_write_t* request, int status) {
        auto& process = *static_cast<Process*>(request->data);
        if (!process.inputOpen) return;
        if (status == UV_EPIPE || status == UV_ECONNRESET) closeInput(process);
        else if (status < 0) fail(process, -status);
        else writeInput(process);
    };
    auto status = uv_write(&process.inputWrite, reinterpret_cast<uv_stream_t*>(&process.input), &buffer, 1, complete);
    if (status < 0) complete(&process.inputWrite, status);
    else process.inputOffset += count;
}

void tick(uv_timer_t* timer) {
    lyraRuntime::GcCallbackScope gc;
    auto& process = *static_cast<Process*>(timer->data);
    if (lyraBlockingCancelled()) fail(process, cancelled);
    else if (uv_now(&process.loop) >= process.deadline) fail(process, timedOut);
}

void childExited(uv_process_t* child, std::int64_t code, int signal) {
    auto& process = *static_cast<Process*>(child->data);
    process.running = false;
    process.result.exitCode = code;
    process.result.signal = signal;
    closeInput(process);
    close(*child);
    finishWhenDrained(process);
}

void run(Process& process, LaunchOptions& launch, std::uint64_t timeout) {
    auto status = uv_loop_init(&process.loop);
    if (status != 0) { process.result.status = -status; return; }
    process.deadline = uv_now(&process.loop) + timeout;
    status = openCapture(process.output, process);
    if (!status) status = openCapture(process.errors, process);
    if (!status && process.inputLength) {
        status = uv_pipe_init(&process.loop, &process.input, 0);
        process.inputOpen = status == 0;
        process.inputWrite.data = &process;
    }
    if (!status) {
        status = uv_timer_init(&process.loop, &process.timer);
        process.timerOpen = status == 0;
        process.timer.data = &process;
    }
    if (!status) {
        uv_stdio_container_t streams[3]{};
        if (process.inputOpen) {
            streams[0].flags = static_cast<uv_stdio_flags>(UV_CREATE_PIPE | UV_READABLE_PIPE);
            streams[0].data.stream = reinterpret_cast<uv_stream_t*>(&process.input);
        }
        streams[1].flags = streams[2].flags = static_cast<uv_stdio_flags>(UV_CREATE_PIPE | UV_WRITABLE_PIPE);
        streams[1].data.stream = reinterpret_cast<uv_stream_t*>(&process.output.pipe);
        streams[2].data.stream = reinterpret_cast<uv_stream_t*>(&process.errors.pipe);
        uv_process_options_t options{};
        launch.apply(options);
        options.stdio = streams;
        options.stdio_count = 3;
        options.exit_cb = childExited;
        [[maybe_unused]] LaunchGuard launchGuard;
        status = uv_spawn(&process.loop, &process.child, &options);
        process.child.data = &process;
        process.running = uv_is_active(reinterpret_cast<uv_handle_t*>(&process.child)) != 0;
        if (status && !process.running && process.child.type == UV_PROCESS && process.child.loop == &process.loop)
            close(process.child);
    }
    if (!status) status = startCapture(process.output);
    if (!status) status = startCapture(process.errors);
    if (!status) {
        uv_update_time(&process.loop);
        auto now = uv_now(&process.loop);
        auto remaining = process.deadline > now ? process.deadline - now : 0;
        status = uv_timer_start(&process.timer, tick, std::min<std::uint64_t>(remaining, 20), 20);
    }
    if (status) fail(process, -status);
    [[maybe_unused]] lyraRuntime::SuppressSigpipe signal;
    if (!status) writeInput(process);
    { lyraRuntime::GcBlocking blocked; uv_run(&process.loop, UV_RUN_DEFAULT); }
    if (uv_loop_close(&process.loop) != 0) std::abort();
}

const ProcessResult* save(ProcessResult result) {
    auto* stored = lyraGcAllocTyped<ProcessResult, offsetof(ProcessResult, output), offsetof(ProcessResult, errors)>();
    *stored = result;
    return stored;
}

}

extern "C" const void** lyraProcessArgs(std::int64_t count) {
    return lyraGcAllocRefs<const void*>(static_cast<std::size_t>(count));
}

extern "C" void lyraProcessArg(const void** args, std::int64_t index, const void* value) {
    lyraRuntime::gcWrite(args + index);
    args[index] = value;
}

extern "C" const ProcessResult* lyraProcessRun(const void* const* args, std::int64_t count, const void* cwdValue,
                                                std::int64_t timeout, std::int64_t maxBytes, const void* input,
                                                const void* const* changes, std::int64_t changeCount, std::int64_t environmentMode) {
    if (lyraBlockingCancelled()) return save({cancelled});
    LaunchOptions launch;
    if (auto status = launch.prepare(args, count, cwdValue, changes, changeCount, environmentMode)) return save({status});
    Process process{};
    process.bytesLeft = maxBytes;
    process.inputBytes = lyraStringBytes(input);
    process.inputLength = lyraStringLength(input);
    run(process, launch, timeout);
    lyraGcKeepAlive(input);
    if (process.result.status == 0) {
        process.result.output = lyraStringFromBytes(process.output.bytes.data(), process.output.bytes.size());
        process.result.errors = lyraStringFromBytes(process.errors.bytes.data(), process.errors.bytes.size());
    }
    return save(process.result);
}

extern "C" std::int64_t lyraProcessStatus(const ProcessResult* result) { return result->status; }
extern "C" std::int64_t lyraProcessExitCode(const ProcessResult* result) { return result->exitCode; }
extern "C" std::int64_t lyraProcessSignal(const ProcessResult* result) { return result->signal; }
extern "C" const void* lyraProcessStdout(const ProcessResult* result) { return result->output; }
extern "C" const void* lyraProcessStderr(const ProcessResult* result) { return result->errors; }

namespace {

using lyraRuntime::BufferLease;
using lyraRuntime::GcBlocking;
using lyraRuntime::GcCallbackScope;
using lyraRuntime::GcNativeRoots;

enum class ChildOperation { Start, Read, Write, ClosePipe, Wait, Terminate, Close, ResizeTerminal };

int terminalStatus(int status) {
    switch (status) {
        case UV_EINVAL: return -3;
        case UV_ENOSYS: case UV_ENOTSUP: return -4;
        case UV_EBADF: return -5;
        default: return -status;
    }
}
struct Child;
struct ChildLoop;
struct ChildHandle { Child* child; };

struct ChildResult {
    ChildHandle* handle{};
    int status{};
    std::int64_t code{}, signal{}, count{}, pid{};
    bool uncertain{};
};

struct ChildCall {
    ChildOperation kind;
    ChildHandle* handle{};
    LyraTask* scope{};
    const void* const* args{};
    const void* cwd{};
    const void* const* changes{};
    const LyraByteSlice* bytes{};
    ChildResult** result{};
    LyraNativeAsync* operation{};
    std::int64_t count{}, changeCount{}, mode{};
    std::int64_t columns{}, rows{};
    int pipeIndex{};
    bool force{};
    bool isolated{};
    bool terminal{};
    BufferLease* lease{};
    uv_write_t write{};

    ChildResult& value() { return **result; }
    bool finish(int status, bool arbitrate = false) {
        delete std::exchange(lease, nullptr);
        value().status = status;
        auto* task = std::exchange(operation, nullptr);
        if (arbitrate && lyraNativeTryComplete(task, result)) return true;
        lyraNativeComplete(task, result);
        return false;
    }
};

struct ChildPipe {
    Child* child{};
    uv_pipe_t pipe{};
    ChildCall* transferring{};
    std::vector<ChildCall*> closeWaiters;
    std::vector<char> unread;
    std::size_t unreadOffset{};
    int endStatus{};
    bool opened{}, ending{}, closing{};

    uv_stream_t* stream() { return reinterpret_cast<uv_stream_t*>(&pipe); }
    int open(Child& owner, uv_loop_t& loop);
    void read(ChildCall& call);
    void write(ChildCall& call);
    void end(ChildCall* waiter = nullptr, bool drain = false);
    void stopRead(int status);
};

struct Child {
    ChildLoop& owner;
    uv_process_t process{};
    lyraRuntime::ProcessGroup group;
    lyraRuntime::PseudoTerminal pty;
#ifdef _WIN32
    uv_async_t consoleClosed{};
#endif
    ChildPipe pipes[3];
    std::vector<ChildCall*> exitWaiters, closeWaiters;
    std::int64_t code{}, signal{};
    int closeStatus{};
    unsigned openHandles{}, references{1};
    bool running{}, grouped{}, closing{}, closed{}, terminal{};

    void release() { if (--references == 0) delete this; }
    void start(ChildCall& call);
    int terminate(int signal);
    void exited(std::int64_t status, std::int64_t terminationSignal);
    bool pollGroup();
    int resize(std::int64_t columns, std::int64_t rows);
#ifdef _WIN32
    int finishConsoleOutput();
#endif
    void wait(ChildCall& call);
    void end(ChildCall* waiter = nullptr);
    void finishClose();
};

struct ChildLoop {
    enum class CommandKind { Start, Cancel, Finalize };
    struct Command { CommandKind kind; LyraGcRoot* call; Child* child; };

    uv_loop_t loop{};
    uv_async_t inbox{};
    uv_timer_t groupTimer{};
    uv_thread_t worker{};
    std::mutex mutex;
    std::deque<Command> commands;
    std::set<Child*> children;
    bool stopping{}, closingLoop{};

    ChildLoop() {
        if (uv_loop_init(&loop) || uv_timer_init(&loop, &groupTimer) || uv_async_init(&loop, &inbox, [](uv_async_t* handle) {
                GcCallbackScope gc;
                static_cast<ChildLoop*>(handle->data)->dispatch();
            })) std::abort();
        inbox.data = this;
        groupTimer.data = this;
        if (uv_thread_create(&worker, [](void* data) {
                auto& reactor = *static_cast<ChildLoop*>(data);
                auto registration = lyraGcEnterWorker();
                [[maybe_unused]] lyraRuntime::SuppressSigpipe signals;
                { GcBlocking gc; uv_run(&reactor.loop, UV_RUN_DEFAULT); }
                lyraGcLeaveWorker(registration);
            }, this)) std::abort();
    }

    void post(CommandKind kind, ChildCall* call = nullptr, Child* child = nullptr) {
        std::lock_guard lock(mutex);
        if (stopping) return;
        commands.push_back({kind, call ? lyraGcRootCreate(call) : nullptr, child});
        if (uv_async_send(&inbox)) std::abort();
    }

    void dispatch();
    void watchGroups() {
        if (uv_is_active(reinterpret_cast<uv_handle_t*>(&groupTimer))) return;
        if (uv_timer_start(&groupTimer, [](uv_timer_t* timer) {
            GcCallbackScope gc;
            auto& loop = *static_cast<ChildLoop*>(timer->data);
            bool pending = false;
            for (auto entry = loop.children.begin(); entry != loop.children.end();) {
                auto* child = *entry++;
                if (child->grouped && child->pollGroup()) pending = true;
            }
            if (!pending) {
                uv_timer_stop(timer);
                if (loop.closingLoop) close(*timer);
            }
        }, 0, 5)) std::abort();
    }
    void stop() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
            if (uv_async_send(&inbox)) std::abort();
        }
        { GcBlocking gc; if (uv_thread_join(&worker)) std::abort(); }
        if (uv_loop_close(&loop)) std::abort();
    }
};

ChildLoop& childLoop() {
    static auto* instance = new ChildLoop;
    static auto shutdown = std::atexit([] { childLoop().stop(); });
    if (shutdown) std::abort();
    return *instance;
}

LyraTask* childTask(ChildCall value) {
    auto* result = ::new (lyraGcAllocTyped<ChildResult, offsetof(ChildResult, handle)>()) ChildResult{};
    GcNativeRoots keepResult(result);
    auto** boxed = lyraGcAllocRefs<ChildResult*>();
    GcNativeRoots keepBox(boxed);
    *boxed = result;
    value.result = boxed;
    auto* call = ::new (lyraGcAllocTyped<ChildCall, offsetof(ChildCall, handle), offsetof(ChildCall, scope),
        offsetof(ChildCall, args), offsetof(ChildCall, cwd), offsetof(ChildCall, changes), offsetof(ChildCall, bytes),
        offsetof(ChildCall, result), offsetof(ChildCall, operation)>()) ChildCall(value);
    GcNativeRoots keepCall(call);
    return lyraTaskNative([](LyraNativeAsync* task, void* data) {
        auto* call = static_cast<ChildCall*>(data);
        lyraRuntime::gcWrite(call);
        call->operation = task;
        childLoop().post(ChildLoop::CommandKind::Start, call);
        return true;
    }, [](void* data) { childLoop().post(ChildLoop::CommandKind::Cancel, static_cast<ChildCall*>(data)); }, call, boxed);
}

int ChildPipe::open(Child& owner, uv_loop_t& loop) {
    auto status = uv_pipe_init(&loop, &pipe, 0);
    if (!status) {
        child = &owner;
        pipe.data = this;
        opened = true;
        ++owner.openHandles;
    }
    return status;
}

void ChildPipe::stopRead(int status) {
    uv_read_stop(stream());
    std::exchange(transferring, nullptr)->finish(status);
}

void ChildPipe::read(ChildCall& call) {
    if (ending || !opened) { call.finish(UV_EBADF); return; }
    if (transferring) { call.finish(UV_EBUSY); return; }
    if (!call.bytes->size) { call.finish(0); return; }
    if (endStatus) { call.finish(endStatus); return; }
    call.lease = new BufferLease(*call.bytes, true);
    if (!*call.lease) { call.finish(UV_EBUSY); return; }
    if (!unread.empty()) {
        auto count = std::min(call.bytes->size, unread.size() - unreadOffset);
        std::memcpy(call.lease->writableData(), unread.data() + unreadOffset, count);
        call.value().count = static_cast<std::int64_t>(count);
        if (call.finish(0, true)) {
            unreadOffset += count;
            if (unreadOffset == unread.size()) { unread.clear(); unreadOffset = 0; }
        }
        return;
    }
    transferring = &call;
    auto status = uv_read_start(stream(), [](uv_handle_t* handle, std::size_t, uv_buf_t* output) {
        auto& current = *static_cast<ChildPipe*>(handle->data)->transferring;
        *output = uv_buf_init(current.lease->writableData(), static_cast<unsigned>(std::min<std::size_t>(current.bytes->size, 65536)));
    }, [](uv_stream_t* stream, ssize_t count, const uv_buf_t* buffer) {
        if (!count) return;
        GcCallbackScope gc;
        auto& pipe = *static_cast<ChildPipe*>(stream->data);
        uv_read_stop(stream);
        auto& call = *std::exchange(pipe.transferring, nullptr);
        if (count < 0) {
#ifndef _WIN32
            // Linux PTY masters report EIO when the last slave endpoint closes.
            if (pipe.child->terminal && count == UV_EIO) count = UV_EOF;
#endif
            pipe.endStatus = static_cast<int>(count);
            call.finish(pipe.endStatus);
            return;
        }
        call.value().count = count;
        auto* task = std::exchange(call.operation, nullptr);
        // Keep the write lease until cancellation can no longer consume this chunk.
        auto release = [](void* data) { delete std::exchange(static_cast<ChildCall*>(data)->lease, nullptr); };
        if (!lyraNativeTryCompleteTransfer(task, call.result, release, &call)) {
            pipe.unread.assign(buffer->base, buffer->base + count);
            release(&call);
            lyraNativeComplete(task, call.result);
        }
    });
    if (status) { transferring = nullptr; call.finish(status); }
}

void ChildPipe::write(ChildCall& call) {
    if (ending || !opened) { call.finish(UV_EBADF); return; }
    if (transferring) { call.finish(UV_EBUSY); return; }
    if (!call.bytes->size) { call.finish(0); return; }
    call.lease = new BufferLease(*call.bytes, false);
    if (!*call.lease) { call.finish(UV_EBUSY); return; }
    auto count = static_cast<unsigned>(std::min<std::size_t>(call.bytes->size, 65536));
    auto buffer = uv_buf_init(const_cast<char*>(call.lease->data()), count);
    call.value().count = count;
    call.write.data = this;
    transferring = &call;
    auto status = uv_write(&call.write, stream(), &buffer, 1, [](uv_write_t* request, int status) {
        GcCallbackScope gc;
        auto& pipe = *static_cast<ChildPipe*>(request->data);
        auto& call = *std::exchange(pipe.transferring, nullptr);
        if (status) { call.value().count = 0; call.value().uncertain = true; }
        if (!call.finish(status, true) || status || pipe.ending) pipe.end();
    });
    if (status) {
        transferring = nullptr;
        call.value().count = 0;
        call.finish(status);
        end();
    }
}

void ChildPipe::end(ChildCall* waiter, bool drain) {
    if (!opened) { if (waiter) waiter->finish(0); return; }
    if (waiter) closeWaiters.push_back(waiter);
    ending = true;
    if (closing || (drain && transferring)) return;
    closing = true;
    if (transferring && transferring->kind == ChildOperation::Read) stopRead(UV_EBADF);
    uv_close(reinterpret_cast<uv_handle_t*>(&pipe), [](uv_handle_t* handle) {
        GcCallbackScope gc;
        auto& pipe = *static_cast<ChildPipe*>(handle->data);
        auto& owner = *pipe.child;
        pipe.opened = false;
        for (auto* waiter : pipe.closeWaiters) waiter->finish(0);
        pipe.closeWaiters.clear();
        --owner.openHandles;
        owner.finishClose();
    });
}

void Child::start(ChildCall& call) {
    terminal = call.terminal;
    LaunchOptions launch;
    auto status = launch.prepare(call.args, call.count, call.cwd, call.changes, call.changeCount, call.mode);
    if (terminal && (status == invalid || !lyraRuntime::validTerminalDimensions(call.columns, call.rows))) status = -3;
    if (status) {
        call.finish(status);
        owner.children.erase(this);
        release();
        return;
    }
    for (int index = 0; index < (terminal ? 2 : 3); ++index) {
        status = pipes[index].open(*this, owner.loop);
        if (status) break;
    }
    if (!status && (terminal || call.isolated)) {
        [[maybe_unused]] LaunchGuard launchGuard;
        auto* env = launch.env.empty() ? nullptr : launch.env.data();
        if (terminal) status = pty.start(group, pipes[0].pipe, pipes[1].pipe, launch.argv.data(), env, launch.cwd, call.columns, call.rows);
        else status = group.start({&pipes[0].pipe, &pipes[1].pipe, &pipes[2].pipe}, launch.argv.data(), env, launch.cwd);
        if (!status) {
            running = grouped = true;
            ++openHandles;
            owner.watchGroups();
        }
    } else if (!status) {
        uv_stdio_container_t streams[3]{};
        for (int index = 0; index < 3; ++index) {
            streams[index].flags = static_cast<uv_stdio_flags>(UV_CREATE_PIPE | (index == 0 ? UV_READABLE_PIPE : UV_WRITABLE_PIPE));
            streams[index].data.stream = pipes[index].stream();
        }
        uv_process_options_t options{};
        launch.apply(options);
        options.stdio = streams;
        options.stdio_count = 3;
        options.exit_cb = [](uv_process_t* process, std::int64_t code, int signal) {
            GcCallbackScope gc;
            auto& child = *static_cast<Child*>(process->data);
            child.exited(code, signal);
            uv_close(reinterpret_cast<uv_handle_t*>(process), [](uv_handle_t* handle) {
                GcCallbackScope gc;
                auto& child = *static_cast<Child*>(handle->data);
                --child.openHandles;
                child.finishClose();
            });
        };
        [[maybe_unused]] LaunchGuard launchGuard;
        status = uv_spawn(&owner.loop, &process, &options);
        process.data = this;
        running = uv_is_active(reinterpret_cast<uv_handle_t*>(&process)) != 0;
        if (running) ++openHandles;
        else if (process.type == UV_PROCESS && process.loop == &owner.loop) {
            ++openHandles;
            uv_close(reinterpret_cast<uv_handle_t*>(&process), [](uv_handle_t* handle) {
                GcCallbackScope gc;
                auto& child = *static_cast<Child*>(handle->data);
                --child.openHandles;
                child.finishClose();
            });
        }
    }
    if (status) { call.value().status = terminal ? terminalStatus(status) : -status; end(&call); return; }
    auto* handle = ::new (lyraGcAllocAtomic(sizeof(ChildHandle))) ChildHandle{this};
    GcNativeRoots keep(handle);
    ++references;
    lyraGcFinalizeUnordered(handle, [](void* data, void*) {
        auto* child = static_cast<ChildHandle*>(data)->child;
        child->owner.post(ChildLoop::CommandKind::Finalize, nullptr, child);
    });
    lyraRuntime::gcWrite(&call.value());
    call.value().handle = handle;
    call.value().pid = grouped ? group.pid() : process.pid;
    auto* cleanup = childTask({.kind = ChildOperation::Close, .handle = handle});
    GcNativeRoots keepCleanup(cleanup);
    if (lyraNativeTryComplete(call.operation, call.result, cleanup, call.scope)) call.operation = nullptr;
    else { call.value().status = UV_ECANCELED; end(&call); }
}

int Child::terminate(int signal) {
    if (grouped) return group.active() ? group.terminate(signal) : 0;
    return running ? uv_process_kill(&process, signal) : 0;
}

void Child::exited(std::int64_t status, std::int64_t terminationSignal) {
    running = false;
    code = status;
    signal = terminationSignal;
    pipes[0].end();
    for (auto* waiter : exitWaiters) wait(*waiter);
    exitWaiters.clear();
}

bool Child::pollGroup() {
    if (running && group.observe(code, signal, closeStatus)) exited(code, signal);
#ifdef _WIN32
    if (!running && !closing && pty.open()) {
        if (!group.empty(closeStatus)) return true;
        if (auto status = finishConsoleOutput()) {
            if (!closeStatus) closeStatus = status;
            end();
        }
    }
#endif
    if (closing && !running && group.close(closeStatus)) {
        grouped = false;
        --openHandles;
        finishClose();
        return false;
    }
    return running || closing;
}

int Child::resize(std::int64_t columns, std::int64_t rows) {
    if (closing) return -5;
    if (!lyraRuntime::validTerminalDimensions(columns, rows)) return -3;
    return terminalStatus(pty.resize(pipes[1].pipe, columns, rows));
}

#ifdef _WIN32
int Child::finishConsoleOutput() {
    auto status = uv_async_init(&owner.loop, &consoleClosed, [](uv_async_t* handle) {
        uv_close(reinterpret_cast<uv_handle_t*>(handle), [](uv_handle_t* handle) {
            GcCallbackScope gc;
            auto& child = *static_cast<Child*>(handle->data);
            --child.openHandles;
            child.finishClose();
        });
    });
    if (status) return status;
    consoleClosed.data = this;
    ++openHandles;
    status = pty.finishOutput(consoleClosed);
    if (status && uv_async_send(&consoleClosed) != 0) std::abort();
    return status;
}
#endif

void Child::wait(ChildCall& call) {
    if (running) { exitWaiters.push_back(&call); return; }
    call.value().code = code;
    call.value().signal = signal;
    call.finish(0);
}

void Child::end(ChildCall* waiter) {
    if (closed) { if (waiter) waiter->finish(closeStatus); return; }
    if (waiter) closeWaiters.push_back(waiter);
    if (closing) return;
    closing = true;
    auto status = terminate(SIGKILL);
    if (!closeStatus) closeStatus = status;
    if (closeStatus == UV_ESRCH) closeStatus = 0;
    if (grouped) owner.watchGroups();
    for (auto& pipe : pipes) pipe.end();
    finishClose();
}

void Child::finishClose() {
    if (!closing || openHandles) return;
    pty.close();
    closed = true;
    owner.children.erase(this);
    for (auto* waiter : closeWaiters) {
        auto status = waiter->kind == ChildOperation::Start ? waiter->value().status : closeStatus;
        waiter->finish(status);
    }
    closeWaiters.clear();
    release();
}

void ChildLoop::dispatch() {
    std::deque<Command> ready;
    bool stop;
    {
        std::lock_guard lock(mutex);
        ready.swap(commands);
        stop = stopping;
    }
    for (auto command : ready) {
        if (command.kind == CommandKind::Finalize) {
            command.child->end();
            command.child->release();
            continue;
        }
        auto& call = *static_cast<ChildCall*>(lyraGcRootGet(command.call));
        if (command.kind == CommandKind::Start) {
            if (lyraNativeCancelled(call.operation)) call.finish(UV_ECANCELED);
            else if (call.kind == ChildOperation::Start) {
                auto* child = new Child{*this};
                children.insert(child);
                child->start(call);
            } else {
                auto& child = *call.handle->child;
                switch (call.kind) {
                    case ChildOperation::Read: child.pipes[call.pipeIndex].read(call); break;
                    case ChildOperation::Write: child.pipes[0].write(call); break;
                    case ChildOperation::ClosePipe: child.pipes[call.pipeIndex].end(&call, call.pipeIndex == 0); break;
                    case ChildOperation::Wait: child.wait(call); break;
                    case ChildOperation::Terminate: call.finish(child.terminate(call.force ? SIGKILL : SIGTERM)); break;
                    case ChildOperation::Close: child.end(&call); break;
                    case ChildOperation::ResizeTerminal: call.finish(child.resize(call.columns, call.rows)); break;
                    case ChildOperation::Start: std::abort();
                }
            }
        } else if (call.operation && call.handle) {
            auto& child = *call.handle->child;
            if (call.kind == ChildOperation::Read) child.pipes[call.pipeIndex].stopRead(UV_ECANCELED);
            if (call.kind == ChildOperation::Write) child.pipes[0].end();
            if (call.kind == ChildOperation::Wait) {
                std::erase(child.exitWaiters, &call);
                call.finish(UV_ECANCELED);
            }
        }
        lyraGcRootDrop(command.call);
    }
    if (stop) {
        closingLoop = true;
        auto active = children;
        for (auto* child : active) child->end();
        if (!uv_is_active(reinterpret_cast<uv_handle_t*>(&groupTimer))) close(groupTimer);
        uv_close(reinterpret_cast<uv_handle_t*>(&inbox), nullptr);
    }
}

}

extern "C" LyraTask* lyraChildStart(const void* const* args, std::int64_t count, const void* cwd,
                                    const void* const* changes, std::int64_t changeCount, std::int64_t mode, LyraTask* scope,
                                    std::uint8_t isolated) {
    return childTask({.kind = ChildOperation::Start, .scope = scope, .args = args, .cwd = cwd, .changes = changes,
        .count = count, .changeCount = changeCount, .mode = mode, .isolated = isolated != 0});
}

extern "C" LyraTask* lyraPtyStart(const void* const* args, std::int64_t count, const void* cwd,
                                  const void* const* changes, std::int64_t changeCount, std::int64_t mode,
                                  std::int64_t columns, std::int64_t rows, LyraTask* scope) {
    return childTask({.kind = ChildOperation::Start, .scope = scope, .args = args, .cwd = cwd, .changes = changes,
        .count = count, .changeCount = changeCount, .mode = mode, .columns = columns, .rows = rows, .terminal = true});
}

extern "C" LyraTask* lyraPtyResize(ChildHandle* child, std::int64_t columns, std::int64_t rows) {
    return childTask({.kind = ChildOperation::ResizeTerminal, .handle = child, .columns = columns, .rows = rows});
}

extern "C" LyraTask* lyraChildTransfer(ChildHandle* child, const LyraByteSlice* bytes, std::int64_t pipe) {
    return childTask({.kind = pipe == 0 ? ChildOperation::Write : ChildOperation::Read, .handle = child, .bytes = bytes,
        .pipeIndex = static_cast<int>(pipe)});
}

extern "C" LyraTask* lyraChildControl(ChildHandle* child, std::int64_t action, std::int64_t pipe, std::uint8_t force) {
    ChildOperation kind;
    switch (action) {
        case 0: kind = ChildOperation::Wait; break;
        case 1: kind = ChildOperation::ClosePipe; break;
        case 2: kind = ChildOperation::Terminate; break;
        default: kind = ChildOperation::Close;
    }
    return childTask({.kind = kind, .handle = child, .pipeIndex = static_cast<int>(pipe), .force = force != 0});
}

extern "C" ChildHandle* lyraChildHandle(const ChildResult* result) { return result->handle; }
extern "C" std::int64_t lyraChildPid(const ChildResult* result) { return result->pid; }
extern "C" std::int64_t lyraChildStatus(const ChildResult* result) { return result->status; }
extern "C" std::int64_t lyraChildCount(const ChildResult* result) { return result->count; }
extern "C" std::int64_t lyraChildExitCode(const ChildResult* result) { return result->code; }
extern "C" std::int64_t lyraChildExitSignal(const ChildResult* result) { return result->signal; }
extern "C" std::uint8_t lyraChildUncertain(const ChildResult* result) { return result->uncertain; }

extern "C" std::int64_t lyraChildIoStatus(const ChildResult* result) {
    switch (result->status) {
        case 0: return 0;
        case UV_EOF: return 1;
        case UV_EBADF: return 2;
        case UV_EBUSY: return 3;
        default: return 4;
    }
}
