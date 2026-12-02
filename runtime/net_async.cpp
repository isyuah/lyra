#include "byte_buffer.h"
#include "managed.h"
#include "native_async.h"
#include "net.h"
#include "sigpipe.h"
#include "strings.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace {

using lyraRuntime::BufferLease;
using lyraRuntime::GcBlocking;
using lyraRuntime::GcCallbackScope;
using lyraRuntime::GcNativeRoots;

struct Address {
    sockaddr_storage storage{};
    const sockaddr* raw() const { return reinterpret_cast<const sockaddr*>(&storage); }
    sockaddr* raw() { return reinterpret_cast<sockaddr*>(&storage); }
    bool v6() const { return storage.ss_family == AF_INET6; }
    unsigned port() const {
        return ntohs(v6() ? reinterpret_cast<const sockaddr_in6*>(&storage)->sin6_port
                          : reinterpret_cast<const sockaddr_in*>(&storage)->sin_port);
    }
    unsigned scope() const { return v6() ? reinterpret_cast<const sockaddr_in6*>(&storage)->sin6_scope_id : 0; }
    std::span<uint8_t> octets() {
        if (v6()) return {reinterpret_cast<uint8_t*>(&reinterpret_cast<sockaddr_in6*>(&storage)->sin6_addr), 16};
        return {reinterpret_cast<uint8_t*>(&reinterpret_cast<sockaddr_in*>(&storage)->sin_addr), 4};
    }

    static Address copy(const sockaddr* address) {
        Address result;
        std::memcpy(&result.storage, address, address->sa_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in));
        return result;
    }
};

std::string_view text(const void* value) { return {lyraStringBytes(value), lyraStringLength(value)}; }

bool parse(const void* host, int64_t port, int64_t scope, Address& address) {
    auto spelling = text(host);
    if (spelling.empty() || spelling.find('\0') != spelling.npos || spelling.find('%') != spelling.npos ||
        port < 0 || port > UINT16_MAX || scope < 0 || scope > UINT32_MAX) return false;
    std::string name{spelling};
    sockaddr_in v4;
    if (uv_ip4_addr(name.c_str(), static_cast<int>(port), &v4) == 0) {
        if (scope) return false;
        address = Address::copy(reinterpret_cast<const sockaddr*>(&v4));
        return true;
    }
    sockaddr_in6 v6;
    if (uv_ip6_addr(name.c_str(), static_cast<int>(port), &v6) != 0) return false;
    v6.sin6_scope_id = static_cast<uint32_t>(scope);
    address = Address::copy(reinterpret_cast<const sockaddr*>(&v6));
    return true;
}

const void* hostText(const Address& address) {
    char host[INET6_ADDRSTRLEN];
    if (uv_ip_name(address.raw(), host, sizeof(host))) std::abort();
    return lyraStringFromBytes(host, std::strlen(host));
}

struct Resolution { Address* addresses; std::size_t count; int status; };
struct InterfaceAddress {
    const void* name;
    Address ip;
    uint8_t prefix;
    bool internal;
};
struct Interfaces { InterfaceAddress* entries; std::size_t count; int status; };
struct DialCandidates { Address* entries; std::size_t count; };
struct SocketOpenOptions { bool dualStack, reuseAddress; DialCandidates* candidates; int64_t fallbackDelay; };
struct ResolveOperation {
    const void* host;
    int64_t port;
    LyraNativeAsync* task{};
    uv_getaddrinfo_t request{};

    void start(uv_loop_t& loop);
    void finish(int status, addrinfo* entries = nullptr);
};
struct Socket;
struct Reactor;
struct Operation;
struct DialRace;
struct Endpoint { Socket* socket; Address local, peer; };

struct Result {
    Endpoint* endpoint{};
    Address address{};
    int status{};
    std::size_t count{};
    bool truncated{}, uncertain{};
};

enum class Kind : int64_t { Dial, Listen, BindUdp, Accept, Read, Write, Shutdown, Close, Receive, Send, Option, DialLocal, ListenLocal };
enum class Option : int64_t { NoDelay, KeepAlive, Broadcast, MulticastLoop, MulticastTtl, Join, Leave, MulticastInterface };

struct Operation {
    Endpoint* endpoint{};
    const LyraByteSlice* bytes{};
    const void* localName{};
    LyraNativeAsync* task{};
    Result** boxed{};
    Socket* socket{};
    LyraTask* cleanupOwner{};
    DialCandidates* candidates{};
    DialRace* race{};
    Address address{};
    Kind kind;
    int status{}, backlog{};
    bool scoped{}, dualStack{}, reuseAddress{};
    Option option{};
    int64_t optionValue{};
    int64_t fallbackDelay{};
    std::array<char, INET6_ADDRSTRLEN + 12> optionGroup{}, optionInterface{};
    BufferLease* lease{};
    char scratch{};
    uv_connect_t connect{};
    uv_write_t write{};
    uv_shutdown_t shutdown{};
    uv_udp_send_t send{};

    Result& result() const { return **boxed; }
    void finish(int status);
    void release() { delete std::exchange(lease, nullptr); }
};

struct Socket {
    Reactor& reactor;
    Kind kind;
    uv_tcp_t tcp{};
    uv_udp_t udp{};
    uv_pipe_t pipe{};
#ifdef _WIN32
    uv_async_t pipeReady{};
    std::wstring pipeName;
    HANDLE pendingPipe{INVALID_HANDLE_VALUE}, pipeEvent{}, pipeWait{};
    OVERLAPPED pipeConnect{};
    bool pendingConnect{};
    int armPipe(bool first);
    int takePipe(Socket& client);
    void clearPipeWait();
    void closePipeListener();
#else
    std::string socketName;
    dev_t socketDevice{};
    ino_t socketInode{};
    void unlinkSocketName();
#endif
    unsigned references{1};
    bool closing{}, closed{}, readEnd{}, writeEnd{}, acceptReady{};
    int acceptError{};
    Operation* read{};
    Operation* write{};
    std::deque<Operation*> accepts;
    Operation* shutting{};
    std::vector<Operation*> closingOperations;
    void (*onClosed)(void*){};
    void* closeData{};

    bool local() const { return kind == Kind::DialLocal || kind == Kind::ListenLocal; }
    uv_handle_t* handle() {
        if (kind == Kind::BindUdp) return reinterpret_cast<uv_handle_t*>(&udp);
#ifdef _WIN32
        if (kind == Kind::ListenLocal) return reinterpret_cast<uv_handle_t*>(&pipeReady);
#endif
        return reinterpret_cast<uv_handle_t*>(stream());
    }
    uv_stream_t* stream() { return local() ? reinterpret_cast<uv_stream_t*>(&pipe) : reinterpret_cast<uv_stream_t*>(&tcp); }
    void release() { if (--references == 0) delete this; }
    void close(Operation* waiter = nullptr);
    void deliverAccept();
};

struct Reactor {
    enum class CommandKind { Start, Cancel, Resolve, CancelResolve, Finalize };
    struct Command { CommandKind kind; LyraGcRoot* operation; Socket* socket; };
    uv_loop_t loop{};
    uv_async_t inbox{};
    uv_thread_t thread{};
    std::mutex mutex;
    std::deque<Command> commands;
    std::set<Socket*> handles;
    std::set<DialRace*> races;
    bool stopping{};

    Reactor() {
        if (uv_loop_init(&loop) || uv_async_init(&loop, &inbox, [](uv_async_t* inbox) {
                GcCallbackScope gc;
                static_cast<Reactor*>(inbox->data)->dispatch();
            })) std::abort();
        inbox.data = this;
        if (uv_thread_create(&thread, [](void* data) {
                auto& reactor = *static_cast<Reactor*>(data);
                auto registration = lyraGcEnterWorker();
                [[maybe_unused]] lyraRuntime::SuppressSigpipe signals;
                { GcBlocking gc; uv_run(&reactor.loop, UV_RUN_DEFAULT); }
                lyraGcLeaveWorker(registration);
            }, this)) std::abort();
    }

    void push(Command command) {
        std::lock_guard lock(mutex);
        if (stopping) return;
        commands.push_back(command);
        if (uv_async_send(&inbox)) std::abort();
    }

    void dispatch();
    void start(Operation& operation);
    void cancel(Operation& operation);
    void stop() {
        {
            std::lock_guard lock(mutex);
            stopping = true;
            if (uv_async_send(&inbox)) std::abort();
        }
        { GcBlocking gc; if (uv_thread_join(&thread)) std::abort(); }
        if (uv_loop_close(&loop)) std::abort();
    }
};

Reactor& reactor() {
    // GC finalizers can run during process shutdown. Keep the dispatcher
    // storage alive after its loop has been stopped.
    static auto* instance = new Reactor;
    static const auto registered = std::atexit([] { reactor().stop(); });
    if (registered) std::abort();
    return *instance;
}

void Operation::finish(int status) {
    release();
    result().status = status;
    lyraNativeComplete(std::exchange(task, nullptr), boxed);
}

void Socket::close(Operation* waiter) {
    if (closed) { if (waiter) waiter->finish(waiter->status); return; }
    if (waiter) closingOperations.push_back(waiter);
    if (closing) return;
    closing = true;
    if (auto* reader = std::exchange(read, nullptr)) {
        // The reactor runs stop and the data callbacks on the same thread.
        // libuv's Windows overlapped read only waits for readiness with a
        // private zero-length buffer. Its data read uses our lease synchronously.
        if (kind == Kind::BindUdp) uv_udp_recv_stop(&udp);
        else uv_read_stop(stream());
        reader->finish(UV_EBADF);
    }
    for (auto* waiter : accepts) waiter->finish(UV_EBADF);
    accepts.clear();
#ifdef _WIN32
    if (kind == Kind::ListenLocal) closePipeListener();
#else
    unlinkSocketName();
#endif
    uv_close(handle(), [](uv_handle_t* handle) {
        GcCallbackScope gc;
        auto* socket = static_cast<Socket*>(handle->data);
        socket->closed = true;
        socket->reactor.handles.erase(socket);
        for (auto* waiter : socket->closingOperations) waiter->finish(waiter->status);
        socket->closingOperations.clear();
        if (socket->onClosed) socket->onClosed(socket->closeData);
        socket->release();
    });
}

Socket* openSocket(Reactor& reactor, Kind kind, int& status) {
    auto socket = std::unique_ptr<Socket>(new Socket{reactor, kind});
    if (kind == Kind::BindUdp) status = uv_udp_init(&reactor.loop, &socket->udp);
#ifdef _WIN32
    else if (kind == Kind::ListenLocal) {
        status = uv_async_init(&reactor.loop, &socket->pipeReady, [](uv_async_t* signal) {
            GcCallbackScope gc;
            auto& listener = *static_cast<Socket*>(signal->data);
            if (!listener.closing) {
                listener.acceptReady = true;
                listener.deliverAccept();
            }
        });
    }
#endif
    else if (socket->local()) status = uv_pipe_init(&reactor.loop, &socket->pipe, 0);
    else status = uv_tcp_init(&reactor.loop, &socket->tcp);
    if (status) return nullptr;
    socket->handle()->data = socket.get();
    reactor.handles.insert(socket.get());
    return socket.release();
}

void failOpen(Socket& socket, Operation& operation, int status) {
    operation.status = status;
    socket.close(&operation);
}

LyraTask* task(Kind kind, Endpoint* endpoint, const LyraByteSlice* bytes, const void* host, int64_t port, int64_t scope, int64_t backlog,
    bool scoped = false, LyraTask* cleanupOwner = nullptr, bool dualStack = false, bool reuseAddress = false,
    Option option = {}, int64_t optionValue = 0, const void* group = nullptr, const void* interface = nullptr,
    DialCandidates* candidates = nullptr, int64_t fallbackDelay = 250, const void* localName = nullptr, int localStatus = 0);

void publishSocket(Socket& socket, Operation& operation) {
    Address local, peer;
    if (!socket.local()) {
        int length = sizeof(local.storage);
        auto status = socket.kind == Kind::BindUdp ? uv_udp_getsockname(&socket.udp, local.raw(), &length)
                                                   : uv_tcp_getsockname(&socket.tcp, local.raw(), &length);
        if (!status && socket.kind == Kind::Dial) {
            length = sizeof(peer.storage);
            status = uv_tcp_getpeername(&socket.tcp, peer.raw(), &length);
        }
        if (status) { failOpen(socket, operation, status); return; }
    }
    auto* endpoint = ::new (lyraGcAllocAtomic(sizeof(Endpoint))) Endpoint{&socket, local, peer};
    GcNativeRoots roots(endpoint);
    ++socket.references;
    lyraGcFinalizeUnordered(endpoint, [](void* object, void*) {
        auto* native = static_cast<Endpoint*>(object)->socket;
        native->reactor.push({Reactor::CommandKind::Finalize, nullptr, native});
    });
    lyraRuntime::gcWrite(&operation.result());
    operation.result().endpoint = endpoint;
    auto* cleanup = operation.scoped ? task(Kind::Close, endpoint, nullptr, nullptr, 0, 0, 0) : nullptr;
    GcNativeRoots keep(cleanup);
    auto* task = std::exchange(operation.task, nullptr);
    if (!lyraNativeTryComplete(task, operation.boxed, cleanup, operation.cleanupOwner)) {
        operation.task = task;
        failOpen(socket, operation, UV_ECANCELED);
    }
}

struct DialAttempt { Socket* socket{}; DialRace* race{}; uv_connect_t request{}; };

struct DialRace {
    Reactor& reactor;
    Operation& operation;
    std::vector<DialAttempt> attempts;
    LyraGcRoot* root;
    uv_timer_t timer{};
    Socket* winner{};
    std::size_t next{}, pending{};
    int status{UV_ECONNREFUSED};
    bool stopping{}, timerClosed{};

    DialRace(Reactor& reactor, Operation& operation)
        : reactor(reactor), operation(operation), attempts(operation.candidates->count), root(lyraGcRootCreate(&operation)) {}

    ~DialRace() { lyraGcRootDrop(root); }

    void start() {
        if (auto error = uv_timer_init(&reactor.loop, &timer)) { operation.finish(error); delete this; return; }
        reactor.races.insert(this);
        operation.race = this;
        timer.data = this;
        startNext();
    }

    void startNext() {
        uv_timer_stop(&timer);
        while (next < attempts.size()) {
            const auto index = next++;
            auto& attempt = attempts[index];
            int error;
            attempt.socket = openSocket(reactor, Kind::Dial, error);
            if (!attempt.socket) { status = error; continue; }
            ++pending;
            attempt.race = this;
            attempt.request.data = &attempt;
            attempt.socket->closeData = &attempt;
            attempt.socket->onClosed = [](void* arg) {
                auto& attempt = *static_cast<DialAttempt*>(arg);
                auto& race = *attempt.race;
                attempt.socket = nullptr;
                --race.pending;
                if (!race.stopping && race.next == race.attempts.size() && !race.pending) race.stop();
                else race.complete();
            };
            error = uv_tcp_connect(&attempt.request, &attempt.socket->tcp, operation.candidates->entries[index].raw(),
                [](uv_connect_t* request, int status) {
                    GcCallbackScope gc;
                    auto& attempt = *static_cast<DialAttempt*>(request->data);
                    auto& race = *attempt.race;
                    if (race.stopping) return;
                    if (status) {
                        race.status = status;
                        attempt.socket->close();
                        race.startNext();
                        return;
                    }
                    race.winner = std::exchange(attempt.socket, nullptr);
                    race.winner->onClosed = nullptr;
                    --race.pending;
                    race.stop();
                });
            if (error) { status = error; attempt.socket->close(); continue; }
            if (next < attempts.size() && uv_timer_start(&timer, [](uv_timer_t* handle) {
                    GcCallbackScope gc;
                    static_cast<DialRace*>(handle->data)->startNext();
                }, static_cast<uint64_t>(operation.fallbackDelay), 0)) std::abort();
            return;
        }
        if (!pending) stop();
    }

    void cancel() {
        status = UV_ECANCELED;
        // A winner retained while other candidates close is still owned by the race.
        if (auto* socket = std::exchange(winner, nullptr)) {
            ++pending;
            socket->closeData = this;
            socket->onClosed = [](void* data) {
                auto& race = *static_cast<DialRace*>(data);
                --race.pending;
                race.complete();
            };
            socket->close();
        }
        stop();
    }

    void stop() {
        if (stopping) return;
        stopping = true;
        for (auto& attempt : attempts) if (attempt.socket) attempt.socket->close();
        uv_close(reinterpret_cast<uv_handle_t*>(&timer), [](uv_handle_t* handle) {
            GcCallbackScope gc;
            auto& race = *static_cast<DialRace*>(handle->data);
            race.timerClosed = true;
            race.complete();
        });
    }

    void complete() {
        if (!timerClosed || pending) return;
        operation.race = nullptr;
        reactor.races.erase(this);
        if (winner) { operation.socket = winner; publishSocket(*winner, operation); }
        else operation.finish(status);
        delete this;
    }
};

void Socket::deliverAccept() {
    if (closing || accepts.empty() || (!acceptError && !acceptReady)) return;
    auto* operation = accepts.front();
    accepts.pop_front();
    if (acceptError) { operation->finish(std::exchange(acceptError, 0)); return; }
    acceptReady = false;
    int status;
    auto* client = openSocket(reactor, local() ? Kind::DialLocal : Kind::Dial, status);
    if (!client) { operation->finish(status); return; }
#ifdef _WIN32
    if (local()) status = takePipe(*client);
    else
#endif
    status = uv_accept(stream(), client->stream());
    if (status) { failOpen(*client, *operation, status); return; }
    publishSocket(*client, *operation);
}

void allocRead(uv_handle_t* handle, size_t, uv_buf_t* buffer) {
    auto* socket = static_cast<Socket*>(handle->data);
    auto& operation = *socket->read;
    auto count = std::min<std::size_t>(operation.bytes->size, 65536);
    *buffer = count ? uv_buf_init(operation.lease->writableData(), static_cast<unsigned int>(count))
                    : uv_buf_init(&operation.scratch, 1);
}

void deliverRead(Socket& socket, int status) {
    auto* operation = std::exchange(socket.read, nullptr);
    operation->release();
    operation->result().status = status;
    auto* task = std::exchange(operation->task, nullptr);
    if (lyraNativeTryComplete(task, operation->boxed)) {
        if (socket.kind != Kind::BindUdp && status && status != UV_EOF) socket.close();
        return;
    }
    // A successful read can consume bytes before cancellation wins delivery.
    // Keep a cancelled byte stream from exposing a gap to the next reader.
    if (socket.kind != Kind::BindUdp && operation->result().count) socket.close();
    lyraNativeComplete(task, operation->boxed);
}

void onRead(uv_stream_t* handle, ssize_t count, const uv_buf_t*) {
    if (count == 0) return;
    GcCallbackScope gc;
    auto& socket = *static_cast<Socket*>(handle->data);
    uv_read_stop(handle);
    if (count == UV_EOF) socket.readEnd = true;
    if (count > 0) socket.read->result().count = static_cast<std::size_t>(count);
    deliverRead(socket, count < 0 ? static_cast<int>(count) : 0);
}

void onDatagram(uv_udp_t* handle, ssize_t count, const uv_buf_t*, const sockaddr* source, unsigned flags) {
    if (count == 0 && !source) return;
    GcCallbackScope gc;
    auto& socket = *static_cast<Socket*>(handle->data);
    uv_udp_recv_stop(handle);
    if (source) {
        socket.read->result().address = Address::copy(source);
        auto capacity = socket.read->bytes->size;
        socket.read->result().count = std::min<std::size_t>(count, capacity);
        socket.read->result().truncated = (flags & UV_UDP_PARTIAL) || static_cast<std::size_t>(count) > capacity;
    }
    deliverRead(socket, count < 0 ? static_cast<int>(count) : 0);
}

void onConnection(uv_stream_t* handle, int status) {
    GcCallbackScope gc;
    auto& socket = *static_cast<Socket*>(handle->data);
    if (status) socket.acceptError = status;
    else socket.acceptReady = true;
    socket.deliverAccept();
}

#ifdef _WIN32
std::wstring localPipeName(std::string_view name) {
    auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), nullptr, 0);
    std::wstring path = LR"(\\.\pipe\)";
    if (length <= 0 || path.size() + length > 256) return {};
    auto prefix = path.size();
    path.resize(prefix + length);
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), path.data() + prefix, length)) return {};
    return path;
}

int openPipeStream(Socket& socket, HANDLE handle) {
    auto fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDWR | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) { CloseHandle(handle); return UV_EMFILE; }
    auto status = uv_pipe_open(&socket.pipe, fd);
    if (status) _close(fd);
    else if (fd <= 2) _close(fd); // libuv duplicates standard descriptors.
    return status;
}

void CALLBACK signalPipeReady(void* data, BOOLEAN) {
    auto* socket = static_cast<Socket*>(data);
    uv_async_send(&socket->pipeReady);
}

int Socket::armPipe(bool first) {
    pendingPipe = CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
        (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0), PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES, 65536, 65536, 0, nullptr);
    if (pendingPipe == INVALID_HANDLE_VALUE) {
        auto status = GetLastError();
        return first && status == ERROR_ACCESS_DENIED ? UV_EADDRINUSE : uv_translate_sys_error(status);
    }
    ResetEvent(pipeEvent);
    pipeConnect = {};
    pipeConnect.hEvent = pipeEvent;
    if (ConnectNamedPipe(pendingPipe, &pipeConnect)) return uv_async_send(&pipeReady);
    auto status = GetLastError();
    if (status == ERROR_PIPE_CONNECTED) return uv_async_send(&pipeReady);
    if (status != ERROR_IO_PENDING) return uv_translate_sys_error(status);
    pendingConnect = true;
    if (!RegisterWaitForSingleObject(&pipeWait, pipeEvent, signalPipeReady, this, INFINITE, WT_EXECUTEONLYONCE))
        return uv_translate_sys_error(GetLastError());
    return 0;
}

void Socket::clearPipeWait() {
    if (pipeWait) {
        GcBlocking blocked;
        UnregisterWaitEx(std::exchange(pipeWait, nullptr), INVALID_HANDLE_VALUE);
    }
}

int Socket::takePipe(Socket& client) {
    clearPipeWait();
    int status = 0;
    if (std::exchange(pendingConnect, false)) {
        DWORD transferred;
        if (!GetOverlappedResult(pendingPipe, &pipeConnect, &transferred, FALSE)) status = uv_translate_sys_error(GetLastError());
    }
    auto handle = std::exchange(pendingPipe, INVALID_HANDLE_VALUE);
    // Keep an instance open across re-arming so another server cannot take its name.
    auto next = armPipe(false);
    if (next) close();
    if (status) { CloseHandle(handle); return status; }
    return openPipeStream(client, handle);
}

void Socket::closePipeListener() {
    clearPipeWait();
    if (pendingPipe != INVALID_HANDLE_VALUE) {
        if (std::exchange(pendingConnect, false)) {
            GcBlocking blocked;
            CancelIoEx(pendingPipe, &pipeConnect);
            DWORD transferred;
            GetOverlappedResult(pendingPipe, &pipeConnect, &transferred, TRUE);
        }
        CloseHandle(std::exchange(pendingPipe, INVALID_HANDLE_VALUE));
    }
    if (pipeEvent) CloseHandle(std::exchange(pipeEvent, nullptr));
}

int openLocal(Socket& socket, Operation& operation) {
    auto name = localPipeName(text(operation.localName));
    if (name.empty()) return UV_EINVAL;
    if (operation.kind == Kind::ListenLocal) {
        socket.pipeName = std::move(name);
        socket.pipeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!socket.pipeEvent) return uv_translate_sys_error(GetLastError());
        return socket.armPipe(true);
    }
    auto handle = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        auto status = GetLastError();
        return status == ERROR_PIPE_BUSY ? UV_EBUSY : uv_translate_sys_error(status);
    }
    return openPipeStream(socket, handle);
}
#else
void Socket::unlinkSocketName() {
    if (socketName.empty()) return;
    struct stat info;
    if (lstat(socketName.c_str(), &info) == 0 && S_ISSOCK(info.st_mode) &&
        info.st_dev == socketDevice && info.st_ino == socketInode) unlink(socketName.c_str());
    socketName.clear();
}

int bindLocal(Socket& socket, const std::string& name, int backlog) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, name.c_str(), name.size() + 1);
    auto fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return uv_translate_sys_error(errno);
    if (bind(fd, reinterpret_cast<sockaddr*>(&address), offsetof(sockaddr_un, sun_path) + name.size() + 1) != 0) {
        auto status = uv_translate_sys_error(errno);
        ::close(fd);
        return status;
    }
    struct stat info;
    if (lstat(name.c_str(), &info) != 0 || !S_ISSOCK(info.st_mode)) {
        ::close(fd);
        return UV_EINVAL;
    }
    socket.socketName = name;
    socket.socketDevice = info.st_dev;
    socket.socketInode = info.st_ino;
    auto status = uv_pipe_open(&socket.pipe, fd);
    if (status) { ::close(fd); return status; }
    return uv_listen(socket.stream(), backlog, onConnection);
}

void connectLocal(Socket& socket, Operation& operation) {
    auto name = std::string(text(operation.localName));
    operation.connect.data = &operation;
    uv_pipe_connect(&operation.connect, &socket.pipe, name.c_str(), [](uv_connect_t* request, int status) {
        GcCallbackScope gc;
        auto& operation = *static_cast<Operation*>(request->data);
        if (status) failOpen(*operation.socket, operation, status);
        else publishSocket(*operation.socket, operation);
    });
}
#endif

void startOpen(Reactor& reactor, Operation& operation) {
    if (operation.candidates) { (new DialRace(reactor, operation))->start(); return; }
    int status;
    auto* socket = openSocket(reactor, operation.kind, status);
    if (!socket) { operation.finish(status); return; }
    operation.socket = socket;
    if (socket->local()) {
#ifdef _WIN32
        status = openLocal(*socket, operation);
#else
        if (operation.kind == Kind::DialLocal) { connectLocal(*socket, operation); return; }
        status = bindLocal(*socket, std::string(text(operation.localName)), operation.backlog);
#endif
        if (status) failOpen(*socket, operation, status);
        else publishSocket(*socket, operation);
        return;
    }
    auto& address = operation.address;
    if (operation.kind == Kind::Dial) {
        operation.connect.data = &operation;
        status = uv_tcp_connect(&operation.connect, &socket->tcp, address.raw(), [](uv_connect_t* request, int status) {
            GcCallbackScope gc;
            auto& operation = *static_cast<Operation*>(request->data);
            auto& socket = *operation.socket;
            if (status) failOpen(socket, operation, status);
            else publishSocket(socket, operation);
        });
        if (status) failOpen(*socket, operation, status);
        return;
    }
    const auto ipv6Only = address.v6() && !operation.dualStack;
    if (operation.kind == Kind::Listen) {
        status = uv_tcp_bind(&socket->tcp, address.raw(), ipv6Only ? UV_TCP_IPV6ONLY : 0);
        if (!status) status = uv_listen(socket->stream(), operation.backlog, onConnection);
    } else {
        unsigned flags = (ipv6Only ? UV_UDP_IPV6ONLY : 0) | (operation.reuseAddress ? UV_UDP_REUSEADDR : 0);
        status = uv_udp_bind(&socket->udp, address.raw(), flags);
    }
    if (status) failOpen(*socket, operation, status);
    else publishSocket(*socket, operation);
}

void startRead(Socket& socket, Operation& operation) {
    if (socket.read) { operation.finish(UV_EBUSY); return; }
    if (operation.kind == Kind::Read && socket.readEnd) { operation.finish(UV_EOF); return; }
    operation.lease = new BufferLease(*operation.bytes, true);
    if (!*operation.lease) { operation.finish(UV_EBUSY); return; }
    socket.read = &operation;
    auto status = operation.kind == Kind::Receive ? uv_udp_recv_start(&socket.udp, allocRead, onDatagram)
                                                 : uv_read_start(socket.stream(), allocRead, onRead);
    if (status) { socket.read = nullptr; operation.finish(status); }
}

void deliverWrite(Socket& socket, int status) {
    auto* operation = std::exchange(socket.write, nullptr);
    if (!status) operation->result().count = operation->kind == Kind::Send ? operation->bytes->size
        : std::min<std::size_t>(operation->bytes->size, 65536);
    operation->result().status = status;
    operation->result().uncertain = status && operation->kind == Kind::Write;
    operation->release();
    auto* task = std::exchange(operation->task, nullptr);
    if (lyraNativeTryComplete(task, operation->boxed)) {
        if (status && socket.kind != Kind::BindUdp) socket.close();
        return;
    }
    if (socket.kind != Kind::BindUdp) socket.close();
    lyraNativeComplete(task, operation->boxed);
}

void startWrite(Socket& socket, Operation& operation) {
    if (socket.write) { operation.finish(UV_EBUSY); return; }
    if (socket.writeEnd) { operation.finish(UV_EPIPE); return; }
    operation.lease = new BufferLease(*operation.bytes, false);
    if (!*operation.lease) { operation.finish(UV_EBUSY); return; }
    socket.write = &operation;
    auto* data = const_cast<char*>(operation.lease->data());
    const auto count = static_cast<unsigned int>(operation.kind == Kind::Send ? operation.bytes->size
        : std::min<std::size_t>(operation.bytes->size, 65536));
    auto buffer = uv_buf_init(data, count);
    int status;
    if (operation.kind == Kind::Send) {
        operation.send.data = &socket;
        status = uv_udp_send(&operation.send, &socket.udp, &buffer, 1, operation.address.raw(), [](uv_udp_send_t* request, int status) {
            GcCallbackScope gc;
            deliverWrite(*static_cast<Socket*>(request->data), status);
        });
    } else {
        operation.write.data = &socket;
        status = uv_write(&operation.write, socket.stream(), &buffer, 1, [](uv_write_t* request, int status) {
            GcCallbackScope gc;
            deliverWrite(*static_cast<Socket*>(request->data), status);
        });
    }
    if (status) { socket.write = nullptr; operation.finish(status); }
}

int setOption(Socket& socket, const Operation& operation) {
    const auto value = operation.optionValue;
    switch (operation.option) {
        case Option::NoDelay: return uv_tcp_nodelay(&socket.tcp, value != 0);
        case Option::KeepAlive: return uv_tcp_keepalive(&socket.tcp, value != 0, static_cast<unsigned int>(value));
        case Option::Broadcast: return uv_udp_set_broadcast(&socket.udp, value != 0);
        case Option::MulticastLoop: return uv_udp_set_multicast_loop(&socket.udp, value != 0);
        case Option::MulticastTtl: return uv_udp_set_multicast_ttl(&socket.udp, static_cast<int>(value));
        case Option::Join: case Option::Leave: case Option::MulticastInterface: {
            const auto group = operation.optionGroup.data();
            const auto local = operation.optionInterface.front() ? operation.optionInterface.data() : nullptr;
            auto* selected = local;
#ifndef _WIN32
            std::string qualified;
            if (local) {
                const std::string_view address(local);
                if (auto scope = address.find('%'); scope != address.npos) {
                    unsigned int index;
                    auto [end, error] = std::from_chars(address.data() + scope + 1, address.data() + address.size(), index);
                    if (error != std::errc{} || end != address.data() + address.size()) return UV_EINVAL;
                    char name[UV_IF_NAMESIZE];
                    std::size_t capacity = sizeof(name);
                    if (auto status = uv_if_indextoname(index, name, &capacity)) return status;
                    qualified.assign(address.substr(0, scope + 1));
                    qualified.append(name, capacity);
                    selected = qualified.c_str();
                }
            }
#endif
            if (operation.option == Option::MulticastInterface) return uv_udp_set_multicast_interface(&socket.udp, selected);
            return uv_udp_set_membership(&socket.udp, group, selected, operation.option == Option::Join ? UV_JOIN_GROUP : UV_LEAVE_GROUP);
        }
    }
    std::abort();
}

void Reactor::start(Operation& operation) {
    if (operation.status) { operation.finish(operation.status); return; }
    if (!operation.endpoint) { startOpen(*this, operation); return; }
    auto& socket = *operation.endpoint->socket;
    operation.socket = &socket;
    if (operation.kind == Kind::Close) { socket.close(&operation); return; }
    if (socket.closing) { operation.finish(UV_EBADF); return; }
    if (operation.kind == Kind::Option) {
        operation.finish(setOption(socket, operation));
    } else if (operation.kind == Kind::Accept) {
        socket.accepts.push_back(&operation);
        socket.deliverAccept();
    } else if (operation.kind == Kind::Read || operation.kind == Kind::Receive) {
        if (operation.kind == Kind::Read && !operation.bytes->size) { operation.finish(0); return; }
        startRead(socket, operation);
    } else if (operation.kind == Kind::Write || operation.kind == Kind::Send) {
        if (operation.kind == Kind::Write && !operation.bytes->size) { operation.finish(0); return; }
        startWrite(socket, operation);
    } else if (operation.kind == Kind::Shutdown) {
#ifdef _WIN32
        if (socket.local()) { operation.finish(UV_ENOTSUP); return; }
#endif
        if (socket.shutting) { operation.finish(UV_EBUSY); return; }
        if (socket.writeEnd) { operation.finish(0); return; }
        socket.writeEnd = true;
        socket.shutting = &operation;
        operation.shutdown.data = &operation;
        auto status = uv_shutdown(&operation.shutdown, socket.stream(), [](uv_shutdown_t* request, int status) {
            GcCallbackScope gc;
            auto* operation = static_cast<Operation*>(request->data);
            operation->socket->shutting = nullptr;
            if (status && !operation->socket->closing) operation->socket->close();
            operation->finish(status);
        });
        if (status) { socket.shutting = nullptr; socket.writeEnd = false; operation.finish(status); }
    } else std::abort();
}

void Reactor::cancel(Operation& operation) {
    if (!operation.task || operation.kind == Kind::Close) return;
    if (operation.race) { operation.race->cancel(); return; }
    if (!operation.socket) { operation.finish(UV_ECANCELED); return; }
    auto& socket = *operation.socket;
    if (socket.read == &operation) {
        socket.read = nullptr;
        if (socket.kind == Kind::BindUdp) uv_udp_recv_stop(&socket.udp);
        else uv_read_stop(socket.stream());
        operation.finish(UV_ECANCELED);
    } else if (operation.kind == Kind::Accept) {
        auto entry = std::ranges::find(socket.accepts, &operation);
        if (entry == socket.accepts.end()) return;
        socket.accepts.erase(entry);
        operation.finish(UV_ECANCELED);
    } else if (socket.kind != Kind::BindUdp) socket.close();
}

void Reactor::dispatch() {
    std::deque<Command> pending;
    bool done;
    {
        std::lock_guard lock(mutex);
        pending.swap(commands);
        done = stopping;
    }
    for (const auto& command : pending) {
        if (command.kind == CommandKind::Finalize) {
            command.socket->close();
            command.socket->release();
            continue;
        }
        auto* data = lyraGcRootGet(command.operation);
        switch (command.kind) {
            case CommandKind::Start: start(*static_cast<Operation*>(data)); break;
            case CommandKind::Cancel: cancel(*static_cast<Operation*>(data)); break;
            case CommandKind::Resolve: static_cast<ResolveOperation*>(data)->start(loop); break;
            case CommandKind::CancelResolve: {
                auto* operation = static_cast<ResolveOperation*>(data);
                if (operation->task) uv_cancel(reinterpret_cast<uv_req_t*>(&operation->request));
                break;
            }
            case CommandKind::Finalize: std::abort();
        }
        lyraGcRootDrop(command.operation);
    }
    if (done) {
        for (auto* race : races) race->cancel();
        for (auto* socket : handles) socket->close();
        uv_close(reinterpret_cast<uv_handle_t*>(&inbox), nullptr);
    }
}

void ResolveOperation::start(uv_loop_t& loop) {
    auto spelling = text(host);
    if (spelling.empty() || spelling.find('\0') != spelling.npos || port < 0 || port > UINT16_MAX) {
        finish(UV_EINVAL);
        return;
    }
    std::string name{spelling};
    auto service = std::to_string(port);
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    request.data = this;
    auto status = uv_getaddrinfo(&loop, &request, [](uv_getaddrinfo_t* request, int status, addrinfo* entries) {
        GcCallbackScope gc;
        static_cast<ResolveOperation*>(request->data)->finish(status, entries);
    }, name.c_str(), service.c_str(), &hints);
    if (status) finish(status);
}

void ResolveOperation::finish(int status, addrinfo* entries) {
    std::vector<Address> addresses;
    if (!status) for (auto* item = entries; item; item = item->ai_next)
        if (item->ai_family == AF_INET || item->ai_family == AF_INET6) addresses.push_back(Address::copy(item->ai_addr));
    if (entries) uv_freeaddrinfo(entries);
    if (!status && addresses.empty()) status = UV_EAI_NODATA;
    auto* storage = static_cast<Address*>(lyraGcAllocAtomic(addresses.size() * sizeof(Address)));
    GcNativeRoots roots(storage);
    if (!addresses.empty()) std::memcpy(storage, addresses.data(), addresses.size() * sizeof(Address));
    auto* result = ::new (lyraGcAllocTyped<Resolution, offsetof(Resolution, addresses)>()) Resolution{storage, addresses.size(), status};
    GcNativeRoots keep(result);
    auto** boxed = lyraGcAllocRefs<Resolution*>();
    *boxed = result;
    lyraNativeComplete(std::exchange(task, nullptr), boxed);
}

LyraTask* task(Kind kind, Endpoint* endpoint, const LyraByteSlice* bytes, const void* host, int64_t port, int64_t scope, int64_t backlog,
    bool scoped, LyraTask* cleanupOwner, bool dualStack, bool reuseAddress, Option option, int64_t optionValue,
    const void* group, const void* interface, DialCandidates* candidates, int64_t fallbackDelay, const void* localName, int localStatus) {
    GcNativeRoots roots(endpoint, bytes, host, cleanupOwner, group, interface, candidates, localName);
    auto* result = ::new (lyraGcAllocTyped<Result, offsetof(Result, endpoint)>()) Result{};
    GcNativeRoots keepResult(result);
    auto** boxed = lyraGcAllocRefs<Result*>();
    *boxed = result;
    GcNativeRoots keepBox(boxed);
    auto* storage = lyraGcAllocTyped<Operation, offsetof(Operation, endpoint), offsetof(Operation, bytes), offsetof(Operation, localName),
        offsetof(Operation, task), offsetof(Operation, boxed), offsetof(Operation, cleanupOwner), offsetof(Operation, candidates)>();
    auto* operation = ::new (storage) Operation{.endpoint = endpoint, .bytes = bytes, .localName = localName, .boxed = boxed,
        .cleanupOwner = cleanupOwner, .candidates = candidates, .kind = kind, .scoped = scoped, .dualStack = dualStack, .reuseAddress = reuseAddress,
        .option = option, .optionValue = optionValue, .fallbackDelay = fallbackDelay};
    GcNativeRoots keepOperation(operation);
    operation->status = localStatus;
    if (!candidates && host && !parse(host, port, scope, operation->address)) operation->status = UV_EINVAL;
    if (kind == Kind::Listen && (backlog <= 0 || backlog > INT32_MAX)) operation->status = UV_EINVAL;
    if (dualStack && !operation->address.v6()) operation->status = UV_EINVAL;
    if (kind == Kind::Send && bytes->size > UINT16_MAX) operation->status = UV_EMSGSIZE;
    auto copyOption = [&](auto& target, const void* value) {
        if (!value) return;
        const auto source = text(value);
        if (source.size() >= target.size() || source.find('\0') != source.npos) operation->status = UV_EINVAL;
        else std::ranges::copy(source, target.begin());
    };
    copyOption(operation->optionGroup, group);
    copyOption(operation->optionInterface, interface);
    operation->backlog = static_cast<int>(backlog);
    return lyraTaskNative([](LyraNativeAsync* native, void* data) {
        auto* operation = static_cast<Operation*>(data);
        lyraRuntime::gcWrite(operation);
        operation->task = native;
        reactor().push({Reactor::CommandKind::Start, lyraGcRootCreate(operation), nullptr});
        return true;
    }, [](void* data) {
        reactor().push({Reactor::CommandKind::Cancel, lyraGcRootCreate(data), nullptr});
    }, operation);
}

}

extern "C" const void* lyraNetCanonicalIp(const void* spelling) {
    Address address;
    return parse(spelling, 0, 0, address) ? hostText(address) : lyraStringFromBytes(nullptr, 0);
}

extern "C" const void* lyraNetIpFromBytes(const void* source) {
    auto bytes = text(source);
    if (bytes.size() != 4 && bytes.size() != 16) return lyraStringFromBytes(nullptr, 0);
    Address address;
    address.storage.ss_family = bytes.size() == 16 ? AF_INET6 : AF_INET;
    std::memcpy(address.octets().data(), bytes.data(), bytes.size());
    return hostText(address);
}

extern "C" const void* lyraNetIpBytes(const void* spelling) {
    Address address;
    if (!parse(spelling, 0, 0, address)) std::abort();
    auto bytes = address.octets();
    return lyraStringFromBytes(reinterpret_cast<char*>(bytes.data()), bytes.size());
}

extern "C" const void* lyraNetMaskedIp(const void* spelling, int64_t bits) {
    Address address;
    if (!parse(spelling, 0, 0, address) || bits < 0 || bits > (address.v6() ? 128 : 32)) {
        return lyraStringFromBytes(nullptr, 0);
    }
    for (auto& byte : address.octets()) {
        if (bits < 8) byte &= 0xffu << (8 - bits);
        bits = std::max<int64_t>(0, bits - 8);
    }
    return hostText(address);
}

extern "C" const Interfaces* lyraNetInterfaces() {
    uv_interface_address_t* raw{};
    int count{};
    auto status = uv_interface_addresses(&raw, &count);
    auto* result = ::new (lyraGcAllocTyped<Interfaces, offsetof(Interfaces, entries)>()) Interfaces{nullptr, 0, status};
    GcNativeRoots keepResult(result);
    if (status) return result;
    auto* entries = lyraGcAllocTyped<InterfaceAddress, offsetof(InterfaceAddress, name)>(count);
    GcNativeRoots keepEntries(entries);
    for (int i = 0; i < count; ++i) {
        const auto& item = raw[i];
        const auto* ip = reinterpret_cast<const sockaddr*>(&item.address);
        if (ip->sa_family != AF_INET && ip->sa_family != AF_INET6) continue;
        auto mask = Address::copy(reinterpret_cast<const sockaddr*>(&item.netmask));
        if (mask.storage.ss_family != ip->sa_family || !lyraUtf8Valid(item.name, std::strlen(item.name))) {
            result->status = UV_EILSEQ;
            break;
        }
        uint8_t prefix = 0;
        bool hostBits = false;
        for (auto byte : mask.octets()) {
            for (int bit = 7; bit >= 0; --bit) {
                if (!(byte & (1 << bit))) hostBits = true;
                else if (hostBits) { result->status = UV_EINVAL; break; }
                else ++prefix;
            }
            if (result->status) break;
        }
        if (result->status) break;
        const auto name = lyraStringFromBytes(item.name, std::strlen(item.name));
        lyraRuntime::gcWrite(entries + result->count);
        entries[result->count++] = {name, Address::copy(ip), prefix, item.is_internal != 0};
    }
    uv_free_interface_addresses(raw, count);
    lyraRuntime::gcWrite(result);
    result->entries = entries;
    return result;
}

extern "C" int64_t lyraNetInterfacesStatus(const Interfaces* result) { return result->status; }
extern "C" int64_t lyraNetInterfacesCount(const Interfaces* result) { return result->count; }
extern "C" const void* lyraNetInterfaceName(const Interfaces* result, int64_t index) { return result->entries[index].name; }
extern "C" const void* lyraNetInterfaceHost(const Interfaces* result, int64_t index) { return hostText(result->entries[index].ip); }
extern "C" int64_t lyraNetInterfaceScope(const Interfaces* result, int64_t index) { return result->entries[index].ip.scope(); }
extern "C" int64_t lyraNetInterfacePrefix(const Interfaces* result, int64_t index) { return result->entries[index].prefix; }
extern "C" uint8_t lyraNetInterfaceInternal(const Interfaces* result, int64_t index) { return result->entries[index].internal; }

extern "C" LyraTask* lyraNetResolveAsync(const void* host, int64_t port) {
    GcNativeRoots roots(host);
    auto* data = ::new (lyraGcAllocTyped<ResolveOperation, offsetof(ResolveOperation, host), offsetof(ResolveOperation, task)>())
        ResolveOperation{host, port};
    GcNativeRoots keep(data);
    return lyraTaskNative([](LyraNativeAsync* task, void* data) {
        auto* operation = static_cast<ResolveOperation*>(data);
        lyraRuntime::gcWrite(operation);
        operation->task = task;
        reactor().push({Reactor::CommandKind::Resolve, lyraGcRootCreate(data), nullptr});
        return true;
    }, [](void* data) {
        reactor().push({Reactor::CommandKind::CancelResolve, lyraGcRootCreate(data), nullptr});
    }, data);
}

extern "C" int64_t lyraNetResolveStatus(const Resolution* result) { return result->status; }
extern "C" int64_t lyraNetResolveCount(const Resolution* result) { return result->count; }
extern "C" const void* lyraNetResolveHost(const Resolution* result, int64_t index) { return hostText(result->addresses[index]); }
extern "C" int64_t lyraNetResolveScope(const Resolution* result, int64_t index) { return result->addresses[index].scope(); }

extern "C" LyraTask* lyraNetOpenAsync(int64_t kind, const void* host, int64_t port, int64_t scope, int64_t backlog, uint8_t scoped,
                                      const SocketOpenOptions* options) {
    return task(static_cast<Kind>(kind), nullptr, nullptr, host, port, scope, backlog, scoped, nullptr,
        options->dualStack, options->reuseAddress, {}, 0, nullptr, nullptr, options->candidates, options->fallbackDelay);
}
extern "C" LyraTask* lyraNetOpenLocal(const void* name, uint8_t namedPipe, uint8_t listen, int64_t backlog, uint8_t scoped) {
    const auto spelling = text(name);
    int status = 0;
#ifdef _WIN32
    if (!namedPipe) status = UV_ENOTSUP;
    else if (spelling.empty() || spelling.size() > 1024 || spelling.find_first_of("\\/\0", 0, 3) != spelling.npos)
        status = UV_EINVAL;
#else
    if (namedPipe) status = UV_ENOTSUP;
    else if (spelling.size() < 2 || spelling.front() != '/' || spelling.size() >= sizeof(sockaddr_un{}.sun_path) ||
             spelling.find('\0') != spelling.npos) status = UV_EINVAL;
#endif
    if (!status && listen && (backlog <= 0 || backlog > INT32_MAX)) status = UV_EINVAL;
    return task(listen ? Kind::ListenLocal : Kind::DialLocal, nullptr, nullptr, nullptr, 0, 0, backlog,
        scoped, nullptr, false, false, {}, 0, nullptr, nullptr, nullptr, 0, name, status);
}
extern "C" const SocketOpenOptions* lyraNetOpenOptions(uint8_t dualStack, uint8_t reuseAddress) {
    return ::new (lyraGcAllocAtomic(sizeof(SocketOpenOptions))) SocketOpenOptions{dualStack != 0, reuseAddress != 0, nullptr, 250};
}
extern "C" DialCandidates* lyraNetDialList(int64_t count) {
    auto* entries = static_cast<Address*>(lyraGcAllocAtomic(static_cast<std::size_t>(count) * sizeof(Address)));
    GcNativeRoots keep(entries);
    return ::new (lyraGcAllocTyped<DialCandidates, offsetof(DialCandidates, entries)>()) DialCandidates{entries, static_cast<std::size_t>(count)};
}
extern "C" uint8_t lyraNetDialListSet(DialCandidates* list, int64_t index, const void* host, int64_t port, int64_t scope) {
    Address address;
    if (!parse(host, port, scope, address)) return false;
    ::new (list->entries + index) Address(address);
    return true;
}
extern "C" const SocketOpenOptions* lyraNetDialOptions(DialCandidates* candidates, int64_t fallbackDelay) {
    GcNativeRoots keep(candidates);
    return ::new (lyraGcAllocTyped<SocketOpenOptions, offsetof(SocketOpenOptions, candidates)>()) SocketOpenOptions{false, false, candidates, fallbackDelay};
}
extern "C" LyraTask* lyraNetControlAsync(int64_t kind, Endpoint* endpoint, uint8_t scoped) {
    return task(static_cast<Kind>(kind), endpoint, nullptr, nullptr, 0, 0, 0, scoped);
}
extern "C" LyraTask* lyraNetAcceptScoped(Endpoint* endpoint, LyraTask* owner) {
    return task(Kind::Accept, endpoint, nullptr, nullptr, 0, 0, 0, true, owner);
}
extern "C" LyraTask* lyraNetTransferAsync(int64_t kind, Endpoint* endpoint, const LyraByteSlice* bytes) {
    return task(static_cast<Kind>(kind), endpoint, bytes, nullptr, 0, 0, 0);
}
extern "C" LyraTask* lyraNetSendAsync(Endpoint* endpoint, const LyraByteSlice* bytes, const void* host, int64_t port, int64_t scope) {
    return task(Kind::Send, endpoint, bytes, host, port, scope, 0);
}
extern "C" LyraTask* lyraNetOptionAsync(Endpoint* endpoint, int64_t option, int64_t value, const void* group, const void* interface) {
    return task(Kind::Option, endpoint, nullptr, nullptr, 0, 0, 0, false, nullptr, false, false, static_cast<Option>(option), value, group, interface);
}

extern "C" int64_t lyraNetStatus(const Result* result) { return result->status; }
extern "C" int64_t lyraNetCount(const Result* result) { return result->count; }
extern "C" uint8_t lyraNetEof(int64_t status) { return status == UV_EOF; }
extern "C" int64_t lyraNetErrorKind(int64_t status) {
    switch (status) {
        case UV_EBADF: case UV_ECANCELED: return 1;
        case UV_EBUSY: return 2;
        case UV_EINVAL: return 3;
        case UV_ENOTSUP: return 4;
        default: return 0;
    }
}
extern "C" uint8_t lyraNetTruncated(const Result* result) { return result->truncated; }
extern "C" uint8_t lyraNetUncertain(const Result* result) { return result->uncertain; }
extern "C" Endpoint* lyraNetEndpoint(const Result* result) { return result->endpoint; }
extern "C" const void* lyraNetAddressHost(const Result* result) { return hostText(result->address); }
extern "C" int64_t lyraNetAddressPort(const Result* result) { return result->address.port(); }
extern "C" int64_t lyraNetAddressScope(const Result* result) { return result->address.scope(); }
extern "C" const void* lyraNetEndpointHost(const Endpoint* endpoint, uint8_t peer) { return hostText(peer ? endpoint->peer : endpoint->local); }
extern "C" int64_t lyraNetEndpointPort(const Endpoint* endpoint, uint8_t peer) { return (peer ? endpoint->peer : endpoint->local).port(); }
extern "C" int64_t lyraNetEndpointScope(const Endpoint* endpoint, uint8_t peer) { return (peer ? endpoint->peer : endpoint->local).scope(); }
extern "C" const void* lyraNetErrorText(int64_t status) {
    std::string_view message{uv_strerror(static_cast<int>(status))};
    return lyraStringFromBytes(message.data(), message.size());
}
