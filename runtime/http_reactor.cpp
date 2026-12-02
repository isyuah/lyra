#include "byte_buffer.h"
#include "http_protocol.h"
#include "http2.h"
#include "http_transport.h"
#include "native_async.h"
#include "sigpipe.h"
#include "strings.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#ifndef _WIN32
#include <sys/resource.h>
#endif

namespace lyraRuntime::http {

namespace {

constexpr int64_t forever = INT64_MAX;
constexpr std::size_t readChunk = 8192, writeChunk = 16 * 1024;
constexpr std::size_t http2DrainLimit = 64 * 1024;
constexpr std::size_t ingressBatch = 32, commandBatch = 64, maxSubmissions = 4096;
constexpr int64_t maxPendingServingAccepts = 16;
constexpr int64_t rejectionTimeoutMs = 1000, tcpDrainTimeoutMs = 1000;
constexpr std::string_view overloadResponse = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nRetry-After: 1\r\nConnection: close\r\n\r\n";

enum class Stop { Open, Drain, Close };
enum class OperationKind { Accept, ReadBody, Respond, StartStream, WriteStream, Observe, ObserveShutdown, CloseRequest, CloseServing, CloseListener, ListenerScope, DrainListener,
    WireAttach, WireRead, WireInput, WireOutput, WireSent, WireClose, Upgrade, UpgradeRead, UpgradeWrite, UpgradeShutdown };
enum class Phase { Handshake, Idle, Reading, ReadingBody, Ready, StreamReady, Writing, Upgraded, Http2, EndingTls, EndingTcp, DrainingTcp, Closing };

void require(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "Lyra HTTP reactor: %s\n", message);
    std::abort();
}

int64_t now() { return static_cast<int64_t>(uv_hrtime() / UINT64_C(1000000)); }

int64_t deadline(int64_t duration, int64_t from = now()) { return duration < 0 ? forever : from + duration; }

bool validWait(int64_t duration) { return duration >= -1 && duration <= INT_MAX; }

void arm(uv_timer_t& timer, uv_timer_cb callback, int64_t due) {
    if (due == forever) { uv_timer_stop(&timer); return; }
    uv_update_time(timer.loop);
    require(uv_timer_start(&timer, callback, static_cast<uint64_t>(std::max<int64_t>(0, due - now())), 0) == 0,
        "cannot schedule deadline");
}

int statusCode(int uvStatus) {
    switch (uvStatus) {
        case UV_EOF: case UV_ECONNRESET: return ECONNRESET;
        case UV_ECANCELED: return ECANCELED;
        case UV_EPIPE: return EPIPE;
        case UV_ETIMEDOUT: return ETIMEDOUT;
        case UV_EBADF: return EBADF;
        case UV_EINVAL: return EINVAL;
        case UV_ENOMEM: return ENOMEM;
        default: return -uvStatus;
    }
}

struct Server;
struct Operation;
struct AcceptGroup;
struct Pool;

struct Command {
    void (*run)(void*);
    void* data;
    LyraGcRoot* root;
    bool submission;
};

}

struct Reactor {
    Pool* pool{};
    std::size_t index{};
    uv_loop_t loop;
    uv_async_t inbox;
    uv_thread_t thread;
    std::mutex mutex;
    std::deque<Command> commands;
    std::size_t submissions{};
    std::unordered_set<Server*> listeners;

    int initialize();
    void dispatch();

    template<auto Run, class Data>
    bool post(Data& data, bool submission = false, bool managed = true) {
        auto* root = managed ? lyraGcRootCreate(&data) : nullptr;
        {
            std::lock_guard lock(mutex);
            if (!submission || submissions < maxSubmissions) {
                commands.push_back({[](void* payload) { std::invoke(Run, *static_cast<Data*>(payload)); }, &data, root, submission});
                submissions += submission;
                require(uv_async_send(&inbox) == 0, "cannot notify reactor inbox");
                return true;
            }
        }
        if (root) lyraGcRootDrop(root);
        return false;
    }

    template<auto Run, class Data>
    void call(Data& data) {
        struct Call { Data& data; uv_sem_t done; } call{data, {}};
        require(uv_sem_init(&call.done, 0) == 0, "cannot initialize reactor rendezvous");
        post<[](Call& request) { Run(request.data); uv_sem_post(&request.done); }>(call, false, false);
        { GcBlocking gc; uv_sem_wait(&call.done); }
        uv_sem_destroy(&call.done);
    }
};

struct Endpoint {
    ServerOptions options{};
    Reactor* reactor{};
    Server* server{};
    const Transport* transport{};
    void* tlsContext{};
    std::atomic<Stop> requested{Stop::Open};
    std::atomic<bool> stopped{};
    std::atomic<std::size_t> incoming{}, http2Short{}, longLived{}, longConnections{};
    std::size_t connectionLimit{}, incomingLimit{}, longConnectionLimit{};
    int port{}, status{};
    bool external{};
    const void* detail{};
};

struct Wire {
    Endpoint* endpoint;
    Connection* connection{};
    Operation* reader{};
    Operation* writer{};
    std::string_view output{};
    int status{};
    bool reading{}, halfClose{}, http2{};
};

namespace {

struct Pool {
    std::mutex mutex;
    std::condition_variable changed;
    std::array<Reactor, 64> shards;
    std::array<std::size_t, 64> loads{};
    std::size_t count{}, activeListeners{}, nextListener{}, nextConnection{1};

    ~Pool();
    int start();
    void stop();
    Reactor& coordinator();
    Reactor& place();
    void release(Reactor& reactor);
    void listenerAdded();
    void listenerRemoved();
};

struct Operation {
    OperationKind kind;
    Reactor* reactor;
    Endpoint* endpoint{};
    Request* request{};
    int64_t argument{};
    const void* mediaType{};
    const void* body{};
    const ResponseFields* headers{};
    Wire* wire{};
    bool scoped{}, reportRejections{};
    int64_t expires{forever};
    LyraNativeAsync* task{};
    const LyraByteSlice* bytes{};
    LyraTask* scope{};
    int64_t peerPort{}, peerScope{};
    bool managedAccept{};
    uv_loop_t* acceptingLoop{};
    AcceptGroup* acceptGroup{};
    std::list<Operation*>::iterator acceptPosition{};

    void start();
    void cancel();
};

struct AcceptGroup {
    std::list<Operation*> pending;
    std::list<AcceptGroup*>::iterator turn;
    const Request* startupRequest{};
    bool served{};
};

int64_t servingParallelism(const Endpoint& endpoint) {
    const auto& options = endpoint.options;
    auto limit = options.capacity;
    if (options.handlerParallelism) limit = std::min(limit, options.handlerParallelism);
    return limit == 1 ? 1 : std::min(limit, lyraTaskParallelism());
}

// Rotate among executors with pending accepts, preserving FIFO within each executor.
// Manual accepts share a group for timeouts and ingress errors.
class AcceptQueue {
    AcceptGroup manualGroup;
    std::unordered_map<uv_loop_t*, AcceptGroup> workers;
    std::list<AcceptGroup*> active, idle;
    std::size_t count{}, unservedWorkers{};

    AcceptGroup& groupFor(const Operation& operation) {
        if (!operation.acceptingLoop) return manualGroup;
        auto [entry, inserted] = workers.try_emplace(operation.acceptingLoop);
        if (inserted) {
            entry->second.turn = idle.insert(idle.end(), &entry->second);
            if (workers.size() == 1) unservedWorkers = static_cast<std::size_t>(servingParallelism(*operation.endpoint));
        }
        return entry->second;
    }

public:
    AcceptQueue() { manualGroup.turn = idle.insert(idle.end(), &manualGroup); }

    std::size_t size() const { return count; }

    void add(Operation& operation) {
        auto& group = groupFor(operation);
        if (group.pending.empty()) active.splice(active.end(), idle, group.turn);
        operation.acceptGroup = &group;
        operation.acceptPosition = group.pending.insert(group.pending.end(), &operation);
        ++count;
    }

    Operation& front() { return *active.front()->pending.front(); }

    Operation* dispatchable() {
        if (!unservedWorkers) return &front();
        // Give every worker a chance at the first burst while letting ready workers finish requests.
        for (auto* group : active) {
            if (!group->startupRequest) return group->pending.front();
        }
        return nullptr;
    }

    void assigned(const Operation& operation, const Request& request) {
        if (!unservedWorkers || !operation.acceptingLoop) return;
        auto& group = *operation.acceptGroup;
        group.startupRequest = &request;
        if (std::exchange(group.served, true)) return;
        if (--unservedWorkers == 0) {
            for (auto& [_, worker] : workers) worker.startupRequest = nullptr;
        }
    }

    void released(const Request& request) {
        if (!unservedWorkers) return;
        for (auto& [_, group] : workers) {
            if (group.startupRequest == &request) {
                group.startupRequest = nullptr;
                return;
            }
        }
    }

    void remove(Operation& operation) {
        auto& group = *operation.acceptGroup;
        group.pending.erase(operation.acceptPosition);
        --count;
        if (group.pending.empty()) idle.splice(idle.end(), active, group.turn);
    }

    void pop(Operation& operation) {
        auto& group = *operation.acceptGroup;
        remove(operation);
        if (!group.pending.empty()) active.splice(active.end(), active, group.turn);
    }

    const std::list<Operation*>& manual() const { return manualGroup.pending; }
};

struct Slot {
    LyraGcRoot* root;
    std::list<Request*>::iterator ready;
    bool issued{};
    bool managed{};
    bool promoted{};
};

struct Server {
    Endpoint& endpoint;
    LyraGcRoot* root;
    net::Socket socket;
    uv_poll_t poll;
    uv_timer_t timer;
    Stop stopping{Stop::Open};
    bool polling{}, listenerClosed{}, finishing{}, rejecting{};
    std::size_t issued{};
    int64_t retryAt{forever}, retryMs{};
    std::unordered_map<Session*, LyraGcRoot*> connections;
    std::unordered_map<Request*, Slot> requests;
    std::list<Request*> ready;
    AcceptQueue accepts;
    std::list<Operation*> closeWaiters, drainWaiters, pendingWires;

    Server(Endpoint& endpoint, net::Socket socket) : endpoint(endpoint), root(lyraGcRootCreate(&endpoint)), socket(socket) {}
    int start();
    int pollForAccept();
    void acceptReady();
    bool full() const;
    void addConnection(net::Socket socket, Wire* wire, const PeerAddress* peer, bool overload);
    void attach(Operation& operation);
    void dispatchWires();
    void offer(Request& request);
    bool removeRequest(Request& request, bool handlerFinished = false);
    void released(Request& request, bool handlerFinished = false);
    void promoted(Request& request);
    void incomingReleased();
    void closed(Session& session);
    void dispatch();
    void registerAccept(Operation& operation);
    void expire(int64_t time);
    void refreshTimer();
    void reportRejected(int status);
    void stop(Stop mode, int error = EBADF);
    void maybeFinish();
};

template<class Value>
void* box(Value value) {
    if constexpr (std::is_pointer_v<Value>) return ::new (lyraGcAllocRefs<Value>()) Value(value);
    else {
        static_assert(std::is_integral_v<Value>);
        return ::new (lyraGcAllocAtomic(sizeof(Value))) Value(value);
    }
}

Request* acceptError(int status) { return ::new (requestStorage()) Request{.status = status}; }
struct BodyRead { int status; const void* bytes; };
struct UpgradeTransfer { int status; int64_t count; bool uncertain; };

BodyRead* box(BodyRead value) { return ::new (lyraGcAllocTyped<BodyRead, offsetof(BodyRead, bytes)>()) BodyRead(value); }

Endpoint* endpointStorage() { return lyraGcAllocTyped<Endpoint, offsetof(Endpoint, detail)>(); }
Wire* wireStorage() { return lyraGcAllocTyped<Wire, offsetof(Wire, endpoint)>(); }

const PeerAddress* peerAddress(const sockaddr_storage& address) {
    if (address.ss_family != AF_INET && address.ss_family != AF_INET6) return nullptr;
    char host[INET6_ADDRSTRLEN];
    if (uv_ip_name(reinterpret_cast<const sockaddr*>(&address), host, sizeof(host))) return nullptr;
    auto* name = lyraStringFromBytes(host, std::strlen(host));
    GcNativeRoots keep(name);
    const bool ipv6 = address.ss_family == AF_INET6;
    const auto& v6 = *reinterpret_cast<const sockaddr_in6*>(&address);
    const auto& v4 = *reinterpret_cast<const sockaddr_in*>(&address);
    return ::new (lyraGcAllocTyped<PeerAddress, offsetof(PeerAddress, host)>())
        PeerAddress{name, ntohs(ipv6 ? v6.sin6_port : v4.sin_port), ipv6 ? v6.sin6_scope_id : 0};
}

void* upgradeResult(int status, int64_t count = 0, bool uncertain = false) {
    auto* result = ::new (lyraGcAllocAtomic(sizeof(UpgradeTransfer))) UpgradeTransfer{status, count, uncertain};
    GcNativeRoots keep(result);
    return box(result);
}

void finishUpgradeTransfer(Operation& operation, int status, int64_t count = 0, bool uncertain = false) {
    auto* result = upgradeResult(status, count, uncertain);
    lyraNativeComplete(std::exchange(operation.task, nullptr), result);
}

uint8_t unit{};

void markPeerLost(Request& request) {
    request.peerLost.store(true);
    if (auto* scope = request.servingScope.load()) {
        GcNativeRoots keepScope(scope);
        lyraTaskRequestCancel(scope);
    }
}

void releaseServing(Request& request) {
    if (auto* server = request.session->endpoint->server) server->released(request, true);
}

void finish(Operation& operation, int status = 0) {
    if (operation.kind == OperationKind::UpgradeRead || operation.kind == OperationKind::UpgradeWrite) {
        finishUpgradeTransfer(operation, status);
        return;
    }
    auto* task = operation.task;
    operation.task = nullptr;
    if (operation.kind == OperationKind::CloseServing)
        operation.endpoint->reactor->post<&releaseServing>(*operation.request);
    switch (operation.kind) {
        case OperationKind::Accept: lyraNativeComplete(task, box(acceptError(status))); break;
        case OperationKind::ReadBody: lyraNativeComplete(task, box(box(BodyRead{status, nullptr}))); break;
        case OperationKind::Respond: case OperationKind::StartStream: case OperationKind::WriteStream:
        case OperationKind::Observe: case OperationKind::WireRead: case OperationKind::WireInput: case OperationKind::WireSent:
        case OperationKind::Upgrade: case OperationKind::UpgradeShutdown: case OperationKind::ObserveShutdown:
            lyraNativeComplete(task, box<int64_t>(status)); break;
        case OperationKind::WireOutput: lyraNativeComplete(task, box(box(BodyRead{status, nullptr}))); break;
        case OperationKind::WireAttach: lyraNativeComplete(task, box(::new (wireStorage()) Wire{.status = status})); break;
        default: lyraNativeComplete(task, &unit); break;
    }
}

LyraTask* nativeTask(Operation input) {
    GcNativeRoots parameters(input.endpoint, input.request, input.mediaType, input.body, input.headers, input.wire, input.bytes, input.scope);
    auto* memory = lyraGcAllocTyped<Operation, offsetof(Operation, endpoint), offsetof(Operation, request), offsetof(Operation, mediaType),
        offsetof(Operation, body), offsetof(Operation, headers), offsetof(Operation, task), offsetof(Operation, wire),
        offsetof(Operation, bytes), offsetof(Operation, scope)>();
    auto* operation = ::new (memory) Operation(input);
    GcNativeRoots keepOperation(operation);
    void* rejected = nullptr;
    switch (operation->kind) {
        case OperationKind::Accept: rejected = box(acceptError(EBUSY)); break;
        case OperationKind::ReadBody: rejected = box(box(BodyRead{EBUSY, nullptr})); break;
        case OperationKind::Respond: case OperationKind::StartStream: case OperationKind::WriteStream: rejected = box<int64_t>(EBUSY); break;
        case OperationKind::Observe: case OperationKind::ObserveShutdown: rejected = box<int64_t>(-EBUSY); break;
        case OperationKind::WireOutput: rejected = box(box(BodyRead{EBUSY, nullptr})); break;
        case OperationKind::WireAttach: rejected = box(::new (wireStorage()) Wire{.status = EBUSY}); break;
        case OperationKind::WireRead: case OperationKind::WireInput: case OperationKind::WireSent: rejected = box<int64_t>(EBUSY); break;
        case OperationKind::Upgrade: case OperationKind::UpgradeShutdown: rejected = box<int64_t>(EBUSY); break;
        case OperationKind::UpgradeRead: case OperationKind::UpgradeWrite: rejected = upgradeResult(EBUSY); break;
        default: lyraGcImmortal(&unit); rejected = &unit; break;
    }
    GcNativeRoots keepRejection(rejected);
    return lyraTaskNative([](LyraNativeAsync* task, void* data) {
        auto& operation = *static_cast<Operation*>(data);
        if (operation.kind == OperationKind::CloseRequest && operation.request->delivery.load() == Delivery::Closed) return false;
        if ((operation.kind == OperationKind::CloseListener || operation.kind == OperationKind::ListenerScope ||
             operation.kind == OperationKind::DrainListener) && operation.endpoint->stopped.load())
            return false;
        gcWrite(&operation);
        operation.task = task;
        if (operation.kind == OperationKind::CloseServing) {
            operation.request->servingScope.store(nullptr);
            if (operation.request->delivery.load() == Delivery::Closed) {
                operation.reactor = operation.endpoint->reactor;
                return operation.reactor->post<[](Operation& operation) {
                    releaseServing(*operation.request);
                    lyraNativeComplete(std::exchange(operation.task, nullptr), &unit);
                }>(operation);
            }
        }
        if (operation.kind == OperationKind::Accept || operation.kind == OperationKind::Observe)
            operation.expires = validWait(operation.argument) ? deadline(operation.argument) : forever;
        if (operation.managedAccept) operation.acceptingLoop = lyraNativeLoop(task);
        const bool limited = operation.kind == OperationKind::ReadBody || operation.kind == OperationKind::Respond ||
            operation.kind == OperationKind::StartStream || operation.kind == OperationKind::WriteStream || operation.kind == OperationKind::Observe ||
            operation.kind == OperationKind::Upgrade || operation.kind == OperationKind::UpgradeRead || operation.kind == OperationKind::UpgradeWrite ||
            operation.kind == OperationKind::UpgradeShutdown;
        return operation.reactor->post<&Operation::start>(operation, limited);
    }, [](void* data) {
        auto& operation = *static_cast<Operation*>(data);
        operation.reactor->post<&Operation::cancel>(operation);
    }, operation, rejected);
}

LyraTask* requestCloseTask(Request& request, bool serving = false) {
    return nativeTask({serving ? OperationKind::CloseServing : OperationKind::CloseRequest,
        request.session->reactor, request.session->endpoint, &request});
}

void applyStop(Endpoint& endpoint) {
    if (endpoint.server) endpoint.server->stop(endpoint.requested.load());
}

void requestStop(Endpoint& endpoint, Stop mode) {
    auto previous = endpoint.requested.load();
    while (previous < mode) if (endpoint.requested.compare_exchange_weak(previous, mode)) {
        endpoint.reactor->post<&applyStop>(endpoint);
        return;
    }
}

void closeRequest(Request& request, bool includeClaimed);

bool reserve(std::atomic<std::size_t>& count, std::size_t limit) {
    auto current = count.load(std::memory_order_relaxed);
    while (current < limit) {
        if (count.compare_exchange_weak(current, current + 1, std::memory_order_relaxed)) return true;
    }
    return false;
}

}

struct Connection {
    struct Http2Stream {
        Request* request;
        LyraGcRoot* root;
        Operation* reader{};
        Operation* writer{};
        std::list<Operation*> observers, closes;
        int64_t requestDue, idleDue, writeDue{forever}, claimDue{forever};
        bool ready{}, changed{}, closed{}, peer{}, responding{};
        int status{};
        std::list<Operation*> shutdownObservers;
    };
    Session& session;
    Request* request;
    Reactor& reactor;
    const Transport* transport;
    void* tls{};
    uv_tcp_t tcp;
    uv_timer_t timer;
    uv_write_t write;
    uv_shutdown_t shutdown;
    Phase phase{Phase::Reading};
    unsigned closingHandles{};
    int closeStatus{}, ingressError{};
    int64_t phaseDue{forever}, idleDue{forever}, claimDue{forever}, wireDue{forever};
    bool tcpEof{}, readActive{}, writePending{}, pumpQueued{}, bioInputEnded{}, tlsReadEnded{}, tlsShutdownDone{}, tlsWriteRetry{};
    bool discardBody{}, peerClosed{};
    std::size_t inputOffset{}, inputSize{}, completedRequests{}, discarded{};
    std::array<char, readChunk> input;
    struct TlsBuffers { std::array<char, writeChunk> ciphertext; std::array<char, readChunk> plaintext; };
    std::unique_ptr<TlsBuffers> tlsBuffers;
    std::unique_ptr<RequestParser> parser;
    std::unique_ptr<h2::Session> http2;
    std::map<int32_t, Http2Stream> streams;
    std::size_t http2WriteBytes{};
    bool processingHttp2{};
    std::string responseHead, pendingInput;
    std::string_view outgoingHead, outgoingBody, outgoingTail;
    Operation* response{};
    Operation* bodyReader{};
    Operation *upgradeReader{}, *upgradeWriter{}, *upgradeShutdown{};
    std::unique_ptr<BufferLease> upgradeReadLease, upgradeWriteLease;
    std::size_t upgradeReadOffset{}, upgradeWriteSize{};
    bool upgradeWriteClosed{}, upgradeShutdownPending{};
    std::list<Operation*> observers, closeWaiters;
    std::list<Operation*> shutdownObservers;

    explicit Connection(Session& session) : session(session), request(session.request), reactor(*session.reactor), transport(session.endpoint->transport) {}
    void open();
    void readFromSocket();
    void pauseRead();
    void readResult(std::ptrdiff_t count);
    void beginMessage();
    void finishResponse();
    void completeWrite();
    void messageBytes(std::string_view bytes);
    void holdInput(std::string_view bytes);
    void offerRequest();
    void readBody(Operation& operation);
    void completeBodyRead(int status, const void* chunk = nullptr);
    void startResponse(Operation& operation);
    void writeStream(Operation& operation);
    void startUpgrade(Operation& operation);
    void finishUpgrade();
    void readUpgrade(Operation& operation);
    void supplyUpgrade(std::string_view bytes);
    std::size_t copyUpgrade(std::string_view bytes);
    void finishUpgradeRead(int status, int64_t count = 0);
    void writeUpgrade(Operation& operation);
    void finishUpgradeWrite();
    void shutdownUpgrade(Operation& operation);
    void sendRejection(std::string_view wire, int status);
    void pump();
    void pumpTls();
    void queueWrite(std::string_view bytes);
    void queueTcpWrite(const uv_buf_t* buffers, unsigned count);
    void notifyWireReader();
    void notifyWireWriter();
    void sent(int status);
    void shut(int status);
    void finishTcp();
    std::string_view& nextBuffer();
    std::string_view nextChunk();
    void consumeChunk(std::size_t count);
    void observe(Operation& operation);
    void observeShutdown(Operation& operation);
    bool reserveLongLived(Request& message);
    void promote(Request& message);
    void releaseLongLived(Request& message);
    void releaseIncoming();
    void openHttp2();
    void processHttp2();
    void readHttp2(Operation& operation);
    void respondHttp2(Operation& operation);
    void writeHttp2(Operation& operation);
    void finishHttp2(Http2Stream& stream, int status, bool peer);
    void closeMessage(Request& request, int status);
    void drain();
    void setClaimDeadline(Request& request);
    void refreshTimer();
    void expire();
    void beginClose(int status = 0, bool peer = false);
    void finalize();
};

namespace {

void closeRequest(Request& request, bool includeClaimed) {
    auto delivery = request.delivery.load();
    while (delivery < Delivery::Closing && (includeClaimed || delivery != Delivery::Claimed))
        if (request.delivery.compare_exchange_weak(delivery, Delivery::Closing)) {
            request.session->reactor->post<[](Request& request) { if (auto* connection = request.connection) connection->closeMessage(request, EBADF); }>(request);
            return;
        }
}

int claim(Request& request) {
    auto delivery = Delivery::Offered;
    if (request.delivery.compare_exchange_strong(delivery, Delivery::Claimed) || delivery == Delivery::Claimed) return 0;
    return EBADF;
}

void notifyClosed(Session& session) {
    session.request->delivery.store(Delivery::Closed);
    session.endpoint->reactor->post<[](Session& session) { session.endpoint->server->closed(session); }>(session);
}

std::string_view rejection(int status) {
    switch (status) {
        case EPROTO: case EILSEQ: return "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        case ETIMEDOUT: return "HTTP/1.1 408 Request Timeout\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        case EMSGSIZE: return "HTTP/1.1 413 Content Too Large\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        case unsupportedExpectation: return "HTTP/1.1 417 Expectation Failed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        default: return {};
    }
}

}

void Connection::open() {
    auto socket = session.socket;
    if (session.endpoint->requested.load() != Stop::Open) {
        if (!session.wire) net::close(socket);
        releaseIncoming();
        notifyClosed(session);
        delete this;
        return;
    }
    session.connection = request->connection = this;
    require(uv_timer_init(&reactor.loop, &timer) == 0, "cannot initialize connection timer");
    timer.data = this;
    if (session.wire) session.wire->connection = this;
    else {
        require(uv_tcp_init(&reactor.loop, &tcp) == 0, "cannot initialize TCP handle");
        tcp.data = write.data = shutdown.data = this;
        if (auto status = uv_tcp_open(&tcp, socket)) {
            net::close(socket);
            ingressError = statusCode(status);
            beginClose(ingressError);
            return;
        }
        uv_tcp_nodelay(&tcp, 1);
    }
    if (transport) {
        phase = Phase::Handshake;
        if (!(tls = transport->open(session.endpoint->tlsContext))) {
            ingressError = handshakeFailed;
            beginClose(ingressError);
            return;
        }
        tlsBuffers = std::make_unique_for_overwrite<TlsBuffers>();
        auto timeout = session.endpoint->options.handshakeTimeoutMs;
        phaseDue = deadline(session.overload ? std::min(timeout, rejectionTimeoutMs) : timeout, session.acceptedAt);
    } else if (session.wire && session.wire->http2) openHttp2();
    else beginMessage();
    readFromSocket();
    pump();
    refreshTimer();
}

void Connection::readFromSocket() {
    if (readActive || tcpEof || phase == Phase::Closing || !pendingInput.empty() || (tls && inputOffset != inputSize)) return;
    if (phase == Phase::Http2 && !http2->wantsRead()) return;
    if ((phase == Phase::ReadingBody && !bodyReader) || (discardBody && phase != Phase::DrainingTcp)) return;
    if (session.wire) {
        readActive = true;
        notifyWireReader();
        return;
    }
    auto status = uv_read_start(reinterpret_cast<uv_stream_t*>(&tcp), [](uv_handle_t* handle, std::size_t, uv_buf_t* buffer) {
        auto& connection = *static_cast<Connection*>(handle->data);
        *buffer = uv_buf_init(connection.input.data(), static_cast<unsigned>(connection.input.size()));
    }, [](uv_stream_t* stream, std::ptrdiff_t count, const uv_buf_t*) {
        GcCallbackScope gc;
        static_cast<Connection*>(stream->data)->readResult(count);
    });
    if (status) { beginClose(statusCode(status), true); return; }
    readActive = true;
}

void Connection::pauseRead() {
    if (!readActive) return;
    if (!session.wire) uv_read_stop(reinterpret_cast<uv_stream_t*>(&tcp));
    readActive = false;
}

void Connection::readResult(std::ptrdiff_t count) {
    if (!count || phase == Phase::Closing) return;
    if (phase == Phase::DrainingTcp) {
        if (count < 0) beginClose();
        else {
            discarded += static_cast<std::size_t>(count);
            const auto limit = http2 ? http2DrainLimit : static_cast<std::size_t>(session.endpoint->options.maxRequestBytes);
            if (discarded >= limit) beginClose();
        }
        return;
    }
    if (count < 0) {
        readActive = false;
        if (count != UV_EOF) { beginClose(statusCode(static_cast<int>(count)), true); return; }
        tcpEof = true;
        if (!tls && (phase == Phase::Reading || phase == Phase::ReadingBody || phase == Phase::Idle || phase == Phase::Http2)) {
            beginClose(ECONNRESET, true); return;
        }
        if (!tls && phase == Phase::Upgraded && upgradeReader) finishUpgradeRead(-1);
    } else if (tls) {
        inputOffset = 0;
        inputSize = static_cast<std::size_t>(count);
    } else messageBytes({input.data(), static_cast<std::size_t>(count)});
    pump();
}

void Connection::beginMessage() {
    if (session.overload) { sendRejection(overloadResponse, 0); return; }
    phase = Phase::Reading;
    const auto& options = session.endpoint->options;
    request->streamingBody = options.streamRequestBody;
    parser = std::make_unique<RequestParser>(*request, options.maxBodyBytes, options.maxRequestBytes);
    auto time = tls || completedRequests ? now() : session.acceptedAt;
    phaseDue = deadline(options.requestTimeoutMs, time);
    idleDue = deadline(options.idleReadTimeoutMs, time);
    refreshTimer();
}

void Connection::openHttp2() {
    releaseIncoming();
    phase = Phase::Http2;
    phaseDue = deadline(session.endpoint->options.requestTimeoutMs);
    idleDue = claimDue = forever;
    http2 = std::make_unique<h2::Session>(session.endpoint->options, h2::Hooks{
        [](void* data, int32_t id) -> Request* {
            auto& connection = *static_cast<Connection*>(data);
            auto& endpoint = *connection.session.endpoint;
            if (endpoint.requested.load() != Stop::Open) return nullptr;
            if (!reserve(endpoint.http2Short, endpoint.incomingLimit)) return nullptr;
            auto* request = ::new (requestStorage()) Request{
                .session = &connection.session, .connection = &connection, .streamId = id,
            };
            auto time = now();
            connection.streams.emplace(id, Http2Stream{
                .request = request, .root = lyraGcRootCreate(request),
                .requestDue = deadline(endpoint.options.requestTimeoutMs, time), .idleDue = deadline(endpoint.options.idleReadTimeoutMs, time),
            });
            connection.phaseDue = connection.idleDue = forever;
            return request;
        },
        [](void* data, Request& request) { static_cast<Connection*>(data)->streams.at(request.streamId).ready = true; },
        [](void* data, Request& request) { static_cast<Connection*>(data)->streams.at(request.streamId).changed = true; },
        [](void* data, Request& request, int status, bool peer) {
            auto& stream = static_cast<Connection*>(data)->streams.at(request.streamId);
            stream.closed = true;
            stream.status = status;
            stream.peer = peer;
        },
    }, this);
    if (session.overload) http2->drain();
    processHttp2();
}

void Connection::finishHttp2(Http2Stream& stream, int status, bool peer) {
    auto& message = *stream.request;
    message.connection = nullptr;
    if (peer) markPeerLost(message);
    if (!message.bodyError && status) message.bodyError = status;
    message.delivery.store(Delivery::Closed);
    if (message.capacity != RequestCapacity::Long) session.endpoint->http2Short.fetch_sub(1, std::memory_order_relaxed);
    releaseLongLived(message);
    session.endpoint->reactor->post<[](Request& message) { message.session->endpoint->server->released(message); }>(message);
    if (stream.reader) finish(*stream.reader, message.bodyError);
    if (stream.writer) finish(*stream.writer, status);
    for (auto* observer : stream.observers) finish(*observer, message.peerLost.load());
    for (auto* observer : stream.shutdownObservers) finish(*observer);
    for (auto* close : stream.closes) finish(*close);
    lyraGcRootDrop(stream.root);
}

void Connection::processHttp2() {
    if (processingHttp2 || phase != Phase::Http2) return;
    processingHttp2 = true;
    for (auto iterator = streams.begin(); iterator != streams.end();) {
        auto& stream = iterator->second;
        if (stream.closed) {
            finishHttp2(stream, stream.status, stream.peer);
            iterator = streams.erase(iterator);
            continue;
        }
        auto& message = *stream.request;
        if (stream.changed) stream.idleDue = stream.reader || !message.streamingBody ? deadline(session.endpoint->options.idleReadTimeoutMs) : forever;
        if (http2->inputComplete(message)) stream.requestDue = stream.idleDue = forever;
        if (stream.ready) {
            stream.ready = false;
            if (session.endpoint->requested.load() == Stop::Open)
                session.endpoint->reactor->post<[](Request& message) { message.session->endpoint->server->offer(message); }>(message);
            else http2->reset(message, EBADF);
        }
        stream.changed = false;
        if (stream.reader) {
            auto result = http2->read(message);
            if (result.state != h2::ReadState::Pending) {
                auto* operation = std::exchange(stream.reader, nullptr);
                stream.idleDue = forever;
                if (lyraNativeTryComplete(operation->task, box(box(BodyRead{result.status, result.bytes})))) operation->task = nullptr;
                else { finish(*operation, ECANCELED); http2->reset(message, ECANCELED); }
            }
        }
        if (stream.writer) if (auto status = http2->takeWriteCompletion(message)) {
            auto* operation = std::exchange(stream.writer, nullptr);
            stream.writeDue = forever;
            if (!*status && operation->kind == OperationKind::StartStream) {
                if (message.capacity == RequestCapacity::StartingLong) promote(message);
                if (lyraNativeTryComplete(operation->task, box<int64_t>(0), requestCloseTask(message))) operation->task = nullptr;
                else { finish(*operation, ECANCELED); http2->reset(message, ECANCELED); }
            } else finish(*operation, *status);
        }
        ++iterator;
    }
    processingHttp2 = false;
    if (auto status = http2->status()) { beginClose(status, true); return; }
    if (http2->finished()) {
        phase = Phase::EndingTls;
        phaseDue = deadline(session.endpoint->options.writeTimeoutMs);
        idleDue = forever;
    } else if (streams.empty() && phaseDue == forever && idleDue == forever)
        idleDue = deadline(session.endpoint->options.keepAliveTimeoutMs);
    refreshTimer();
}

void Connection::readHttp2(Operation& operation) {
    auto& message = *operation.request;
    auto& stream = streams.at(message.streamId);
    if (!message.streamingBody) { finish(operation, EINVAL); return; }
    if (message.bodyError) { finish(operation, message.bodyError); return; }
    if (message.delivery.load() >= Delivery::Closing) { finish(operation, EBADF); return; }
    if (stream.reader) { finish(operation, EBUSY); return; }
    if (auto status = claim(message)) { finish(operation, status); return; }
    stream.reader = &operation;
    stream.idleDue = deadline(session.endpoint->options.idleReadTimeoutMs);
    processHttp2();
    pump();
}

void Connection::respondHttp2(Operation& operation) {
    auto& message = *operation.request;
    auto& stream = streams.at(message.streamId);
    if (message.delivery.load() >= Delivery::Closing) { finish(operation, EBADF); return; }
    if (stream.writer || stream.reader || stream.responding) { finish(operation, EBUSY); return; }
    if (auto status = claim(message)) { finish(operation, status); return; }
    const bool startStream = operation.kind == OperationKind::StartStream;
    const bool streaming = startStream && text(message.method) != "HEAD";
    if (streaming && !reserveLongLived(message)) { finish(operation, longLivedLimit); return; }
    auto status = http2->respond(message, operation.argument, operation.mediaType, operation.body, *operation.headers, startStream);
    if (status) {
        if (streaming) releaseLongLived(message);
        finish(operation, status);
        return;
    }
    stream.responding = true;
    stream.writer = &operation;
    stream.writeDue = deadline(session.endpoint->options.writeTimeoutMs);
    processHttp2();
    pump();
}

void Connection::writeHttp2(Operation& operation) {
    auto& message = *operation.request;
    auto& stream = streams.at(message.streamId);
    if (message.delivery.load() >= Delivery::Closing) { finish(operation, EBADF); return; }
    if (stream.writer) { finish(operation, EBUSY); return; }
    auto status = http2->write(message, operation.body, operation.argument != 0, operation.headers);
    if (status) { finish(operation, status); return; }
    stream.writer = &operation;
    stream.writeDue = deadline(session.endpoint->options.writeTimeoutMs);
    processHttp2();
    pump();
}

void Connection::closeMessage(Request& message, int status) {
    if (!http2) { beginClose(status); return; }
    http2->reset(message, status);
    processHttp2();
    pump();
}

void Connection::setClaimDeadline(Request& message) {
    if (http2) streams.at(message.streamId).claimDue = message.offerExpires;
    else claimDue = message.offerExpires;
}

void Connection::drain() {
    if (session.endpoint->requested.load() == Stop::Close) { beginClose(EBADF); return; }
    if (http2) {
        http2->drain();
        for (auto& [id, stream] : streams) {
            if (stream.request->delivery.load() != Delivery::Claimed) http2->reset(*stream.request, EBADF);
            else for (auto* observer : std::exchange(stream.shutdownObservers, {})) finish(*observer, 1);
        }
        processHttp2();
        pump();
    } else if (request->delivery.load() != Delivery::Claimed) beginClose(EBADF);
    else for (auto* observer : std::exchange(shutdownObservers, {})) finish(*observer, 1);
}

void Connection::holdInput(std::string_view bytes) {
    require(pendingInput.size() + bytes.size() <= readChunk, "HTTP input exceeded its read window");
    pendingInput.append(bytes);
    pauseRead();
}

void Connection::offerRequest() {
    session.endpoint->reactor->post<[](Request& request) { request.session->endpoint->server->offer(request); }>(*request);
}

void Connection::messageBytes(std::string_view bytes) {
    if (phase == Phase::Upgraded) { supplyUpgrade(bytes); return; }
    if (http2) {
        if (auto status = http2->feed(bytes)) { beginClose(status, true); return; }
        processHttp2();
        if (phase == Phase::Http2 && !http2->wantsRead()) pauseRead();
        return;
    }
    if (phase == Phase::Idle) beginMessage();
    const auto readingBody = phase == Phase::ReadingBody;
    if (phase != Phase::Reading && !readingBody) {
        if (discardBody || ingressError || session.overload) {
            discarded += bytes.size();
            if (discarded > static_cast<std::size_t>(session.endpoint->options.maxRequestBytes)) beginClose();
            return;
        }
        if (phase == Phase::Ready || phase == Phase::StreamReady || phase == Phase::Writing) holdInput(bytes);
        return;
    }
    if (auto status = parser->feed(bytes)) { sendRejection(rejection(status), status); return; }
    bytes.remove_prefix(parser->consumed);
    if (parser->headersPaused) {
        phase = Phase::ReadingBody;
        idleDue = forever;
        holdInput(bytes);
        refreshTimer();
        offerRequest();
        return;
    }
    const void* chunk = nullptr;
    if (readingBody && !parser->body.empty()) {
        chunk = lyraStringFromBytes(parser->body.data(), parser->body.size());
        parser->body.clear();
    }
    if (!parser->complete) {
        idleDue = deadline(session.endpoint->options.idleReadTimeoutMs);
        if (chunk) {
            idleDue = forever;
            pauseRead();
            completeBodyRead(0, chunk);
        }
        refreshTimer();
        return;
    }
    parser.reset();
    phase = Phase::Ready;
    phaseDue = idleDue = forever;
    if (!bytes.empty()) holdInput(bytes);
    refreshTimer();
    if (readingBody) completeBodyRead(0, chunk);
    else offerRequest();
}

void Connection::readBody(Operation& operation) {
    if (http2) { readHttp2(operation); return; }
    if (!request->streamingBody) { finish(operation, EINVAL); return; }
    if (request->bodyError) { finish(operation, request->bodyError); return; }
    if (request->delivery.load() >= Delivery::Closing) { finish(operation, EBADF); return; }
    if (phase != Phase::Ready && phase != Phase::ReadingBody) { finish(operation, EBADF); return; }
    if (bodyReader) { finish(operation, EBUSY); return; }
    if (auto status = claim(*request)) { finish(operation, status); return; }
    if (phase == Phase::Ready) { finish(operation); return; }
    bodyReader = &operation;
    if (now() >= phaseDue) { sendRejection(rejection(ETIMEDOUT), ETIMEDOUT); pump(); return; }
    idleDue = deadline(session.endpoint->options.idleReadTimeoutMs);
    parser->resumeBody();
    auto buffered = std::move(pendingInput);
    pendingInput.clear();
    if (!buffered.empty()) messageBytes(buffered);
    readFromSocket();
    refreshTimer();
    pump();
}

void Connection::completeBodyRead(int status, const void* chunk) {
    auto& reader = *bodyReader;
    if (!lyraNativeTryComplete(reader.task, box(box(BodyRead{status, chunk})))) { beginClose(ECANCELED); return; }
    reader.task = nullptr;
    bodyReader = nullptr;
}

void Connection::startResponse(Operation& operation) {
    if (http2) { respondHttp2(operation); return; }
    if (response && phase != Phase::Closing) { finish(operation, EBUSY); return; }
    if (bodyReader) { finish(operation, EBUSY); return; }
    auto unread = phase == Phase::ReadingBody;
    if ((phase != Phase::Ready && !unread) || request->delivery.load() >= Delivery::Closing) { finish(operation, EBADF); return; }
    const bool stream = operation.kind == OperationKind::StartStream;
    const bool chunked = stream && !request->http10;
    if (operation.headers->trailerNames && !chunked) { finish(operation, EINVAL); return; }
    const bool persistent = !unread && !request->upgradeRequested && request->keepAlive && (!stream || chunked) && session.endpoint->options.keepAliveTimeoutMs != 0 &&
        (!session.endpoint->options.maxRequestsPerConnection || completedRequests + 1 < static_cast<std::size_t>(session.endpoint->options.maxRequestsPerConnection)) &&
        session.endpoint->requested.load() == Stop::Open && !tcpEof;
    if (auto status = formatResponse(responseHead, operation.argument, operation.mediaType, operation.body, *operation.headers, persistent, chunked, stream)) {
        finish(operation, status);
        return;
    }
    if (auto status = claim(*request)) { finish(operation, status); return; }
    if (stream && text(request->method) != "HEAD" && !reserveLongLived(*request)) {
        finish(operation, longLivedLimit);
        return;
    }
    gcWrite(request);
    request->responseTrailerNames = operation.headers->trailerNames;
    if (unread) {
        discardBody = true;
        parser.reset();
        discarded = pendingInput.size();
        pendingInput.clear();
        pauseRead();
    }
    request->keepAlive = persistent;
    response = &operation;
    outgoingHead = responseHead;
    if (text(request->method) != "HEAD") outgoingBody = text(operation.body);
    phase = Phase::Writing;
    phaseDue = deadline(session.endpoint->options.writeTimeoutMs);
    refreshTimer();
    pump();
}

void Connection::startUpgrade(Operation& operation) {
    if (http2 || request->http10) { finish(operation, ENOTSUP); return; }
    if (response || bodyReader) { finish(operation, EBUSY); return; }
    if (phase != Phase::Ready || request->delivery.load() >= Delivery::Closing) { finish(operation, EBADF); return; }
    if (auto status = formatUpgrade(responseHead, *request, operation.mediaType, *operation.headers)) { finish(operation, status); return; }
    if (auto status = claim(*request)) { finish(operation, status); return; }
    if (!reserveLongLived(*request)) { finish(operation, longLivedLimit); return; }
    response = &operation;
    outgoingHead = responseHead;
    phase = Phase::Writing;
    phaseDue = deadline(session.endpoint->options.writeTimeoutMs);
    pauseRead();
    refreshTimer();
    pump();
}

void Connection::finishUpgrade() {
    promote(*request);
    auto* cleanup = requestCloseTask(*request);
    GcNativeRoots keep(cleanup);
    if (!lyraNativeTryComplete(response->task, box<int64_t>(0), cleanup, response->scope)) {
        beginClose(ECANCELED);
        return;
    }
    response->task = nullptr;
    response = nullptr;
    phase = Phase::Upgraded;
    phaseDue = idleDue = claimDue = forever;
    refreshTimer();
    readFromSocket();
}

void Connection::readUpgrade(Operation& operation) {
    if (phase != Phase::Upgraded) { finish(operation, EBADF); return; }
    if (upgradeReader) { finish(operation, EBUSY); return; }
    if (!operation.bytes->size) { finish(operation); return; }
    auto lease = std::make_unique<BufferLease>(*operation.bytes, true);
    if (!*lease) { finish(operation, EBUSY); return; }
    upgradeReader = &operation;
    upgradeReadLease = std::move(lease);
    if (!pendingInput.empty()) {
        auto count = copyUpgrade(std::string_view(pendingInput).substr(upgradeReadOffset));
        upgradeReadOffset += count;
        if (upgradeReadOffset == pendingInput.size()) {
            pendingInput.clear();
            upgradeReadOffset = 0;
        }
        finishUpgradeRead(0, count);
    } else if (tls ? tlsReadEnded : tcpEof) finishUpgradeRead(-1);
    readFromSocket();
    pump();
}

std::size_t Connection::copyUpgrade(std::string_view bytes) {
    auto count = std::min(bytes.size(), upgradeReader->bytes->size);
    std::memcpy(upgradeReadLease->writableData(), bytes.data(), count);
    return count;
}

void Connection::supplyUpgrade(std::string_view bytes) {
    if (!upgradeReader) { holdInput(bytes); return; }
    auto count = copyUpgrade(bytes);
    if (count < bytes.size()) holdInput(bytes.substr(count));
    finishUpgradeRead(0, count);
}

void Connection::finishUpgradeRead(int status, int64_t count) {
    upgradeReadLease.reset();
    finishUpgradeTransfer(*std::exchange(upgradeReader, nullptr), status, count);
}

void Connection::writeUpgrade(Operation& operation) {
    if (phase != Phase::Upgraded || upgradeWriteClosed) { finish(operation, EBADF); return; }
    if (upgradeWriter || upgradeShutdown) { finish(operation, EBUSY); return; }
    if (!operation.bytes->size) { finish(operation); return; }
    auto lease = std::make_unique<BufferLease>(*operation.bytes, false);
    if (!*lease) { finish(operation, EBUSY); return; }
    upgradeWriteSize = std::min(operation.bytes->size, writeChunk);
    outgoingBody = {lease->data(), upgradeWriteSize};
    upgradeWriter = &operation;
    upgradeWriteLease = std::move(lease);
    phaseDue = deadline(session.endpoint->options.writeTimeoutMs);
    refreshTimer();
    pump();
}

void Connection::finishUpgradeWrite() {
    upgradeWriteLease.reset();
    phaseDue = forever;
    refreshTimer();
    finishUpgradeTransfer(*std::exchange(upgradeWriter, nullptr), 0, upgradeWriteSize);
}

void Connection::shutdownUpgrade(Operation& operation) {
    if (phase != Phase::Upgraded) { finish(operation, EBADF); return; }
    if (upgradeWriteClosed) { finish(operation); return; }
    if (upgradeWriter || upgradeShutdown) { finish(operation, EBUSY); return; }
    upgradeShutdown = &operation;
    phaseDue = deadline(session.endpoint->options.writeTimeoutMs);
    refreshTimer();
    pump();
}

void Connection::writeStream(Operation& operation) {
    if (http2) { writeHttp2(operation); return; }
    if (request->delivery.load() >= Delivery::Closing) { finish(operation, EBADF); return; }
    if (phase != Phase::StreamReady) {
        finish(operation, phase == Phase::Writing && response && response->kind != OperationKind::Respond ? EBUSY : EBADF);
        return;
    }
    const auto content = text(operation.body);
    const auto final = operation.argument != 0;
    if (!final && content.empty()) { finish(operation); return; }
    if (auto status = validateResponseTrailers(*request, operation.headers)) { finish(operation, status); return; }
    response = &operation;
    responseHead.clear();
    if (text(request->method) != "HEAD") {
        if (request->http10) outgoingBody = content;
        else if (final) {
            responseHead = "0\r\n";
            if (operation.headers) appendResponseFields(responseHead, *operation.headers);
            responseHead.append("\r\n");
        }
        else {
            char count[2 * sizeof(std::size_t)];
            auto [end, error] = std::to_chars(count, count + sizeof(count), content.size(), 16);
            require(error == std::errc{}, "cannot format HTTP chunk length");
            responseHead.assign(count, end);
            responseHead.append("\r\n");
            outgoingBody = content;
            outgoingTail = "\r\n";
        }
    }
    outgoingHead = responseHead;
    phase = Phase::Writing;
    phaseDue = deadline(session.endpoint->options.writeTimeoutMs);
    refreshTimer();
    pump();
}

void Connection::sendRejection(std::string_view wire, int status) {
    if (phase == Phase::ReadingBody) request->bodyError = status;
    ingressError = status;
    parser.reset();
    pendingInput.clear();
    if (wire.empty()) { beginClose(status); return; }
    phase = Phase::Writing;
    outgoingHead = wire;
    phaseDue = deadline(std::min(session.endpoint->options.writeTimeoutMs, rejectionTimeoutMs));
    idleDue = forever;
    refreshTimer();
}

std::string_view& Connection::nextBuffer() {
    if (!outgoingHead.empty()) return outgoingHead;
    if (!outgoingBody.empty()) return outgoingBody;
    return outgoingTail;
}

std::string_view Connection::nextChunk() {
    return nextBuffer().substr(0, writeChunk);
}

void Connection::consumeChunk(std::size_t count) {
    nextBuffer().remove_prefix(count);
}

void Connection::queueWrite(std::string_view bytes) {
    if (phase == Phase::Http2) {
        wireDue = deadline(session.endpoint->options.writeTimeoutMs);
        refreshTimer();
    }
    if (session.wire) {
        writePending = true;
        session.wire->output = bytes;
        notifyWireWriter();
        return;
    }
    auto buffer = uv_buf_init(const_cast<char*>(bytes.data()), static_cast<unsigned>(bytes.size()));
    queueTcpWrite(&buffer, 1);
}

void Connection::queueTcpWrite(const uv_buf_t* buffers, unsigned count) {
    writePending = true;
    auto status = uv_write(&write, reinterpret_cast<uv_stream_t*>(&tcp), buffers, count, [](uv_write_t* write, int status) {
        GcCallbackScope gc;
        static_cast<Connection*>(write->data)->sent(status);
    });
    if (status) { writePending = false; beginClose(statusCode(status), true); }
}

void Connection::sent(int status) {
    writePending = false;
    wireDue = forever;
    if (phase == Phase::Closing) return;
    if (status) beginClose(statusCode(status), true);
    else {
        if (!tls && http2WriteBytes) {
            http2->consumeOutput(std::exchange(http2WriteBytes, 0));
            processHttp2();
        }
        pump();
    }
}

void Connection::notifyWireReader() {
    auto& wire = *session.wire;
    if (!readActive || wire.reading || !wire.reader) return;
    wire.reading = true;
    finish(*std::exchange(wire.reader, nullptr));
}

void Connection::notifyWireWriter() {
    auto& wire = *session.wire;
    if ((!wire.halfClose && wire.output.empty()) || !wire.writer) return;
    auto& operation = *std::exchange(wire.writer, nullptr);
    auto* bytes = lyraStringFromBytes(wire.output.data(), wire.output.size());
    GcNativeRoots keep(bytes);
    auto* result = box(BodyRead{wire.halfClose ? 1 : 0, bytes});
    GcNativeRoots published(result);
    lyraNativeComplete(std::exchange(operation.task, nullptr), box(result));
}

void Connection::finishTcp() {
    if (phase == Phase::Upgraded) upgradeShutdownPending = true;
    else phase = Phase::EndingTcp;
    if (session.wire) {
        session.wire->halfClose = true;
        notifyWireWriter();
        return;
    }
    auto status = uv_shutdown(&shutdown, reinterpret_cast<uv_stream_t*>(&tcp), [](uv_shutdown_t* shutdown, int status) {
        GcCallbackScope gc;
        static_cast<Connection*>(shutdown->data)->shut(status);
    });
    if (status) beginClose(statusCode(status), true);
}

void Connection::shut(int status) {
    if (phase == Phase::Closing) return;
    if (phase == Phase::Upgraded) {
        if (status) { beginClose(statusCode(status), true); return; }
        upgradeWriteClosed = true;
        upgradeShutdownPending = false;
        phaseDue = forever;
        refreshTimer();
        finish(*std::exchange(upgradeShutdown, nullptr));
        pump();
        return;
    }
    if (!status && (http2 || ingressError || discardBody) && !tcpEof) {
        phase = Phase::DrainingTcp;
        phaseDue = deadline(tcpDrainTimeoutMs);
        idleDue = forever;
        inputOffset = inputSize = 0;
        refreshTimer();
        readFromSocket();
    } else beginClose(statusCode(status), status != 0);
}

void Connection::finishResponse() {
    auto& endpoint = *session.endpoint;
    const bool reusable = response && request->keepAlive && !tcpEof && !tlsReadEnded && endpoint.requested.load() == Stop::Open;
    if (!reusable || (!session.incoming && !reserve(endpoint.incoming, endpoint.incomingLimit))) {
        if (tls) phase = Phase::EndingTls;
        else finishTcp();
        return;
    }
    session.incoming = true;
    auto* completed = request;
    auto* operation = std::exchange(response, nullptr);
    completed->connection = nullptr;
    completed->delivery.store(Delivery::Closed);
    if (!completed->servingScope.load()) {
        // A managed request releases its slot when the serving task finishes cleanup.
        endpoint.reactor->post<[](Request& request) { request.session->endpoint->server->released(request); }>(*completed);
    }
    releaseLongLived(*completed);
    auto pendingObservers = std::move(observers);
    for (auto* observer : pendingObservers) finish(*observer);
    for (auto* observer : std::exchange(shutdownObservers, {})) finish(*observer);
    ++completedRequests;
    gcWrite(&session);
    request = session.request = ::new (requestStorage()) Request{.session = &session, .connection = this};
    phase = Phase::Idle;
    phaseDue = deadline(session.endpoint->options.keepAliveTimeoutMs);
    idleDue = claimDue = forever;
    auto buffered = std::move(pendingInput);
    pendingInput.clear();
    finish(*operation);
    refreshTimer();
    if (!buffered.empty()) messageBytes(buffered);
    readFromSocket();
}

void Connection::completeWrite() {
    if (response && response->kind == OperationKind::Upgrade) { finishUpgrade(); return; }
    if (!response || response->kind == OperationKind::Respond || (response->kind == OperationKind::WriteStream && response->argument)) {
        finishResponse();
        return;
    }
    if (response->kind == OperationKind::StartStream) {
        if (request->capacity == RequestCapacity::Short) { finishResponse(); return; }
        promote(*request);
        if (!lyraNativeTryComplete(response->task, box<int64_t>(0), requestCloseTask(*request))) {
            beginClose(ECANCELED);
            return;
        }
        response->task = nullptr;
    } else finish(*response);
    response = nullptr;
    phase = Phase::StreamReady;
    phaseDue = forever;
    refreshTimer();
}

void Connection::pump() {
    if (phase == Phase::Closing || phase == Phase::EndingTcp || phase == Phase::DrainingTcp) return;
    if (!http2 && request->delivery.load() == Delivery::Closing) { beginClose(EBADF); return; }
    if (tls) { pumpTls(); return; }
    if (writePending) return;
    if (phase == Phase::Http2) {
        auto bytes = http2->output();
        processHttp2();
        if (phase == Phase::Http2 && !bytes.empty()) {
            http2WriteBytes = bytes.size();
            queueWrite(bytes);
        }
        return;
    }
    if (phase == Phase::Upgraded) {
        if (upgradeWriter) {
            auto bytes = nextChunk();
            if (bytes.empty()) finishUpgradeWrite();
            else { consumeChunk(bytes.size()); queueWrite(bytes); }
        } else if (upgradeShutdown && !upgradeShutdownPending) finishTcp();
        return;
    }
    if (phase != Phase::Writing) return;
    if (session.wire) {
        auto bytes = nextChunk();
        if (bytes.empty()) completeWrite();
        else { consumeChunk(bytes.size()); queueWrite(bytes); }
        return;
    }
    // Gather adjacent response parts within one write window.
    std::array<uv_buf_t, 3> buffers;
    unsigned count = 0;
    std::size_t remaining = writeChunk;
    for (auto* part : {&outgoingHead, &outgoingBody, &outgoingTail}) {
        const auto size = std::min(remaining, part->size());
        if (!size) continue;
        buffers[count++] = uv_buf_init(const_cast<char*>(part->data()), static_cast<unsigned>(size));
        part->remove_prefix(size);
        remaining -= size;
    }
    if (count) queueTcpWrite(buffers.data(), count);
    else completeWrite();
}

void Connection::pumpTls() {
    auto flush = [&] {
        auto& buffer = tlsBuffers->ciphertext;
        auto count = transport->flush(tls, buffer.data(), buffer.size());
        if (count) queueWrite({buffer.data(), count});
        return count != 0;
    };
    auto receive = [&] {
        auto& buffer = tlsBuffers->plaintext;
        auto step = transport->read(tls, buffer.data(), buffer.size());
        if (step.progress == TlsProgress::Done) messageBytes({buffer.data(), step.bytes});
        if (step.progress == TlsProgress::End) {
            tlsReadEnded = true;
            if (phase == Phase::Reading || phase == Phase::ReadingBody || phase == Phase::Idle || phase == Phase::Http2) beginClose(ECONNRESET, true);
            else if (phase == Phase::Upgraded && upgradeReader) finishUpgradeRead(-1);
        }
        return step.progress;
    };
    std::size_t stalledInput = SIZE_MAX;
    for (std::size_t stepIndex = 0; stepIndex < 16; ++stepIndex) {
        if (inputOffset != inputSize) inputOffset += transport->feed(tls, input.data() + inputOffset, inputSize - inputOffset);
        if (inputOffset != inputSize && readActive) {
            uv_read_stop(reinterpret_cast<uv_stream_t*>(&tcp));
            readActive = false;
        } else readFromSocket();
        if (phase == Phase::Closing) return;
        if (tcpEof && inputOffset == inputSize && !bioInputEnded) {
            transport->endInput(tls);
            bioInputEnded = true;
        }
        if (writePending || flush()) return;
        if (http2WriteBytes) {
            http2->consumeOutput(std::exchange(http2WriteBytes, 0));
            processHttp2();
            if (phase == Phase::Closing) return;
        }
        TlsProgress progress;
        if (phase == Phase::Handshake) {
            progress = transport->handshake(tls).progress;
            if (progress == TlsProgress::Done) {
                if (transport->http2 && transport->http2(tls)) openHttp2();
                else beginMessage();
            }
            else if (progress == TlsProgress::Failed || progress == TlsProgress::End) {
                ingressError = handshakeFailed;
                beginClose(ingressError, true);
                return;
            }
        } else if (phase == Phase::Http2) {
            auto bytes = http2->output();
            processHttp2();
            if (phase != Phase::Http2) continue;
            if (!bytes.empty()) {
                auto step = transport->write(tls, bytes.data(), bytes.size());
                progress = step.progress;
                tlsWriteRetry = progress == TlsProgress::WantInput || progress == TlsProgress::WantOutput;
                if (progress == TlsProgress::Done) http2WriteBytes = step.bytes;
                if (progress == TlsProgress::End) { beginClose(ECONNRESET, true); return; }
            } else if (!tlsReadEnded && http2->wantsRead()) progress = receive();
            else return;
        } else if (phase == Phase::Idle || phase == Phase::Reading || phase == Phase::ReadingBody || phase == Phase::Ready || phase == Phase::StreamReady) {
            if (tlsReadEnded || !pendingInput.empty() || (phase == Phase::ReadingBody && !bodyReader)) return;
            progress = receive();
        } else if (bioInputEnded && !tlsReadEnded && !tlsWriteRetry && pendingInput.empty()) progress = receive();
        else if (phase == Phase::Writing || (phase == Phase::Upgraded && upgradeWriter)) {
            auto bytes = nextChunk();
            if (bytes.empty()) {
                if (phase == Phase::Upgraded) finishUpgradeWrite();
                else completeWrite();
                continue;
            }
            auto step = transport->write(tls, bytes.data(), bytes.size());
            progress = step.progress;
            tlsWriteRetry = progress == TlsProgress::WantInput || progress == TlsProgress::WantOutput;
            if (progress == TlsProgress::Done) consumeChunk(step.bytes);
            if (progress == TlsProgress::End) { beginClose(ECONNRESET, true); return; }
        } else if (phase == Phase::Upgraded && (!upgradeShutdown || upgradeShutdownPending)) {
            if (tlsReadEnded || !pendingInput.empty()) return;
            progress = receive();
        } else {
            if (tlsShutdownDone) { finishTcp(); return; }
            progress = transport->shutdown(tls).progress;
            tlsShutdownDone = progress == TlsProgress::Done;
        }
        if (phase == Phase::Closing) return;
        if (progress == TlsProgress::Failed) { beginClose(ECONNRESET, true); return; }
        if (flush()) return;
        if (progress == TlsProgress::End && phase == Phase::Ready) return;
        if (progress == TlsProgress::WantOutput) { beginClose(EPROTO, true); return; }
        if (progress == TlsProgress::WantInput) {
            if (inputOffset == inputSize) {
                if (bioInputEnded) beginClose(ECONNRESET, true);
                return;
            }
            if (stalledInput == inputOffset) { beginClose(EPROTO, true); return; }
            stalledInput = inputOffset;
        } else stalledInput = SIZE_MAX;
    }
    if (!pumpQueued) {
        pumpQueued = true;
        reactor.post<[](Session& session) {
            if (auto* connection = session.connection) { connection->pumpQueued = false; connection->pump(); }
        }>(session);
    }
}

void Connection::observe(Operation& operation) {
    if (!validWait(operation.argument)) { finish(operation, -EINVAL); return; }
    if (http2) {
        auto& stream = streams.at(operation.request->streamId);
        if (stream.observers.size() >= 64) { finish(operation, -EBUSY); return; }
        if (operation.expires <= now()) { finish(operation, operation.request->peerLost.load()); return; }
        stream.observers.push_back(&operation);
        refreshTimer();
        return;
    }
    if (observers.size() >= 64) { finish(operation, -EBUSY); return; }
    if (operation.expires <= now()) { finish(operation, request->peerLost.load()); return; }
    observers.push_back(&operation);
    refreshTimer();
}

void Connection::observeShutdown(Operation& operation) {
    if (phase == Phase::Closing || operation.request->delivery.load() >= Delivery::Closing) { finish(operation); return; }
    const auto stop = session.endpoint->requested.load();
    if (stop != Stop::Open) { finish(operation, stop == Stop::Drain); return; }
    auto& waiting = http2 ? streams.at(operation.request->streamId).shutdownObservers : shutdownObservers;
    if (waiting.size() >= 64) { finish(operation, -EBUSY); return; }
    waiting.push_back(&operation);
}

bool Connection::reserveLongLived(Request& message) {
    require(message.capacity == RequestCapacity::Short, "long-lived request was reserved twice");
    auto& endpoint = *session.endpoint;
    if (!http2 && !reserve(endpoint.longConnections, endpoint.longConnectionLimit)) return false;
    if (!reserve(endpoint.longLived, static_cast<std::size_t>(endpoint.options.maxLongLived))) {
        if (!http2) endpoint.longConnections.fetch_sub(1, std::memory_order_relaxed);
        return false;
    }
    message.capacity = RequestCapacity::StartingLong;
    return true;
}

void Connection::promote(Request& message) {
    require(message.capacity == RequestCapacity::StartingLong, "request promoted without a long-lived reservation");
    message.capacity = RequestCapacity::Long;
    if (http2) session.endpoint->http2Short.fetch_sub(1, std::memory_order_relaxed);
    else releaseIncoming();
    session.endpoint->reactor->post<[](Request& request) { request.session->endpoint->server->promoted(request); }>(message);
}

void Connection::releaseLongLived(Request& message) {
    if (std::exchange(message.capacity, RequestCapacity::Short) == RequestCapacity::Short) return;
    auto& endpoint = *session.endpoint;
    endpoint.longLived.fetch_sub(1, std::memory_order_relaxed);
    if (!http2) endpoint.longConnections.fetch_sub(1, std::memory_order_relaxed);
}

void Connection::releaseIncoming() {
    if (!std::exchange(session.incoming, false)) return;
    session.endpoint->incoming.fetch_sub(1, std::memory_order_relaxed);
    session.endpoint->reactor->post<[](Session& session) { session.endpoint->server->incomingReleased(); }>(session);
}

void Connection::refreshTimer() {
    if (phase == Phase::Closing) return;
    auto due = std::min({phaseDue, idleDue, claimDue, wireDue});
    for (auto* operation : observers) due = std::min(due, operation->expires);
    for (const auto& [id, stream] : streams) {
        due = std::min({due, stream.requestDue, stream.idleDue, stream.writeDue, stream.claimDue});
        for (auto* observer : stream.observers) due = std::min(due, observer->expires);
    }
    arm(timer, [](uv_timer_t* timer) { GcCallbackScope gc; static_cast<Connection*>(timer->data)->expire(); }, due);
}

void Connection::expire() {
    auto time = now();
    if (wireDue <= time) { beginClose(ETIMEDOUT); return; }
    if (http2 && phase == Phase::Http2) {
        for (auto& [id, stream] : streams) {
            auto& message = *stream.request;
            for (auto iterator = stream.observers.begin(); iterator != stream.observers.end();) {
                auto& operation = **iterator;
                if (operation.expires > time) { ++iterator; continue; }
                iterator = stream.observers.erase(iterator);
                finish(operation, message.peerLost.load());
            }
            if (stream.claimDue <= time) {
                stream.claimDue = forever;
                auto offered = Delivery::Offered;
                if (message.delivery.compare_exchange_strong(offered, Delivery::Closing)) http2->reset(message, ETIMEDOUT);
            }
            if (std::min({stream.requestDue, stream.idleDue, stream.writeDue}) <= time) {
                stream.requestDue = stream.idleDue = stream.writeDue = forever;
                http2->reset(message, ETIMEDOUT);
            }
        }
        processHttp2();
        pump();
        if (phase == Phase::Closing) return;
    }
    for (auto iterator = observers.begin(); iterator != observers.end();) {
        auto& operation = **iterator;
        if (operation.expires > time) { ++iterator; continue; }
        iterator = observers.erase(iterator);
        finish(operation, request->peerLost.load());
    }
    if (claimDue <= time) {
        claimDue = forever;
        auto offered = Delivery::Offered;
        if (request->delivery.compare_exchange_strong(offered, Delivery::Closing)) { beginClose(ETIMEDOUT); return; }
    }
    if (phaseDue <= time || idleDue <= time) {
        switch (phase) {
            case Phase::Handshake: ingressError = handshakeTimeout; beginClose(ingressError); return;
            case Phase::Idle: beginClose(); return;
            case Phase::Reading: case Phase::ReadingBody: sendRejection(rejection(ETIMEDOUT), ETIMEDOUT); pump(); return;
            default: beginClose(ETIMEDOUT); return;
        }
    }
    refreshTimer();
}

void Connection::beginClose(int status, bool peer) {
    if (phase == Phase::Closing) return;
    auto previous = request->delivery.exchange(Delivery::Closing);
    if (previous == Delivery::Closing && peer) status = EBADF;
    else if (peer) markPeerLost(*request);
    if (peer && !ingressError && (phase == Phase::Reading || phase == Phase::ReadingBody || phase == Phase::Handshake))
        ingressError = phase == Phase::Handshake ? handshakeFailed : status;
    if ((phase == Phase::ReadingBody || bodyReader) && !request->bodyError) request->bodyError = status ? status : EBADF;
    phase = Phase::Closing;
    closeStatus = status;
    peerClosed = peer;
    parser.reset();
    pauseRead();
    uv_timer_stop(&timer);
    closingHandles = session.wire ? 1 : 2;
    auto callback = [](uv_handle_t* handle) {
        GcCallbackScope gc;
        auto& connection = *static_cast<Connection*>(handle->data);
        if (--connection.closingHandles == 0) connection.finalize();
    };
    if (session.wire) {
        auto& wire = *session.wire;
        wire.connection = nullptr;
        wire.output = {};
        writePending = false;
        if (auto* reader = std::exchange(wire.reader, nullptr)) finish(*reader, EBADF);
        if (auto* writer = std::exchange(wire.writer, nullptr)) finish(*writer, EBADF);
    } else uv_close(reinterpret_cast<uv_handle_t*>(&tcp), callback);
    uv_close(reinterpret_cast<uv_handle_t*>(&timer), callback);
}

void Connection::finalize() {
    require(!writePending, "closing TCP stream still owns a write buffer");
    if (http2) {
        http2->abort(closeStatus ? closeStatus : EBADF);
        for (auto& [id, stream] : streams) finishHttp2(stream, stream.status, stream.peer || peerClosed);
        streams.clear();
    }
    if (tls) transport->releaseConnection(tls);
    auto* closed = &session;
    auto* root = lyraGcRootCreate(closed);
    auto pendingObservers = std::move(observers), pendingCloses = std::move(closeWaiters);
    auto pendingShutdown = std::move(shutdownObservers);
    auto* pendingResponse = response;
    auto* pendingBody = bodyReader;
    auto* pendingUpgradeRead = upgradeReader;
    auto* pendingUpgradeWrite = upgradeWriter;
    auto* pendingUpgradeShutdown = upgradeShutdown;
    auto bodyError = request->bodyError;
    auto status = closeStatus;
    auto lost = request->peerLost.load();
    closed->connection = request->connection = nullptr;
    closed->ingressError = ingressError;
    if (!http2) releaseLongLived(*request);
    releaseIncoming();
    delete this;
    notifyClosed(*closed);
    for (auto* operation : pendingObservers) finish(*operation, lost);
    for (auto* operation : pendingShutdown) finish(*operation);
    if (pendingResponse) finish(*pendingResponse, status);
    if (pendingBody) finish(*pendingBody, bodyError);
    if (pendingUpgradeRead) finish(*pendingUpgradeRead, status ? status : EBADF);
    if (pendingUpgradeWrite) finishUpgradeTransfer(*pendingUpgradeWrite, status ? status : EBADF, 0, true);
    if (pendingUpgradeShutdown) finish(*pendingUpgradeShutdown, status ? status : EBADF);
    for (auto* operation : pendingCloses) finish(*operation);
    lyraGcRootDrop(root);
}

int Reactor::initialize() {
    if (auto status = uv_loop_init(&loop)) return status;
    if (auto status = uv_async_init(&loop, &inbox, [](uv_async_t* inbox) { GcCallbackScope gc; static_cast<Reactor*>(inbox->data)->dispatch(); })) {
        uv_loop_close(&loop);
        return status;
    }
    inbox.data = this;
    if (auto status = uv_thread_create(&thread, [](void* data) {
        auto& reactor = *static_cast<Reactor*>(data);
        auto registration = lyraGcEnterWorker();
        [[maybe_unused]] SuppressSigpipe signals;
        { GcBlocking gc; uv_run(&reactor.loop, UV_RUN_DEFAULT); }
        require(uv_loop_close(&reactor.loop) == 0, "reactor loop has unclosed handles");
        lyraGcLeaveWorker(registration);
    }, this)) {
        uv_close(reinterpret_cast<uv_handle_t*>(&inbox), nullptr);
        uv_run(&loop, UV_RUN_DEFAULT);
        uv_loop_close(&loop);
        return status;
    }
    return 0;
}

void Reactor::dispatch() {
    std::array<Command, commandBatch> batch;
    std::size_t count = 0;
    {
        std::lock_guard lock(mutex);
        for (; count < batch.size() && !commands.empty(); ++count) {
            batch[count] = commands.front();
            submissions -= batch[count].submission;
            commands.pop_front();
        }
        if (!commands.empty()) require(uv_async_send(&inbox) == 0, "cannot continue reactor inbox");
    }
    for (std::size_t index = 0; index < count; ++index) {
        auto& command = batch[index];
        command.run(command.data);
        if (command.root) lyraGcRootDrop(command.root);
    }
}

namespace {

void stopReactor(Reactor& reactor) {
    uv_close(reinterpret_cast<uv_handle_t*>(&reactor.inbox), nullptr);
}

Pool::~Pool() { stop(); }

Pool& processPool() {
    static Pool pool;
    return pool;
}

void Pool::stop() {
    for (std::size_t index = 0; index < count; ++index) shards[index].call<[](Reactor& reactor) {
        for (auto* listener : reactor.listeners) {
            listener->endpoint.requested.store(Stop::Close);
            listener->stop(Stop::Close);
        }
    }>(shards[index]);
    {
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return activeListeners == 0; });
    }
    for (std::size_t index = 0; index < count; ++index) shards[index].call<&stopReactor>(shards[index]);
    for (std::size_t index = 0; index < count; ++index) uv_thread_join(&shards[index].thread);
    count = 0;
}

int Pool::start() {
    std::lock_guard lock(mutex);
    if (count) return 0;
    char setting[16];
    std::size_t size = sizeof(setting);
    std::size_t desired;
    auto status = uv_os_getenv("LYRA_HTTP_REACTORS", setting, &size);
    if (status == UV_ENOENT) {
#if UV_VERSION_HEX >= 0x012c00
        desired = std::clamp(uv_available_parallelism(), 1u, 4u);
#else
        uv_cpu_info_t* info;
        int count;
        if (uv_cpu_info(&info, &count)) desired = 1;
        else { desired = std::clamp(count, 1, 4); uv_free_cpu_info(info, count); }
#endif
    } else {
        if (status) return EINVAL;
        auto [end, error] = std::from_chars(setting, setting + size, desired);
        if (error != std::errc{} || end != setting + size || !desired || desired > shards.size()) return EINVAL;
    }
    for (std::size_t index = 0; index < desired; ++index) {
        auto& shard = shards[index];
        shard.pool = this;
        shard.index = index;
        if (auto status = shard.initialize()) {
            for (std::size_t started = 0; started < index; ++started) shards[started].call<&stopReactor>(shards[started]);
            for (std::size_t started = 0; started < index; ++started) uv_thread_join(&shards[started].thread);
            return statusCode(status);
        }
    }
    count = desired;
    return 0;
}

Reactor& Pool::coordinator() {
    std::lock_guard lock(mutex);
    return shards[nextListener++ % count];
}

Reactor& Pool::place() {
    std::lock_guard lock(mutex);
    auto winner = nextConnection % count;
    for (std::size_t offset = 1; offset < count; ++offset) {
        auto candidate = (nextConnection + offset) % count;
        if (loads[candidate] < loads[winner]) winner = candidate;
    }
    nextConnection = (winner + 1) % count;
    ++loads[winner];
    return shards[winner];
}

void Pool::release(Reactor& reactor) {
    std::lock_guard lock(mutex);
    --loads[reactor.index];
}

void Pool::listenerAdded() {
    std::lock_guard lock(mutex);
    ++activeListeners;
}

void Pool::listenerRemoved() {
    std::lock_guard lock(mutex);
    if (--activeListeners == 0) changed.notify_one();
}

bool temporaryExhaustion(int status) { return status == EMFILE || status == ENFILE || status == ENOMEM || status == ENOBUFS; }

int Server::start() {
    auto& reactor = *endpoint.reactor;
    if (!endpoint.external) {
        if (auto status = uv_poll_init_socket(&reactor.loop, &poll, socket)) {
            net::close(socket);
            if (endpoint.transport) endpoint.transport->releaseListener(endpoint.tlsContext);
            lyraGcRootDrop(root);
            delete this;
            return statusCode(status);
        }
        poll.data = this;
    }
    require(uv_timer_init(&reactor.loop, &timer) == 0, "cannot initialize listener timer");
    timer.data = this;
    endpoint.server = this;
    reactor.listeners.insert(this);
    reactor.pool->listenerAdded();
    if (auto status = pollForAccept()) { stop(Stop::Close, status); return status; }
    return 0;
}

int Server::pollForAccept() {
    if (endpoint.external || stopping != Stop::Open) return 0;
    const bool paused = (full() && rejecting) || retryAt != forever;
    if (paused) {
        if (polling) uv_poll_stop(&poll);
        polling = false;
        return 0;
    }
    if (polling) return 0;
    auto status = uv_poll_start(&poll, UV_READABLE, [](uv_poll_t* handle, int status, int events) {
        GcCallbackScope gc;
        auto& server = *static_cast<Server*>(handle->data);
        if (server.stopping != Stop::Open || !server.polling) return;
        if (status) server.stop(Stop::Close, statusCode(status));
        else if (events & UV_READABLE) server.acceptReady();
    });
    polling = status == 0;
    return statusCode(status);
}

void Server::acceptReady() {
    for (std::size_t batch = 0; batch < ingressBatch && endpoint.requested.load() == Stop::Open; ++batch) {
        if (full() && rejecting) break;
        sockaddr_storage address{};
        auto accepted = net::accept(socket, address);
        if (accepted == net::invalidSocket) {
            auto status = net::error();
            if (status == EINTR || status == ECONNABORTED || status == ECONNRESET) continue;
            if (net::retry(status)) break;
            if (temporaryExhaustion(status)) {
                retryMs = retryMs ? std::min<int64_t>(1000, retryMs * 2) : 25;
                retryAt = deadline(retryMs);
                refreshTimer();
                break;
            }
            stop(Stop::Close, status);
            return;
        }
        retryMs = 0;
        const bool overload = connections.size() - rejecting >= endpoint.connectionLimit ||
            !reserve(endpoint.incoming, endpoint.incomingLimit);
        if (overload && rejecting) { net::close(accepted); break; }
        addConnection(accepted, nullptr, overload ? nullptr : peerAddress(address), overload);
    }
    if (endpoint.requested.load() != Stop::Open) applyStop(endpoint);
    else if (auto status = pollForAccept()) stop(Stop::Close, status);
}

bool Server::full() const {
    return endpoint.incoming.load(std::memory_order_relaxed) >= endpoint.incomingLimit ||
        connections.size() - rejecting >= endpoint.connectionLimit;
}

void Server::addConnection(net::Socket socket, Wire* wire, const PeerAddress* peer, bool overload) {
    GcNativeRoots keepPeer(peer);
    auto& reactor = wire ? *endpoint.reactor : endpoint.reactor->pool->place();
    auto* memory = lyraGcAllocTyped<Session, offsetof(Session, endpoint), offsetof(Session, request), offsetof(Session, wire), offsetof(Session, peer)>();
    auto* session = ::new (memory) Session{
        .endpoint = &endpoint, .reactor = &reactor, .wire = wire, .peer = peer, .socket = socket,
        .overload = overload, .incoming = !overload, .acceptedAt = now(),
    };
    GcNativeRoots keep(session);
    session->request = ::new (requestStorage()) Request{.session = session};
    connections.emplace(session, lyraGcRootCreate(session));
    if (overload) rejecting = true;
    if (wire) (new Connection(*session))->open();
    else reactor.post<[](Session& session) { (new Connection(session))->open(); }>(*session);
}

void Server::attach(Operation& operation) {
    pendingWires.push_back(&operation);
    dispatchWires();
}

void Server::dispatchWires() {
    while (!pendingWires.empty() && endpoint.requested.load() == Stop::Open && connections.size() < endpoint.connectionLimit &&
           reserve(endpoint.incoming, endpoint.incomingLimit)) {
        auto* operation = pendingWires.front();
        pendingWires.pop_front();
        auto* result = ::new (wireStorage()) Wire{.endpoint = &endpoint, .http2 = operation->argument != 0};
        GcNativeRoots keep(result);
        const PeerAddress* peer = nullptr;
        if (operation->mediaType) {
            peer = ::new (lyraGcAllocTyped<PeerAddress, offsetof(PeerAddress, host)>())
                PeerAddress{operation->mediaType, operation->peerPort, operation->peerScope};
        }
        addConnection(net::invalidSocket, result, peer, false);
        auto* cleanup = nativeTask({.kind = OperationKind::WireClose, .reactor = endpoint.reactor, .endpoint = &endpoint, .wire = result});
        GcNativeRoots release(cleanup);
        if (lyraNativeTryComplete(operation->task, box(result), cleanup)) operation->task = nullptr;
        else {
            if (result->connection) result->connection->beginClose(ECANCELED);
            finish(*operation, ECANCELED);
        }
    }
}

void Server::offer(Request& request) {
    if (stopping != Stop::Open || request.delivery.load() != Delivery::Pending) return;
    auto position = ready.insert(ready.end(), &request);
    require(requests.emplace(&request, Slot{lyraGcRootCreate(&request), position}).second, "request was offered twice");
    dispatch();
}

bool Server::removeRequest(Request& request, bool handlerFinished) {
    auto entry = requests.find(&request);
    if (entry == requests.end()) return false;
    auto& slot = entry->second;
    if (slot.managed && !handlerFinished) return true;
    auto delivered = slot.issued;
    if (slot.ready != ready.end()) ready.erase(slot.ready);
    if (delivered && !slot.promoted) {
        --issued;
        accepts.released(request);
    }
    lyraGcRootDrop(slot.root);
    requests.erase(entry);
    return delivered;
}

void Server::released(Request& request, bool handlerFinished) {
    removeRequest(request, handlerFinished);
    dispatch();
    maybeFinish();
}

void Server::promoted(Request& request) {
    auto& slot = requests.at(&request);
    require(slot.issued && !slot.promoted, "request was promoted without a short request slot");
    if (slot.managed) {
        slot.promoted = true;
        --issued;
        accepts.released(request);
        dispatch();
    } else released(request, true);
}

void Server::incomingReleased() {
    dispatchWires();
    if (auto status = pollForAccept()) stop(Stop::Close, status);
}

void Server::closed(Session& session) {
    auto entry = connections.find(&session);
    auto delivered = removeRequest(*session.request);
    session.request = nullptr;
    if (session.overload) rejecting = false;
    if (!session.wire) endpoint.reactor->pool->release(*session.reactor);
    lyraGcRootDrop(entry->second);
    connections.erase(entry);
    if (stopping != Stop::Open) { maybeFinish(); return; }
    if (endpoint.requested.load() != Stop::Open) { applyStop(endpoint); return; }
    if (!session.overload && !delivered && session.ingressError) reportRejected(session.ingressError);
    dispatch();
    dispatchWires();
    if (auto status = pollForAccept()) stop(Stop::Close, status);
}

void Server::dispatch() {
    if (endpoint.requested.load() != Stop::Open) { applyStop(endpoint); return; }
    expire(now());
    while (accepts.size() && !ready.empty() && issued < static_cast<std::size_t>(endpoint.options.capacity)) {
        auto* waiter = accepts.dispatchable();
        if (!waiter) break;
        auto& operation = *waiter;
        auto& request = *ready.front();
        auto& slot = requests.at(&request);
        const auto delivery = operation.scoped ? Delivery::Claimed : Delivery::Offered;
        auto pending = Delivery::Pending;
        if (!request.delivery.compare_exchange_strong(pending, delivery)) {
            ready.pop_front();
            slot.ready = ready.end();
            continue;
        }
        accepts.pop(operation);
        auto* cleanup = operation.scoped ? requestCloseTask(request, operation.managedAccept) : nullptr;
        GcNativeRoots keepCleanup(cleanup);
        if (!lyraNativeTryComplete(operation.task, box(&request), cleanup)) {
            auto previous = delivery;
            request.delivery.compare_exchange_strong(previous, Delivery::Pending);
            finish(operation, ECANCELED);
            continue;
        }
        operation.task = nullptr;
        ready.pop_front();
        slot.ready = ready.end();
        slot.issued = true;
        slot.managed = operation.managedAccept;
        ++issued;
        accepts.assigned(operation, request);
        if (delivery == Delivery::Offered) {
            request.offerExpires = deadline(endpoint.options.claimTimeoutMs);
            request.session->reactor->post<[](Request& request) {
                auto* connection = request.connection;
                if (connection && request.delivery.load() == Delivery::Offered) {
                    connection->setClaimDeadline(request);
                    connection->refreshTimer();
                }
            }>(request);
        }
    }
    refreshTimer();
}

void Server::registerAccept(Operation& operation) {
    if (endpoint.requested.load() != Stop::Open || stopping != Stop::Open) { finish(operation, EBADF); return; }
    if (!validWait(operation.argument)) { finish(operation, EINVAL); return; }
    if (accepts.size() >= static_cast<std::size_t>(endpoint.options.capacity)) { finish(operation, EBUSY); return; }
    if (!operation.argument) operation.expires = forever;
    accepts.add(operation);
    dispatch();
    if (!operation.argument && operation.task) {
        accepts.remove(operation);
        finish(operation, ETIMEDOUT);
    }
}

void Server::expire(int64_t time) {
    const auto& manual = accepts.manual();
    for (auto iterator = manual.begin(); iterator != manual.end();) {
        auto& operation = **iterator++;
        if (operation.expires > time) continue;
        accepts.remove(operation);
        finish(operation, ETIMEDOUT);
    }
}

void Server::refreshTimer() {
    if (stopping != Stop::Open) return;
    auto due = retryAt;
    for (auto* operation : accepts.manual()) due = std::min(due, operation->expires);
    arm(timer, [](uv_timer_t* timer) {
        GcCallbackScope gc;
        auto& server = *static_cast<Server*>(timer->data);
        if (server.retryAt <= now()) {
            server.retryAt = forever;
            if (auto status = server.pollForAccept()) { server.stop(Stop::Close, status); return; }
        }
        server.dispatch();
    }, due);
}

void Server::reportRejected(int status) {
    expire(now());
    const auto& manual = accepts.manual();
    auto waiter = std::ranges::find_if(manual, [](const Operation* operation) { return operation->reportRejections; });
    if (waiter == manual.end()) return;
    auto* operation = *waiter;
    accepts.remove(*operation);
    finish(*operation, status);
}

void Server::stop(Stop mode, int error) {
    if (mode <= stopping) return;
    if (mode == Stop::Close) endpoint.requested.store(Stop::Close);
    if (stopping == Stop::Open) {
        uv_timer_stop(&timer);
        if (endpoint.external) listenerClosed = true;
        else {
            uv_poll_stop(&poll);
            polling = false;
            uv_close(reinterpret_cast<uv_handle_t*>(&poll), [](uv_handle_t* handle) {
                GcCallbackScope gc;
                auto& server = *static_cast<Server*>(handle->data);
                net::close(server.socket);
                server.listenerClosed = true;
                server.maybeFinish();
            });
        }
        while (accepts.size()) {
            auto& operation = accepts.front();
            accepts.pop(operation);
            finish(operation, error);
        }
        for (auto* operation : pendingWires) finish(*operation, error);
        pendingWires.clear();
    }
    stopping = mode;
    for (const auto& entry : connections) {
        entry.first->reactor->post<[](Session& session) {
            if (auto* connection = session.connection) connection->drain();
        }>(*entry.first);
    }
    if (stopping == Stop::Drain) {
        arm(timer, [](uv_timer_t* timer) {
            GcCallbackScope gc;
            static_cast<Server*>(timer->data)->stop(Stop::Close);
        }, deadline(endpoint.options.graceMs));
    } else {
        uv_timer_stop(&timer);
        for (auto* operation : std::exchange(drainWaiters, {})) finish(*operation);
    }
    maybeFinish();
}

void Server::maybeFinish() {
    if (!listenerClosed || !connections.empty() || finishing || (stopping == Stop::Drain && !requests.empty())) return;
    finishing = true;
    uv_close(reinterpret_cast<uv_handle_t*>(&timer), [](uv_handle_t* handle) {
        GcCallbackScope gc;
        auto* server = static_cast<Server*>(handle->data);
        auto& endpoint = server->endpoint;
        auto& reactor = *endpoint.reactor;
        if (endpoint.transport) endpoint.transport->releaseListener(endpoint.tlsContext);
        endpoint.server = nullptr;
        auto pendingCloses = std::move(server->closeWaiters);
        auto pendingDrains = std::move(server->drainWaiters);
        auto* root = server->root;
        reactor.listeners.erase(server);
        for (auto& [request, slot] : server->requests) lyraGcRootDrop(slot.root);
        delete server;
        endpoint.stopped.store(true);
        for (auto* operation : pendingCloses) finish(*operation);
        for (auto* operation : pendingDrains) finish(*operation);
        lyraGcRootDrop(root);
        reactor.pool->listenerRemoved();
    });
}

void Operation::start() {
    switch (kind) {
        case OperationKind::Accept:
            if (auto* server = endpoint->server) server->registerAccept(*this);
            else finish(*this, EBADF);
            break;
        case OperationKind::ReadBody:
            if (auto* connection = request->connection) connection->readBody(*this);
            else finish(*this, request->bodyError ? request->bodyError : EBADF);
            break;
        case OperationKind::Respond: case OperationKind::StartStream:
            if (auto* connection = request->connection) connection->startResponse(*this);
            else finish(*this, EBADF);
            break;
        case OperationKind::WriteStream:
            if (auto* connection = request->connection) connection->writeStream(*this);
            else finish(*this, EBADF);
            break;
        case OperationKind::Upgrade:
            if (auto* connection = request->connection) connection->startUpgrade(*this);
            else finish(*this, EBADF);
            break;
        case OperationKind::UpgradeRead:
            if (auto* connection = request->connection) connection->readUpgrade(*this);
            else finish(*this, EBADF);
            break;
        case OperationKind::UpgradeWrite:
            if (auto* connection = request->connection) connection->writeUpgrade(*this);
            else finish(*this, EBADF);
            break;
        case OperationKind::UpgradeShutdown:
            if (auto* connection = request->connection) connection->shutdownUpgrade(*this);
            else finish(*this, EBADF);
            break;
        case OperationKind::Observe:
            if (auto* connection = request->connection) connection->observe(*this);
            else finish(*this, validWait(argument) ? request->peerLost.load() : -EINVAL);
            break;
        case OperationKind::ObserveShutdown:
            if (auto* connection = request->connection) connection->observeShutdown(*this);
            else finish(*this);
            break;
        case OperationKind::CloseRequest: case OperationKind::CloseServing:
            if (auto* connection = request->connection) {
                if (connection->http2) connection->streams.at(request->streamId).closes.push_back(this);
                else connection->closeWaiters.push_back(this);
                connection->closeMessage(*request, EBADF);
            } else finish(*this);
            break;
        case OperationKind::CloseListener:
        case OperationKind::ListenerScope:
            if (auto* server = endpoint->server) {
                server->closeWaiters.push_back(this);
                if (kind == OperationKind::CloseListener) server->stop(Stop::Close);
            } else finish(*this);
            break;
        case OperationKind::DrainListener:
            if (auto* server = endpoint->server; server && server->stopping < Stop::Close) {
                server->drainWaiters.push_back(this);
                auto open = Stop::Open;
                endpoint->requested.compare_exchange_strong(open, Stop::Drain);
                server->stop(endpoint->requested.load());
            } else finish(*this);
            break;
        case OperationKind::WireAttach:
            if (auto* server = endpoint->server; server && endpoint->requested.load() == Stop::Open) server->attach(*this);
            else finish(*this, EBADF);
            break;
        case OperationKind::WireRead:
            if (!wire->connection) { finish(*this, EBADF); break; }
            if (wire->reader || wire->reading) { finish(*this, EBUSY); break; }
            wire->reader = this;
            wire->connection->notifyWireReader();
            break;
        case OperationKind::WireInput: {
            auto* connection = wire->connection;
            if (!connection) { finish(*this, EBADF); break; }
            if (!wire->reading) { finish(*this, EINVAL); break; }
            wire->reading = false;
            auto data = text(body);
            if (data.size() > connection->input.size()) { connection->beginClose(EINVAL); finish(*this, EINVAL); break; }
            if (!data.empty()) {
                std::memcpy(connection->input.data(), data.data(), data.size());
                connection->readResult(static_cast<std::ptrdiff_t>(data.size()));
            }
            if (argument && wire->connection) connection->readResult(argument == 1 ? UV_EOF : UV_ECONNRESET);
            finish(*this);
            break;
        }
        case OperationKind::WireOutput:
            if (!wire->connection) { finish(*this, EBADF); break; }
            if (wire->writer) { finish(*this, EBUSY); break; }
            wire->writer = this;
            wire->connection->notifyWireWriter();
            break;
        case OperationKind::WireSent: {
            auto* connection = wire->connection;
            if (!connection) { finish(*this, EBADF); break; }
            if (std::exchange(wire->halfClose, false)) connection->shut(argument ? UV_ECONNRESET : 0);
            else if (!wire->output.empty()) {
                wire->output = {};
                connection->sent(argument ? UV_ECONNRESET : 0);
            } else { finish(*this, EINVAL); break; }
            finish(*this);
            break;
        }
        case OperationKind::WireClose:
            if (auto* connection = wire->connection) {
                connection->closeWaiters.push_back(this);
                connection->beginClose(ECANCELED);
            } else finish(*this);
            break;
    }
}

void Operation::cancel() {
    if (!task) return;
    switch (kind) {
        case OperationKind::Accept: {
            auto& server = *endpoint->server;
            server.accepts.remove(*this);
            server.refreshTimer();
            finish(*this, ECANCELED);
            break;
        }
        case OperationKind::ReadBody: case OperationKind::Respond: case OperationKind::StartStream: case OperationKind::WriteStream:
        case OperationKind::Upgrade: case OperationKind::UpgradeRead: case OperationKind::UpgradeWrite: case OperationKind::UpgradeShutdown:
            request->connection->closeMessage(*request, ECANCELED);
            break;
        case OperationKind::Observe: {
            auto& connection = *request->connection;
            if (connection.phase == Phase::Closing) break;
            if (connection.http2) connection.streams.at(request->streamId).observers.remove(this);
            else connection.observers.remove(this);
            connection.refreshTimer();
            finish(*this, -ECANCELED);
            break;
        }
        case OperationKind::ObserveShutdown: {
            auto& connection = *request->connection;
            if (connection.http2) connection.streams.at(request->streamId).shutdownObservers.remove(this);
            else connection.shutdownObservers.remove(this);
            finish(*this, -ECANCELED);
            break;
        }
        case OperationKind::WireAttach:
            endpoint->server->pendingWires.remove(this);
            finish(*this, ECANCELED);
            break;
        case OperationKind::ListenerScope: endpoint->server->stop(Stop::Close); break;
        case OperationKind::DrainListener:
            endpoint->server->drainWaiters.remove(this);
            finish(*this);
            break;
        case OperationKind::WireRead:
            if (wire->reader == this) { wire->reader = nullptr; finish(*this, ECANCELED); }
            break;
        case OperationKind::WireOutput:
            if (wire->writer == this) { wire->writer = nullptr; finish(*this, ECANCELED); }
            break;
        default: break;
    }
}

bool validOptions(const ServerOptions& options) {
    auto positive = [](int64_t value) { return value >= 1 && value <= INT_MAX; };
    return positive(options.capacity) && positive(options.requestTimeoutMs) &&
        (options.idleReadTimeoutMs == -1 || positive(options.idleReadTimeoutMs)) && positive(options.writeTimeoutMs) &&
        positive(options.handshakeTimeoutMs) && options.graceMs >= 0 && options.graceMs <= INT_MAX && positive(options.claimTimeoutMs) &&
        positive(options.maxBodyBytes) && positive(options.maxRequestBytes) && options.maxRequestBytes >= options.maxBodyBytes &&
        options.keepAliveTimeoutMs >= 0 && options.keepAliveTimeoutMs <= INT_MAX && options.maxRequestsPerConnection >= 0 &&
        (options.maxRequestsPerConnection == 0 || positive(options.maxRequestsPerConnection)) &&
        options.maxLongLived >= 0 && options.maxLongLived <= INT_MAX &&
        (options.maxConnections == 0 || positive(options.maxConnections)) && positive(options.maxHttp2StreamsPerConnection) &&
        options.handlerParallelism >= 0 && options.handlerParallelism <= 64;
}

void setLimits(Endpoint& endpoint) {
    const auto& options = endpoint.options;
    endpoint.incomingLimit = 2 * static_cast<std::size_t>(options.capacity);
    std::size_t connections = options.maxConnections == 0
        ? endpoint.incomingLimit + static_cast<std::size_t>(options.maxLongLived) : static_cast<std::size_t>(options.maxConnections);
#ifndef _WIN32
    rlimit limit{};
    if (!getrlimit(RLIMIT_NOFILE, &limit) && limit.rlim_cur != RLIM_INFINITY) {
        const auto available = limit.rlim_cur > 32 ? limit.rlim_cur - 32 : std::max<rlim_t>(1, limit.rlim_cur / 2);
        connections = std::min<std::size_t>(connections, available);
    }
#endif
    endpoint.connectionLimit = connections;
    endpoint.longConnectionLimit = connections - std::min(connections, endpoint.incomingLimit);
}

}

}

using namespace lyraRuntime::http;
namespace net = lyraRuntime::net;

extern "C" const ServerOptions* lyraHttpOptions(int64_t capacity, int64_t requestTimeoutMs, int64_t idleReadTimeoutMs,
    int64_t writeTimeoutMs, int64_t handshakeTimeoutMs, int64_t graceMs, int64_t claimTimeoutMs,
    int64_t maxBodyBytes, int64_t maxRequestBytes, int64_t keepAliveTimeoutMs, int64_t maxRequestsPerConnection,
    uint8_t streamRequestBody, uint8_t enableHttp2, int64_t maxLongLived, int64_t maxConnections, int64_t maxHttp2StreamsPerConnection,
    int64_t handlerParallelism) {
    return ::new (lyraGcAllocAtomic(sizeof(ServerOptions))) ServerOptions{
        capacity, requestTimeoutMs, idleReadTimeoutMs, writeTimeoutMs, handshakeTimeoutMs, graceMs, claimTimeoutMs,
        maxBodyBytes, maxRequestBytes, keepAliveTimeoutMs, maxRequestsPerConnection, streamRequestBody != 0, enableHttp2 != 0,
        maxLongLived, maxConnections, maxHttp2StreamsPerConnection, handlerParallelism,
    };
}

extern "C" void* lyraHttpListenFailure(int64_t status, const void* detail) {
    return ::new (endpointStorage()) Endpoint{.status = static_cast<int>(status), .detail = detail};
}

extern "C" void* lyraHttpListenWithTransport(const void* host, int64_t port, const ServerOptions* options,
    const Transport* transport, void* state) {
    auto fail = [&](int status, std::string_view detail = {}) {
        if (transport) transport->releaseListener(state);
        return lyraHttpListenFailure(status, detail.empty() ? nullptr : lyraStringFromBytes(detail.data(), detail.size()));
    };
    if (!validOptions(*options)) return fail(EINVAL, "invalid HTTP server options");
    auto hostText = text(host);
    if (port < 0 || port > UINT16_MAX || hostText.empty() || hostText.find('\0') != hostText.npos) return fail(EINVAL);
    std::string name(hostText);
    sockaddr_in address4{};
    sockaddr_in6 address6{};
    sockaddr* address;
    net::AddressLength length;
    if (uv_ip4_addr(name.c_str(), static_cast<int>(port), &address4) == 0) {
        address = reinterpret_cast<sockaddr*>(&address4);
        length = sizeof(address4);
    } else if (uv_ip6_addr(name.c_str(), static_cast<int>(port), &address6) == 0) {
        address = reinterpret_cast<sockaddr*>(&address6);
        length = sizeof(address6);
    } else return fail(EINVAL);
    auto family = address->sa_family;
    auto descriptor = net::open(family);
    if (descriptor == net::invalidSocket) return fail(net::error());
    constexpr int enabled = 1;
    auto option = reinterpret_cast<const char*>(&enabled);
#ifdef _WIN32
    constexpr int bindOption = SO_EXCLUSIVEADDRUSE;
#else
    constexpr int bindOption = SO_REUSEADDR;
#endif
    if (setsockopt(descriptor, SOL_SOCKET, bindOption, option, sizeof(enabled)) ||
        (family == AF_INET6 && setsockopt(descriptor, IPPROTO_IPV6, IPV6_V6ONLY, option, sizeof(enabled))) ||
        ::bind(descriptor, address, length) || ::listen(descriptor, SOMAXCONN) || ::getsockname(descriptor, address, &length)) {
        auto status = net::error();
        net::close(descriptor);
        return fail(status);
    }
    auto bound = ntohs(family == AF_INET ? address4.sin_port : address6.sin6_port);
    auto* endpoint = ::new (endpointStorage()) Endpoint{
        .options = *options, .transport = transport, .tlsContext = state, .port = bound,
    };
    setLimits(*endpoint);
    lyraRuntime::GcNativeRoots roots(endpoint);
    auto& pool = processPool();
    if (transport) {
        static const auto lateShutdown = std::atexit([] { processPool().stop(); });
        if (lateShutdown != 0) { net::close(descriptor); return fail(ENOMEM, "cannot register TLS reactor shutdown"); }
    }
    if (auto status = pool.start()) {
        net::close(descriptor);
        return fail(status, status == EINVAL ? "LYRA_HTTP_REACTORS must be an integer from 1 to 64" : "cannot start HTTP reactor pool");
    }
    endpoint->reactor = &pool.coordinator();
    struct Setup { Endpoint& endpoint; net::Socket socket; int status{}; } setup{*endpoint, descriptor};
    endpoint->reactor->call<[](Setup& setup) { setup.status = (new Server(setup.endpoint, setup.socket))->start(); }>(setup);
    endpoint->status = setup.status;
    return endpoint;
}

extern "C" void* lyraHttpListen(const void* host, int64_t port, const ServerOptions* options) {
    return lyraHttpListenWithTransport(host, port, options, nullptr, nullptr);
}
extern "C" Endpoint* lyraHttpExternalListener(const ServerOptions* options) {
    auto* endpoint = ::new (endpointStorage()) Endpoint{.options = *options, .external = true};
    lyraRuntime::GcNativeRoots keep(endpoint);
    if (!validOptions(*options)) { endpoint->status = EINVAL; return endpoint; }
    setLimits(*endpoint);
    auto& pool = processPool();
    if (auto status = pool.start()) { endpoint->status = status; return endpoint; }
    endpoint->reactor = &pool.coordinator();
    endpoint->reactor->call<[](Endpoint& endpoint) { endpoint.status = (new Server(endpoint, net::invalidSocket))->start(); }>(*endpoint);
    return endpoint;
}

extern "C" LyraTask* lyraHttpWireAttach(Endpoint* endpoint, uint8_t http2, const void* host, int64_t port, int64_t scope) {
    return nativeTask({.kind = OperationKind::WireAttach, .reactor = endpoint->reactor, .endpoint = endpoint,
        .argument = http2 != 0, .mediaType = port < 0 ? nullptr : host, .peerPort = port, .peerScope = scope});
}
extern "C" int64_t lyraHttpWireStatus(const Wire* wire) { return wire->status; }
extern "C" LyraTask* lyraHttpWireRead(Wire* wire) {
    return nativeTask({.kind = OperationKind::WireRead, .reactor = wire->endpoint->reactor, .wire = wire});
}
extern "C" LyraTask* lyraHttpWireInput(Wire* wire, const void* bytes, int64_t status) {
    return nativeTask({.kind = OperationKind::WireInput, .reactor = wire->endpoint->reactor, .argument = status, .body = bytes, .wire = wire});
}
extern "C" LyraTask* lyraHttpWireOutput(Wire* wire) {
    return nativeTask({.kind = OperationKind::WireOutput, .reactor = wire->endpoint->reactor, .wire = wire});
}
extern "C" LyraTask* lyraHttpWireSent(Wire* wire, uint8_t succeeded) {
    return nativeTask({.kind = OperationKind::WireSent, .reactor = wire->endpoint->reactor, .argument = !succeeded, .wire = wire});
}
extern "C" int64_t lyraHttpPort(const Endpoint* endpoint) { return endpoint->port; }
extern "C" int64_t lyraHttpStatus(const Endpoint* endpoint) { return endpoint->status; }
extern "C" const void* lyraHttpStatusDetail(const Endpoint* endpoint) {
    return endpoint->detail ? endpoint->detail : lyraStringFromBytes(nullptr, 0);
}
extern "C" int64_t lyraHttpIncomingLimit(const Endpoint* endpoint) { return std::min(endpoint->incomingLimit, endpoint->connectionLimit); }
extern "C" int64_t lyraHttpAcceptWindow(const Endpoint* endpoint, int64_t workers) {
    return std::min(endpoint->options.capacity, std::max(maxPendingServingAccepts, 2 * workers));
}
extern "C" int64_t lyraHttpServingParallelism(const Endpoint* endpoint) {
    return servingParallelism(*endpoint);
}
extern "C" void lyraHttpStop(Endpoint* endpoint) { requestStop(*endpoint, Stop::Close); }
extern "C" void lyraHttpDrop(Request* request) { closeRequest(*request, true); }
extern "C" int64_t lyraHttpClaim(Request* request) { return claim(*request); }
extern "C" uint8_t lyraHttpDisconnected(const Request* request) { return request->peerLost.load(); }
extern "C" const void* lyraHttpPeerHost(const Request* request) {
    return request->session->peer ? request->session->peer->host : lyraStringFromBytes(nullptr, 0);
}
extern "C" int64_t lyraHttpPeerPort(const Request* request) { return request->session->peer->port; }
extern "C" int64_t lyraHttpPeerScope(const Request* request) { return request->session->peer->scope; }

extern "C" LyraTask* lyraHttpAcceptAsync(Endpoint* endpoint, int64_t timeoutMs, uint8_t scoped, uint8_t reportRejections) {
    return nativeTask({.kind = OperationKind::Accept, .reactor = endpoint->reactor, .endpoint = endpoint, .argument = timeoutMs,
        .scoped = scoped != 0, .reportRejections = reportRejections != 0});
}

extern "C" LyraTask* lyraHttpAcceptServingAsync(Endpoint* endpoint) {
    return nativeTask({.kind = OperationKind::Accept, .reactor = endpoint->reactor, .endpoint = endpoint,
        .argument = -1, .scoped = true, .managedAccept = true});
}

extern "C" void lyraHttpCancelServingOnDisconnect(Request* request) {
    auto* scope = lyraResourceScopeCurrent();
    lyraRuntime::gcWrite(request);
    request->servingScope.store(scope);
    // The reactor sees the published scope or this check observes an earlier disconnect.
    if (request->peerLost.load()) lyraTaskRequestCancel(scope);
}

extern "C" LyraTask* lyraHttpDrainAsync(Endpoint* endpoint) {
    return nativeTask({OperationKind::DrainListener, endpoint->reactor, endpoint});
}

extern "C" LyraTask* lyraHttpRespondAsync(Request* request, int64_t code, const void* mediaType, const void* body, const ResponseFields* headers) {
    return nativeTask({OperationKind::Respond, request->session->reactor, request->session->endpoint, request, code, mediaType, body, headers});
}

extern "C" LyraTask* lyraHttpReadBodyAsync(Request* request) {
    return nativeTask({OperationKind::ReadBody, request->session->reactor, request->session->endpoint, request});
}

extern "C" int64_t lyraHttpBodyReadStatus(const BodyRead* result) { return result->status; }
extern "C" uint8_t lyraHttpBodyReadHasBytes(const BodyRead* result) { return result->bytes != nullptr; }
extern "C" const void* lyraHttpBodyReadBytes(const BodyRead* result) { return result->bytes; }

extern "C" LyraTask* lyraHttpStartStreamAsync(Request* request, int64_t code, const void* mediaType, const ResponseFields* headers) {
    return nativeTask({OperationKind::StartStream, request->session->reactor, request->session->endpoint, request, code, mediaType,
        lyraStringFromBytes(nullptr, 0), headers});
}

extern "C" LyraTask* lyraHttpWriteStreamAsync(Request* request, const void* body, uint8_t final) {
    return nativeTask({OperationKind::WriteStream, request->session->reactor, request->session->endpoint, request, final,
        nullptr, body});
}

extern "C" LyraTask* lyraHttpFinishStreamAsync(Request* request, const ResponseFields* trailers) {
    lyraRuntime::GcNativeRoots roots(request, trailers);
    return nativeTask({OperationKind::WriteStream, request->session->reactor, request->session->endpoint, request, 1,
        nullptr, lyraStringFromBytes(nullptr, 0), trailers});
}
extern "C" LyraTask* lyraHttpWaitDisconnectAsync(Request* request, int64_t timeoutMs) {
    return nativeTask({OperationKind::Observe, request->session->reactor, request->session->endpoint, request, timeoutMs});
}

extern "C" LyraTask* lyraHttpWaitShutdownAsync(Request* request) {
    return nativeTask({OperationKind::ObserveShutdown, request->session->reactor, request->session->endpoint, request});
}

extern "C" LyraTask* lyraHttpRequestCloseAsync(Request* request) { return requestCloseTask(*request); }

extern "C" LyraTask* lyraHttpUpgradeStartAsync(Request* request, const void* protocol, const ResponseFields* headers, LyraTask* scope) {
    return nativeTask({.kind = OperationKind::Upgrade, .reactor = request->session->reactor, .endpoint = request->session->endpoint,
        .request = request, .mediaType = protocol, .headers = headers, .scope = scope});
}

extern "C" LyraTask* lyraHttpUpgradeReadAsync(Request* request, const LyraByteSlice* destination) {
    return nativeTask({.kind = OperationKind::UpgradeRead, .reactor = request->session->reactor, .endpoint = request->session->endpoint,
        .request = request, .bytes = destination});
}

extern "C" LyraTask* lyraHttpUpgradeWriteAsync(Request* request, const LyraByteSlice* source) {
    return nativeTask({.kind = OperationKind::UpgradeWrite, .reactor = request->session->reactor, .endpoint = request->session->endpoint,
        .request = request, .bytes = source});
}

extern "C" LyraTask* lyraHttpUpgradeShutdownAsync(Request* request) {
    return nativeTask({.kind = OperationKind::UpgradeShutdown, .reactor = request->session->reactor, .endpoint = request->session->endpoint,
        .request = request});
}

extern "C" int64_t lyraHttpUpgradeTransferStatus(const UpgradeTransfer* result) { return result->status; }
extern "C" int64_t lyraHttpUpgradeTransferCount(const UpgradeTransfer* result) { return result->count; }
extern "C" uint8_t lyraHttpUpgradeTransferUncertain(const UpgradeTransfer* result) { return result->uncertain; }

extern "C" LyraTask* lyraHttpListenerCloseAsync(Endpoint* endpoint) {
    return nativeTask({OperationKind::CloseListener, endpoint->reactor, endpoint});
}

extern "C" LyraTask* lyraHttpListenerScopeAsync(Endpoint* endpoint) {
    return nativeTask({OperationKind::ListenerScope, endpoint->reactor, endpoint});
}

extern "C" void lyraHttpKeepListener(Endpoint* endpoint) { lyraNativeKeepCleanup(lyraHttpListenerCloseAsync(endpoint)); }

extern "C" int64_t lyraHttpErrorKind(int64_t status) {
    switch (status) {
        case EINVAL: return 1;
        case EBADF: return 2;
        case ETIMEDOUT: return 3;
        case EPROTO: return 4;
        case EMSGSIZE: return 5;
        case EILSEQ: return 6;
        case tlsConfig: return 7;
        case handshakeFailed: return 8;
        case handshakeTimeout: return 9;
        case EBUSY: return 10;
        case unsupportedExpectation: return 11;
        case ENOTSUP: return 12;
        case longLivedLimit: return 13;
        default: return 0;
    }
}
