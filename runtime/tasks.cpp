#include "tasks.h"
#include "context.h"
#include "locks.h"
#include "lists.h"
#include "managed.h"
#include "native_async.h"
#include "strings.h"
#include "task_snapshot.h"

#include <algorithm>
#include <atomic>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <unordered_map>
#include <uv.h>

using lyraRuntime::GcBlocking;
using lyraRuntime::GcCallbackScope;
using lyraRuntime::gcWrite;

struct Executor;
struct ReadyDomains;
struct LyraDomain {
    Executor *executor;
    const void *cycleErrorType;
    LyraTask *first, *last;
    ReadyDomains *queued;
    LyraDomain *previousReady, *nextReady;
    size_t live, loopUsers;
    bool pooled, fixedWorker, running;
};

struct ReadyDomains {
    LyraDomain *first, *last;

    void append(LyraDomain& domain) {
        domain.queued = this;
        domain.previousReady = last;
        if (last) last->nextReady = &domain;
        else first = &domain;
        last = &domain;
    }

    LyraDomain *remove(LyraDomain& domain) {
        if (domain.previousReady) domain.previousReady->nextReady = domain.nextReady;
        else first = domain.nextReady;
        if (domain.nextReady) domain.nextReady->previousReady = domain.previousReady;
        else last = domain.previousReady;
        domain.previousReady = domain.nextReady = nullptr;
        domain.queued = nullptr;
        return &domain;
    }
};

struct ParallelPool;
struct Executor {
    uv_loop_t loop;
    uv_idle_t idle;
    uv_async_t inbox;
    uv_thread_t thread;
    ReadyDomains pinned, movable;
    ParallelPool *pool;
    size_t leases, steps, nextVictim;
    bool worker, running, stepping, stopping, sleeping, preferMovable;
};

struct ParallelPool { Executor *workers; size_t workerCount, next; };

struct DeadlineWatch;
namespace { struct BlockingRequest; }
struct WaitSet;
struct Failure {
    size_t ordinal;
    const LyraException *cause;
    Failure *next;
};

struct NativeCleanup { LyraTask *task; NativeCleanup *next; };

struct LyraNativeAsync {
    enum class State { Cold, Pending, Done };
    LyraNativeSubmit submit;
    LyraNativeCancel cancel;
    void *data, *rejected;
    LyraTask *task;
    State state;
    LyraNativeWait wait;
};

struct LyraTask {
    LyraTaskStep step;
    void *frame;
    void *outcome;
    const LyraException *error;
    const char *createdFile;
    uint64_t createdLine, createdColumn;
    bool reportToGroup;
    LyraDomain *domain;
    LyraGcRoot *activeRoot;
    size_t cleanupOffset{SIZE_MAX};
    LyraTask *nextReady;
    LyraTask *firstWaiter;
    LyraTask *nextWaiter;
    LyraTask *waitingOn;
    const LyraTaskSite *waitingSite;
    LyraTask *nextWaitSearch;
    WaitSet *wait;
    LyraTask *owner, *firstChild, *lastChild, *previousChild, *nextChild;
    size_t ordinal, nextOrdinal;
    Failure *failures, *cancelledCleanups;
    const LyraContext *context;
    DeadlineWatch *deadlineWatch;
    LyraTaskState state;
    LyraTaskState pendingState;
    std::atomic<bool> cancelRequested;
    std::atomic<bool> outcomeReady;
    std::atomic<int64_t> deadline{-1};
    BlockingRequest *blocking;
    LyraNativeAsync *native;
    NativeCleanup *nativeCleanups;
    bool joining, resumeAfterChildren, cleanupTask;
#if defined(LYRA_TEST_PRECISE_ROOTS) || defined(LYRA_PRECISE_GC)
    bool describedFrame;
#endif
};

struct DeadlineWatch { uv_timer_t timer; LyraTask *task; LyraDomain *domain; };

enum class WaitKind { Send, Receive, Timer };
struct WaitChoice;
struct ChannelQueue { WaitChoice *first, *last; };

struct LyraChannel {
    const void *closedType;
    size_t capacity, allocated, head, count, nextTicket;
    void **items;
    ChannelQueue senders, receivers;
    bool closed;
};

struct WaitChoice {
    WaitKind kind;
    LyraChannel *channel;
    void *boxed;
    LyraChannelPack pack;
    int64_t time;
    const LyraTask *source;
    WaitSet *set;
    ChannelQueue *queue;
    WaitChoice *previous, *next;
    size_t ticket;
};

struct WaitTimer { uv_timer_t handle; LyraDomain *domain; WaitSet *set; };
struct WaitSet {
    LyraTask *task;
    WaitChoice *choices, *winner;
    size_t count;
    WaitTimer *timer;
    int64_t deadline;
    void *result;
    bool selecting, rejected;
};

namespace {

thread_local LyraTask *currentTask;
thread_local LyraTask *blockingTask;
thread_local const LyraContext *workerContext;
thread_local Executor *currentExecutor;
thread_local unsigned deadlinePolls;
uv_mutex_t taskState;
uv_once_t taskStateInitialized = UV_ONCE_INIT;
uv_mutex_t sharedAccess;
uv_once_t sharedInitialized = UV_ONCE_INIT;
uv_once_t parallelWorkerCountInitialized = UV_ONCE_INIT;
size_t configuredParallelWorkerCount;

void require(bool condition, const char *error) {
    if (!condition) {
        fprintf(stderr, "Lyra task runtime: %s\n", error);
        abort();
    }
}

#if defined(LYRA_TEST_PRECISE_ROOTS) || defined(LYRA_PRECISE_GC)
void finishDescribedFrame(LyraTask *task) {
    if (!task->describedFrame) return;
#ifdef LYRA_PRECISE_GC
    lyraGcWriteObject(task->frame);
#endif
    auto pc = uint32_t{LYRA_GC_FRAME_CLEANUP};
    memcpy(task->frame, &pc, sizeof(pc));
}
#endif

class TaskLock {
public:
    TaskLock() {
        uv_once(&taskStateInitialized, [] { lyraRuntime::initMutex(taskState); });
        lock();
    }
    ~TaskLock() { unlock(); }
    TaskLock(const TaskLock&) = delete;
    TaskLock& operator=(const TaskLock&) = delete;
    void lock() { uv_mutex_lock(&taskState); }
    void unlock() { uv_mutex_unlock(&taskState); }
};

template<class Storage>
Storage *allocateRuntime(const char *error) {
    auto *storage = calloc(1, sizeof(Storage));
    require(storage != nullptr, error);
    return static_cast<Storage *>(storage);
}

bool isTerminal(const LyraTask *task) {
    return task->state == LYRA_TASK_COMPLETED || task->state == LYRA_TASK_FAILED || task->state == LYRA_TASK_CANCELLED;
}

void dispatch(uv_idle_t *idle);
void publish(TaskLock& lock, LyraTask *task);
void requestCancel(LyraTask *task);
void waitStep(TaskLock& lock, LyraTask *task);
void nativeStep(TaskLock& lock, LyraTask *task);

void refresh(Executor& executor) {
    if (executor.pinned.first || (executor.worker && !executor.sleeping))
        require(uv_idle_start(&executor.idle, dispatch) == 0, "cannot schedule a domain step");
    else uv_idle_stop(&executor.idle);
    auto *inbox = reinterpret_cast<uv_handle_t *>(&executor.inbox);
    if (executor.worker || executor.leases) uv_ref(inbox);
    else uv_unref(inbox);
}

void notify(Executor& executor) {
    if (currentExecutor == &executor) refresh(executor);
    else require(uv_async_send(&executor.inbox) == 0, "cannot notify execution domain");
}

void closeExecutor(Executor& executor) {
    require(!executor.pinned.first && !executor.movable.first && !executor.leases, "cannot close executor with pending work");
    uv_close(reinterpret_cast<uv_handle_t *>(&executor.idle), nullptr);
    uv_close(reinterpret_cast<uv_handle_t *>(&executor.inbox), nullptr);
}

void initExecutor(Executor& executor, bool worker) {
    executor.worker = worker;
    executor.sleeping = worker;
    require(uv_loop_init(&executor.loop) == 0, "cannot initialize event loop");
    require(uv_idle_init(&executor.loop, &executor.idle) == 0, "cannot initialize ready queue");
    require(uv_async_init(&executor.loop, &executor.inbox, [](uv_async_t *inbox) {
        GcCallbackScope gc;
        TaskLock lock;
        auto& executor = *static_cast<Executor *>(inbox->data);
        if (executor.stopping) closeExecutor(executor);
        else refresh(executor);
    }) == 0, "cannot initialize domain inbox");
    executor.idle.data = executor.inbox.data = &executor;
    if (!worker) uv_unref(reinterpret_cast<uv_handle_t *>(&executor.inbox));
}

void workExecutor(void *storage) {
    auto& executor = *static_cast<Executor *>(storage);
    auto registration = lyraGcEnterWorker();
    currentExecutor = &executor;
    { GcBlocking gc; uv_run(&executor.loop, UV_RUN_DEFAULT); }
    require(uv_loop_close(&executor.loop) == 0, "worker event loop has unclosed handles");
    currentExecutor = nullptr;
    lyraGcLeaveWorker(registration);
}

void readParallelWorkerCount() {
    char text[16];
    size_t length = sizeof(text);
    auto status = uv_os_getenv("LYRA_PARALLEL_WORKERS", text, &length);
    if (status == UV_ENOENT) {
#if UV_VERSION_HEX >= 0x012c00
        configuredParallelWorkerCount = std::clamp(uv_available_parallelism(), 1u, 64u);
#else
        configuredParallelWorkerCount = std::clamp(std::thread::hardware_concurrency(), 1u, 64u);
#endif
        return;
    }
    require(status == 0 && length > 0, "LYRA_PARALLEL_WORKERS must be an integer from 1 to 64");
    size_t configured = 0;
    for (size_t index = 0; index < length; ++index) {
        auto digit = text[index] - '0';
        require(digit >= 0 && digit <= 9 && configured <= 64,
                "LYRA_PARALLEL_WORKERS must be an integer from 1 to 64");
        configured = configured * 10 + static_cast<size_t>(digit);
    }
    require(configured >= 1 && configured <= 64, "LYRA_PARALLEL_WORKERS must be an integer from 1 to 64");
    configuredParallelWorkerCount = configured;
}

size_t parallelWorkerCount() {
    uv_once(&parallelWorkerCountInitialized, readParallelWorkerCount);
    return configuredParallelWorkerCount;
}

ParallelPool& parallelPool(Executor& executor) {
    if (executor.pool) return *executor.pool;
    auto *pool = allocateRuntime<ParallelPool>("cannot allocate parallel executor pool");
    pool->workerCount = parallelWorkerCount();
    pool->workers = static_cast<Executor *>(calloc(pool->workerCount, sizeof(Executor)));
    require(pool->workers != nullptr, "cannot allocate parallel executors");
    executor.pool = pool;
    for (size_t index = 0; index < pool->workerCount; ++index) {
        auto& worker = pool->workers[index];
        worker.pool = pool;
        initExecutor(worker, true);
        require(uv_thread_create(&worker.thread, workExecutor, &worker) == 0, "cannot start parallel executor");
    }
    return *pool;
}

void transferLease(LyraDomain *receiver, LyraDomain *sender, bool acquire) {
    if (receiver->pooled || !sender->pooled) return;
    auto& executor = *receiver->executor;
    if (acquire) ++executor.leases;
    else --executor.leases;
    notify(executor);
}

void wakeWorker(Executor& executor) {
    executor.sleeping = false;
    notify(executor);
}

void schedule(LyraDomain& domain) {
    if (domain.running || !domain.first) return;
    auto& executor = *domain.executor;
    bool stealable = domain.pooled && !domain.fixedWorker && !domain.loopUsers;
    auto& queue = stealable ? executor.movable : executor.pinned;
    if (domain.queued == &queue) return;
    if (domain.queued) domain.queued->remove(domain);
    queue.append(domain);
    if (!executor.worker) notify(executor);
    else if (executor.sleeping) wakeWorker(executor);
    else if (stealable && (executor.stepping || executor.pinned.first || executor.movable.first != executor.movable.last)) for (size_t index = 0; index < executor.pool->workerCount; ++index) {
        auto& peer = executor.pool->workers[index];
        if (peer.sleeping && !peer.stopping) { wakeWorker(peer); break; }
    }
}

void settleDomain(LyraDomain& domain) {
    if (domain.running) return;
    if (domain.pooled && !domain.live && !domain.loopUsers) free(&domain);
    else schedule(domain);
}

void releaseWatchPin(LyraDomain& domain) {
    TaskLock lock;
    --domain.loopUsers;
    settleDomain(domain);
}

LyraDomain *nextDomain(Executor& executor) {
    if (auto *domain = executor.movable.first; domain && (executor.preferMovable || !executor.pinned.first)) {
        executor.preferMovable = false;
        return executor.movable.remove(*domain);
    }
    if (auto *domain = executor.pinned.first) {
        executor.preferMovable = true;
        return executor.pinned.remove(*domain);
    }
    if (!executor.worker) return nullptr;
    auto& pool = *executor.pool;
    for (size_t attempt = 0; attempt < pool.workerCount; ++attempt) {
        auto& victim = pool.workers[executor.nextVictim++ % pool.workerCount];
        if (auto *domain = victim.movable.last; &victim != &executor && domain) {
            victim.movable.remove(*domain);
            domain->executor = &executor;
            return domain;
        }
    }
    return nullptr;
}

bool dispatchStep(TaskLock& lock, Executor& executor) {
    auto *domain = nextDomain(executor);
    if (!domain) return false;
    executor.stepping = true;
    domain->running = true;
    auto *task = domain->first;
    domain->first = task->nextReady;
    if (!domain->first) domain->last = nullptr;
    task->nextReady = nullptr;
    task->state = LYRA_TASK_RUNNING;
    if (task->joining) publish(lock, task);
    else {
        if (!executor.worker) ++executor.steps;
        if (task->cancelRequested && task->firstChild) {
#if defined(LYRA_TEST_PRECISE_ROOTS) || defined(LYRA_PRECISE_GC)
            finishDescribedFrame(task);
#endif
            task->state = LYRA_TASK_SUSPENDED;
            task->resumeAfterChildren = true;
        } else {
            auto *previous = currentTask;
            currentTask = task;
            if (task->native) nativeStep(lock, task);
            else if (task->wait) waitStep(lock, task);
            else {
                lock.unlock();
                task->step(task, task->frame);
                lock.lock();
            }
            currentTask = previous;
            require(task->state != LYRA_TASK_RUNNING, "step returned without completing or suspending");
        }
    }
    domain->running = false;
    executor.stepping = false;
    settleDomain(*domain);
    return true;
}

void dispatch(uv_idle_t *idle) {
    GcCallbackScope gc;
    TaskLock lock;
    auto& executor = *static_cast<Executor *>(idle->data);
    constexpr size_t maxSteps = 16;
    // Bound the batch so libuv can service I/O and timers even while tasks stay ready.
    for (size_t step = 0; step < maxSteps; ++step) {
        if (dispatchStep(lock, executor)) continue;
        executor.sleeping = executor.worker;
        refresh(executor);
        return;
    }
    if (!executor.worker) refresh(executor);
}

void enqueue(LyraTask *task) {
    auto& domain = *task->domain;
    task->state = LYRA_TASK_READY;
    if (domain.last) { gcWrite(domain.last); domain.last->nextReady = task; }
    else domain.first = task;
    domain.last = task;
    schedule(domain);
}

void detachChoices(WaitSet& set) {
    for (size_t index = 0; index < set.count; ++index) {
        auto& choice = set.choices[index];
        auto *queue = choice.queue;
        if (!queue) continue;
        if (choice.previous) choice.previous->next = choice.next;
        else queue->first = choice.next;
        if (choice.next) choice.next->previous = choice.previous;
        else queue->last = choice.previous;
        choice.queue = nullptr;
        choice.previous = choice.next = nullptr;
    }
}

void commitChoice(WaitChoice& choice, void *result = nullptr, bool rejected = false) {
    auto& set = *choice.set;
    gcWrite(&set);
    set.winner = &choice;
    set.result = result;
    set.rejected = rejected;
    detachChoices(set);
    if (set.task->state == LYRA_TASK_SUSPENDED) enqueue(set.task);
}

bool cancelled(LyraTask *task) {
    if (!task->cancelRequested && lyraContextRemaining(task->context) == 0) requestCancel(task);
    return task->cancelRequested;
}

bool takeTimer(WaitSet& set, const WaitChoice *limit, int64_t now) {
    for (auto *choice = set.choices; choice != limit; ++choice) {
        if (choice->kind == WaitKind::Timer && choice->time <= now) {
            commitChoice(*choice);
            return true;
        }
    }
    return false;
}

bool eligible(WaitChoice& choice, int64_t now) {
    return !cancelled(choice.set->task) && !takeTimer(*choice.set, &choice, now);
}

WaitChoice *peer(ChannelQueue& queue, int64_t now) {
    while (auto *candidate = queue.first) if (eligible(*candidate, now)) return candidate;
    return nullptr;
}

void pushMessage(LyraChannel& channel, void *value) {
    if (channel.count == channel.allocated) {
        auto slots = std::min(channel.capacity, std::max<size_t>(4, channel.allocated * 2));
        auto **items = lyraGcAllocRefs<void *>(slots);
        for (size_t index = 0; index < channel.count; ++index) items[index] = channel.items[(channel.head + index) % channel.allocated];
        gcWrite(&channel);
        channel.items = items;
        channel.allocated = slots;
        channel.head = 0;
    }
    auto* slot = channel.items + (channel.head + channel.count++) % channel.allocated;
    gcWrite(slot);
    *slot = value;
}

void *popMessage(LyraChannel& channel) {
    auto *value = channel.items[channel.head];
    channel.items[channel.head] = nullptr;
    channel.head = (channel.head + 1) % channel.allocated;
    --channel.count;
    return value;
}

LyraChannelStatus sendMessage(LyraChannel& channel, void *boxed, int64_t now) {
    if (channel.closed) return LYRA_CHANNEL_CLOSED;
    if (auto *receiver = peer(channel.receivers, now)) commitChoice(*receiver, boxed);
    else if (channel.count < channel.capacity) pushMessage(channel, boxed);
    else return LYRA_CHANNEL_UNAVAILABLE;
    return LYRA_CHANNEL_READY;
}

LyraChannelStatus receiveMessage(LyraChannel& channel, void*& value, int64_t now) {
    if (channel.count) {
        value = popMessage(channel);
        if (!channel.closed) if (auto *sender = peer(channel.senders, now)) {
            pushMessage(channel, sender->boxed);
            commitChoice(*sender);
        }
    } else {
        if (channel.closed) return LYRA_CHANNEL_CLOSED;
        auto *sender = peer(channel.senders, now);
        if (!sender) return LYRA_CHANNEL_UNAVAILABLE;
        value = sender->boxed;
        commitChoice(*sender);
    }
    return LYRA_CHANNEL_READY;
}

bool tryChoice(WaitChoice& choice, int64_t now) {
    if (choice.kind == WaitKind::Timer) {
        if (choice.time > now) return false;
        commitChoice(choice);
        return true;
    }
    bool sending = choice.kind == WaitKind::Send;
    void *value = nullptr;
    auto status = sending ? sendMessage(*choice.channel, choice.boxed, now) : receiveMessage(*choice.channel, value, now);
    if (status == LYRA_CHANNEL_UNAVAILABLE) return false;
    commitChoice(choice, value, sending && status == LYRA_CHANNEL_CLOSED);
    return true;
}

void attachChoice(WaitChoice& choice) {
    auto& channel = *choice.channel;
    auto& queue = choice.kind == WaitKind::Send ? channel.senders : channel.receivers;
    choice.queue = &queue;
    choice.ticket = channel.nextTicket++;
    choice.previous = queue.last;
    if (queue.last) queue.last->next = &choice;
    else queue.first = &choice;
    queue.last = &choice;
}

void timerReady(uv_timer_t *timer) {
    GcCallbackScope gc;
    TaskLock lock;
    auto& set = *static_cast<WaitTimer *>(timer->data)->set;
    if (set.winner || cancelled(set.task)) return;
    auto now = lyraContextClock();
    if (!takeTimer(set, set.choices + set.count, now))
        require(uv_timer_start(timer, timerReady, static_cast<uint64_t>(set.deadline - now), 0) == 0, "cannot reschedule timer");
}

void startTimer(WaitSet& set) {
    auto *timer = allocateRuntime<WaitTimer>("cannot allocate operation timer");
    auto *domain = set.task->domain;
    auto& loop = domain->executor->loop;
    require(uv_timer_init(&loop, &timer->handle) == 0, "cannot initialize operation timer");
    timer->handle.data = timer;
    timer->domain = domain;
    timer->set = &set;
    set.timer = timer;
    uv_update_time(&loop);
    auto delay = std::max<int64_t>(0, set.deadline - lyraContextClock());
    require(uv_timer_start(&timer->handle, timerReady, static_cast<uint64_t>(delay), 0) == 0, "cannot schedule operation timer");
    ++domain->loopUsers;
}

void stopTimer(WaitTimer *timer) {
    uv_timer_stop(&timer->handle);
    uv_close(reinterpret_cast<uv_handle_t *>(&timer->handle), [](uv_handle_t *handle) {
        GcCallbackScope gc;
        auto *closing = static_cast<WaitTimer *>(handle->data);
        auto *domain = closing->domain;
        free(closing);
        releaseWatchPin(*domain);
    });
}

void finish(TaskLock& lock, LyraTask *task, LyraTaskState state, void *outcome);

void waitStep(TaskLock& lock, LyraTask *task) {
    auto& set = *task->wait;
    if (!set.winner && !cancelled(task)) {
        auto now = lyraContextClock();
        set.deadline = -1;
        for (size_t index = 0; index < set.count; ++index) {
            auto& choice = set.choices[index];
            if (choice.kind != WaitKind::Timer) continue;
            choice.time = now + std::clamp<int64_t>(choice.time, 0, INT64_MAX - now);
            if (set.deadline < 0 || choice.time < set.deadline) set.deadline = choice.time;
        }
        for (size_t index = 0; index < set.count; ++index) if (tryChoice(set.choices[index], now)) break;
        if (!set.winner) {
            for (size_t index = 0; index < set.count; ++index) if (set.choices[index].channel) attachChoice(set.choices[index]);
            task->state = LYRA_TASK_SUSPENDED;
            if (set.deadline >= 0) startTimer(set);
            return;
        }
    }
    if (set.timer) stopTimer(set.timer);
    task->wait = nullptr;
    if (!set.winner) { finish(lock, task, LYRA_TASK_CANCELLED, nullptr); return; }
    const auto& choice = *set.winner;
    if (set.rejected) {
        constexpr char message[] = "send on closed channel";
        auto *error = lyraExceptionCreateTyped(lyraStringFromBytes(message, sizeof(message) - 1), choice.channel->closedType, "ChannelClosed");
        const auto *source = choice.source ? choice.source : task;
        gcWrite(task);
        task->error = source->createdFile ? lyraExceptionRaise(error, source->createdFile, source->createdLine, source->createdColumn) : error;
        finish(lock, task, LYRA_TASK_FAILED, nullptr);
        return;
    }
    static unsigned char unit{};
    if (!choice.pack) lyraGcImmortal(&unit);
    void *result = choice.pack ? choice.pack(set.result) : &unit;
    if (set.selecting) result = ::new (lyraGcAllocTyped<LyraSelection, offsetof(LyraSelection, outcome)>()) LyraSelection{
        static_cast<uint64_t>(set.winner - set.choices), result};
    finish(lock, task, LYRA_TASK_COMPLETED, result);
}

WaitSet& makeWait(size_t count, bool selecting) {
    auto *set = ::new (lyraGcAllocTyped<WaitSet, offsetof(WaitSet, task), offsetof(WaitSet, choices), offsetof(WaitSet, result)>()) WaitSet{};
    set->count = count;
    set->selecting = selecting;
    set->choices = lyraGcAllocTyped<WaitChoice, offsetof(WaitChoice, channel), offsetof(WaitChoice, boxed),
        offsetof(WaitChoice, source), offsetof(WaitChoice, set)>(count);
    set->task = lyraTaskCreate(nullptr, set);
    set->task->wait = set;
    return *set;
}

struct BlockingRequest {
    uv_work_t request;
    LyraTask *task;
    LyraNativeWork work;
    void *nativeData;
    LyraGcRoot *payloadRoot;
    const LyraContext *context;
};

void runBlocking(uv_work_t *work) {
    auto *request = static_cast<BlockingRequest *>(work->data);
    auto registration = lyraGcEnterWorker();
    auto *previous = workerContext;
    auto *previousTask = blockingTask;
    workerContext = request->context;
    blockingTask = request->task;
    request->work(request->nativeData);
    blockingTask = previousTask;
    workerContext = previous;
    lyraGcLeaveWorker(registration);
}

void finishBlocking(uv_work_t *work, int status) {
    GcCallbackScope gc;
    require(status == 0 || status == UV_ECANCELED, "native work did not finish");
    auto *request = static_cast<BlockingRequest *>(work->data);
    auto *task = request->task;
    TaskLock lock;
    task->blocking = nullptr;
    lyraGcRootDrop(request->payloadRoot);
    free(request);
    --task->domain->loopUsers;
    enqueue(task);
}

void detachWaiter(LyraTask *waiter) {
    transferLease(waiter->domain, waiter->waitingOn->domain, false);
    auto **link = &waiter->waitingOn->firstWaiter;
    while (*link != waiter) link = &(*link)->nextWaiter;
    gcWrite(link);
    *link = waiter->nextWaiter;
    waiter->waitingOn = nullptr;
    waiter->waitingSite = nullptr;
    waiter->nextWaiter = nullptr;
}

void startTask(LyraDomain *domain, LyraTask *task) {
    if (task->state != LYRA_TASK_COLD) return;
    task->activeRoot = lyraGcRootCreate(task);
    task->domain = domain;
    gcWrite(task);
    task->context = task->owner && !task->cleanupTask ? task->owner->context : nullptr;
    task->deadline.store(lyraContextDeadline(task->context), std::memory_order_relaxed);
    ++domain->live;
    enqueue(task);
}

void startChild(LyraTask *owner, LyraTask *child, bool reportToGroup, LyraDomain *domain) {
    if (child->state != LYRA_TASK_COLD) return;
    gcWrite(child);
    gcWrite(owner);
    child->owner = owner;
    child->reportToGroup = reportToGroup;
    child->ordinal = owner->nextOrdinal++;
    child->previousChild = owner->lastChild;
    if (owner->lastChild) { gcWrite(owner->lastChild); owner->lastChild->nextChild = child; }
    else owner->firstChild = child;
    owner->lastChild = child;
    if (!child->cleanupTask && (owner->cancelRequested || owner->failures)) {
        child->cancelRequested = true;
#if defined(LYRA_TEST_PRECISE_ROOTS) || defined(LYRA_PRECISE_GC)
        finishDescribedFrame(child);
#endif
    }
    transferLease(owner->domain, domain, true);
    startTask(domain, child);
}

void startParallelChild(LyraTask *parent, LyraTask *target, Executor& executor, bool fixedWorker) {
    auto *domain = allocateRuntime<LyraDomain>("cannot allocate parallel execution domain");
    domain->executor = &executor;
    domain->cycleErrorType = parent->domain->cycleErrorType;
    domain->pooled = true;
    domain->fixedWorker = fixedWorker;
    startChild(parent, target, true, domain);
}

void addFailure(Failure *&head, size_t ordinal, const LyraException *cause) {
    auto **slot = &head;
    while (*slot && (*slot)->ordinal <= ordinal) slot = &(*slot)->next;
    gcWrite(slot);
    *slot = ::new (lyraGcAllocTyped<Failure, offsetof(Failure, cause), offsetof(Failure, next)>()) Failure{ordinal, cause, *slot};
}

void stopDeadline(LyraTask *task) {
    if (auto *watch = task->deadlineWatch) {
        task->deadlineWatch = nullptr;
        uv_timer_stop(&watch->timer);
        uv_close(reinterpret_cast<uv_handle_t *>(&watch->timer), [](uv_handle_t *handle) {
            GcCallbackScope gc;
            auto *closing = static_cast<DeadlineWatch *>(handle->data);
            auto *domain = closing->domain;
            free(closing);
            releaseWatchPin(*domain);
        });
    }
}

void armDeadline(LyraTask *task, int64_t remaining) {
    if (remaining == 0) { requestCancel(task); return; }
    auto *watch = static_cast<DeadlineWatch *>(calloc(1, sizeof(DeadlineWatch)));
    require(watch != nullptr, "cannot allocate deadline timer");
    auto& loop = task->domain->executor->loop;
    require(uv_timer_init(&loop, &watch->timer) == 0, "cannot initialize deadline timer");
    watch->task = task;
    watch->domain = task->domain;
    watch->timer.data = watch;
    task->deadlineWatch = watch;
    uv_update_time(&loop);
    require(uv_timer_start(&watch->timer, [](uv_timer_t *timer) {
        GcCallbackScope gc;
        lyraTaskRequestCancel(static_cast<DeadlineWatch *>(timer->data)->task);
    }, static_cast<uint64_t>(remaining), 0) == 0, "cannot schedule deadline");
    ++task->domain->loopUsers;
}

bool closesWaitCycle(LyraTask *waiter, LyraTask *target = nullptr) {
    if (target == waiter) return true;
    if (target && !target->waitingOn && !target->joining && !target->resumeAfterChildren) return false;
    LyraTask *first = nullptr, *last = nullptr;
    auto visit = [&](LyraTask *task) {
        if (!task || task->nextWaitSearch) return;
        if (last) last->nextWaitSearch = task;
        else first = task;
        last = task;
        task->nextWaitSearch = task;
    };
    auto visitChildren = [&](LyraTask *task) {
        for (auto *child = task->firstChild; child; child = child->nextChild) visit(child);
    };
    if (target) visit(target);
    else visitChildren(waiter);
    auto *current = first;
    while (current && current != waiter) {
        visit(current->waitingOn);
        if (current->joining || current->resumeAfterChildren) visitChildren(current);
        current = current == last ? nullptr : current->nextWaitSearch;
    }
    for (auto *task = first; task;) {
        auto *next = task == last ? nullptr : task->nextWaitSearch;
        task->nextWaitSearch = nullptr;
        task = next;
    }
    return current == waiter;
}

const LyraException *cycleError(LyraTask *task, const char *message) {
    return lyraExceptionCreateTyped(lyraStringFromBytes(message, strlen(message)), task->domain->cycleErrorType, "TaskCycleError");
}

void finish(TaskLock& lock, LyraTask *task, LyraTaskState state, void *outcome) {
    require(task->state == LYRA_TASK_RUNNING, "only a running task can finish");
    gcWrite(task);
#if defined(LYRA_TEST_PRECISE_ROOTS) || defined(LYRA_PRECISE_GC)
    finishDescribedFrame(task);
#endif
    if (state == LYRA_TASK_COMPLETED && task->firstChild && closesWaitCycle(task)) {
        task->error = cycleError(task, "joining child tasks would create a task wait cycle");
        state = LYRA_TASK_FAILED;
        outcome = nullptr;
    }
    task->pendingState = state;
    task->outcome = outcome;
    if (task->firstChild) {
        task->joining = true;
        task->state = LYRA_TASK_SUSPENDED;
        if (state != LYRA_TASK_COMPLETED) for (auto *child = task->firstChild; child; child = child->nextChild) requestCancel(child);
        return;
    }
    publish(lock, task);
}

void publish(TaskLock& lock, LyraTask *task) {
    require(!task->firstChild, "task still has children to clean up");
    if (auto *cleanup = task->nativeCleanups) {
        task->nativeCleanups = cleanup->next;
        task->joining = true;
        task->state = LYRA_TASK_SUSPENDED;
        startChild(task, cleanup->task, false, task->domain);
        return;
    }
    auto *primary = task->error;
    for (auto *cause = task->failures; cause; cause = cause->next) primary = lyraExceptionAddTaskFailure(primary, cause->cause);
    for (auto *cause = task->cancelledCleanups; cause; cause = cause->next) primary = lyraExceptionAddCleanupFailure(primary, cause->cause);
    if (task->cleanupOffset != SIZE_MAX) {
        auto **stack = reinterpret_cast<LyraCleanup **>(static_cast<unsigned char *>(task->frame) + task->cleanupOffset);
        task->cleanupOffset = SIZE_MAX;
        auto *previous = currentTask;
        currentTask = task;
        lock.unlock();
        primary = lyraCleanupUntil(stack, nullptr, primary);
        lock.lock();
        currentTask = previous;
    }
    auto terminal = task->pendingState;
    if (terminal == LYRA_TASK_COMPLETED && task->cancelRequested) terminal = LYRA_TASK_CANCELLED;
    if (primary) {
        if (terminal != LYRA_TASK_CANCELLED) terminal = LYRA_TASK_FAILED;
        gcWrite(task);
        task->error = task->createdFile ? lyraExceptionFrame(primary, "created", task->createdFile, task->createdLine, task->createdColumn) : primary;
    }
    if (terminal != LYRA_TASK_COMPLETED) task->outcome = nullptr;
    task->state = terminal;
    task->failures = task->cancelledCleanups = nullptr;
    task->frame = nullptr;
    task->step = nullptr;
    task->native = nullptr;
    stopDeadline(task);
    task->context = nullptr;
    task->deadline.store(-1, std::memory_order_relaxed);
    while (auto *waiter = task->firstWaiter) {
        detachWaiter(waiter);
        enqueue(waiter);
    }
    auto *domain = task->domain;
    if (auto *parent = task->owner) {
        transferLease(parent->domain, domain, false);
        gcWrite(parent);
        if (task->previousChild) { gcWrite(task->previousChild); task->previousChild->nextChild = task->nextChild; }
        else parent->firstChild = task->nextChild;
        if (task->nextChild) { gcWrite(task->nextChild); task->nextChild->previousChild = task->previousChild; }
        else parent->lastChild = task->previousChild;
        task->owner = task->nextChild = task->previousChild = nullptr;
        if (task->cleanupTask && task->state != LYRA_TASK_COMPLETED) {
            const auto* failure = task->error;
            if (!failure) {
                constexpr char text[] = "asynchronous resource cleanup was cancelled";
                failure = lyraExceptionCreate(lyraStringFromBytes(text, sizeof(text) - 1));
            }
            addFailure(parent->cancelledCleanups, task->ordinal + 1, failure);
        } else if (task->state == LYRA_TASK_FAILED && task->reportToGroup) {
            addFailure(parent->failures, task->ordinal + 1, task->error);
            for (auto *sibling = parent->firstChild; sibling; sibling = sibling->nextChild) requestCancel(sibling);
        } else if (task->state == LYRA_TASK_CANCELLED && task->error && (parent->cancelRequested || parent->failures || (parent->joining && parent->pendingState == LYRA_TASK_FAILED))) {
            addFailure(parent->cancelledCleanups, task->ordinal + 1, task->error);
        }
        if (!parent->firstChild && (parent->joining || parent->resumeAfterChildren)) {
            parent->resumeAfterChildren = false;
            enqueue(parent);
        }
    }
    task->domain = nullptr;
    --domain->live;
    auto *root = task->activeRoot;
    task->activeRoot = nullptr;
    if (terminal == LYRA_TASK_COMPLETED) task->outcomeReady.store(true, std::memory_order_release);
    lyraGcRootDrop(root);
}

void requestCancel(LyraTask *task) {
    auto *current = task;
    for (;;) {
        if (!isTerminal(current) && !current->cancelRequested && (!current->cleanupTask || current == task) &&
            !(current->wait && current->wait->winner) && !(current->native && current->native->state == LyraNativeAsync::State::Done)) {
            current->cancelRequested = true;
#if defined(LYRA_TEST_PRECISE_ROOTS) || defined(LYRA_PRECISE_GC)
            if (current->state != LYRA_TASK_RUNNING) finishDescribedFrame(current);
#endif
            if (current->joining && current->pendingState == LYRA_TASK_COMPLETED) current->pendingState = LYRA_TASK_CANCELLED;
            if (current->blocking) uv_cancel(reinterpret_cast<uv_req_t *>(&current->blocking->request));
            if (current->native && current->native->state == LyraNativeAsync::State::Pending) {
                if (auto cancel = current->native->cancel) cancel(current->native->data);
            } else if (current->state == LYRA_TASK_SUSPENDED && !current->joining && !current->blocking) {
                if (current->waitingOn) detachWaiter(current);
                if (current->wait) detachChoices(*current->wait);
                if (current->firstChild) current->resumeAfterChildren = true;
                else enqueue(current);
            }
            if (current->firstChild) { current = current->firstChild; continue; }
        }
        while (current != task && !current->nextChild) current = current->owner;
        if (current == task) return;
        current = current->nextChild;
    }
}

LyraAwaitStatus awaitTask(LyraTask *waiter, LyraTask *target, const LyraTaskSite *site) {
    require(waiter->state == LYRA_TASK_RUNNING, "only a running task can await");
    if (waiter->cancelRequested) {
#if defined(LYRA_TEST_PRECISE_ROOTS) || defined(LYRA_PRECISE_GC)
        finishDescribedFrame(waiter);
#endif
        enqueue(waiter);
        return LYRA_AWAIT_PENDING;
    }
    if (target->state == LYRA_TASK_COMPLETED) return LYRA_AWAIT_VALUE;
    if (target->state == LYRA_TASK_FAILED) return LYRA_AWAIT_EXCEPTION;
    if (target->state == LYRA_TASK_CANCELLED) return LYRA_AWAIT_CANCELLED;
    if (closesWaitCycle(waiter, target)) return LYRA_AWAIT_CYCLE;
    startChild(waiter, target, false, waiter->domain);
    gcWrite(waiter);
    gcWrite(target);
    if (target->owner == waiter) target->reportToGroup = false;
    waiter->nextWaiter = target->firstWaiter;
    target->firstWaiter = waiter;
    waiter->waitingOn = target;
    waiter->waitingSite = site;
    waiter->state = LYRA_TASK_SUSPENDED;
    transferLease(waiter->domain, target->domain, true);
    return LYRA_AWAIT_PENDING;
}

struct BlockingClosure {
    LyraBlockingBody body;
    void *environment, *result;
    LyraCallOutcome outcome;
    bool submitted;
};

void runClosure(void *storage) {
    auto *closure = static_cast<BlockingClosure *>(storage);
    auto *result = closure->body(closure->environment, &closure->outcome);
    gcWrite(closure);
    closure->result = result;
}

void blockingStep(LyraTask *self, void *storage) {
    auto *closure = static_cast<BlockingClosure *>(storage);
    if (closure->outcome.cancelled || lyraTaskCancelRequested(self)) lyraTaskFinishCancelledWithFailure(self, closure->outcome.error);
    else if (closure->outcome.error) lyraTaskFail(self, closure->outcome.error);
    else if (closure->submitted) lyraTaskComplete(self, closure->result);
    else { closure->submitted = true; lyraTaskBlock(self, runClosure, closure); }
}

bool attachCleanup(LyraTask *owner, LyraTask *cleanup) {
    if (cleanup->cleanupTask || cleanup->state != LYRA_TASK_COLD || owner == cleanup) return false;
    cleanup->cleanupTask = true;
    gcWrite(owner);
    auto *memory = lyraGcAllocTyped<NativeCleanup, offsetof(NativeCleanup, task), offsetof(NativeCleanup, next)>();
    owner->nativeCleanups = ::new (memory) NativeCleanup{cleanup, owner->nativeCleanups};
    return true;
}

LyraTask *acknowledgeNative(LyraNativeAsync& operation) {
    auto *task = operation.task;
    require(operation.state == LyraNativeAsync::State::Pending && task->state == LYRA_TASK_SUSPENDED,
        "native operation already completed");
    operation.state = LyraNativeAsync::State::Done;
    auto& domain = *task->domain;
    --domain.loopUsers;
    if (!domain.pooled) --domain.executor->leases;
    return task;
}

void readyNative(LyraNativeAsync& operation, void *boxed) {
    // Semaphore cancellation can acknowledge while walking the task tree.
    auto *task = acknowledgeNative(operation);
    gcWrite(task);
    task->outcome = boxed;
    enqueue(task);
}

void completeNative(TaskLock& lock, LyraNativeAsync& operation, void *boxed) {
    auto *task = acknowledgeNative(operation);
    auto& domain = *task->domain;
    // Native operations have no user frame to resume. Their waiters run on their own domains.
    require(!task->firstChild && !task->nativeCleanups && !task->deadlineWatch && task->cleanupOffset == SIZE_MAX,
        "native operation owns task cleanup");
    task->state = LYRA_TASK_RUNNING;
    const auto stopped = task->cancelRequested.load();
    finish(lock, task, stopped ? LYRA_TASK_CANCELLED : LYRA_TASK_COMPLETED, stopped ? nullptr : boxed);
    if (!domain.pooled && !domain.first) notify(*domain.executor);
    settleDomain(domain);
}

void nativeStep(TaskLock& lock, LyraTask *self) {
    auto& operation = *self->native;
    if (cancelled(self)) { finish(lock, self, LYRA_TASK_CANCELLED, nullptr); return; }
    if (operation.state == LyraNativeAsync::State::Done) {
        finish(lock, self, LYRA_TASK_COMPLETED, self->outcome);
        return;
    }
    require(operation.state == LyraNativeAsync::State::Cold, "native operation resumed before acknowledgement");
    auto& domain = *self->domain;
    ++domain.loopUsers;
    if (!domain.pooled) {
        ++domain.executor->leases;
        notify(*domain.executor);
    }
    self->state = LYRA_TASK_SUSPENDED;
    operation.state = LyraNativeAsync::State::Pending;
    if (!operation.submit(&operation, operation.data)) completeNative(lock, operation, operation.rejected);
}

struct PermitWait;
struct AsyncSemaphore {
    int64_t available;
    PermitWait *first{}, *last{};
    bool draining{};
};

struct PermitRelease { AsyncSemaphore *semaphore; int64_t permits; };

struct PermitWait {
    AsyncSemaphore *semaphore;
    LyraTask *scope;
    int64_t permits;
    LyraNativeAsync *operation{};
    PermitWait *previous{}, *next{};
    uint8_t *granted;
    bool queued{};
};

void finishPermitWait(PermitWait& wait) {
    auto& semaphore = *wait.semaphore;
    gcWrite(&semaphore);
    if (wait.previous) { gcWrite(wait.previous); wait.previous->next = wait.next; }
    else semaphore.first = wait.next;
    if (wait.next) { gcWrite(wait.next); wait.next->previous = wait.previous; }
    else semaphore.last = wait.previous;
    wait.previous = wait.next = nullptr;
    wait.queued = false;
    readyNative(*wait.operation, wait.granted);
    wait.operation = nullptr;
}

bool containsScope(LyraTask *scope, LyraTask *owner) {
    while (scope && scope != owner && !scope->cleanupTask) scope = scope->owner;
    return scope == owner;
}

void drainPermits(AsyncSemaphore& semaphore);

void releasePermits(LyraTask *self, void *storage) {
    auto& release = *static_cast<PermitRelease *>(storage);
    TaskLock lock;
    release.semaphore->available += release.permits;
    drainPermits(*release.semaphore);
    finish(lock, self, LYRA_TASK_COMPLETED, nullptr);
}

// The task lock covers cancellation, the queue, and cleanup ownership at delivery.
void drainPermits(AsyncSemaphore& semaphore) {
    if (semaphore.draining) return;
    semaphore.draining = true;
    while (auto *wait = semaphore.first) {
        if (cancelled(wait->operation->task)) continue;
        if (cancelled(wait->scope)) {
            if (wait->queued) finishPermitWait(*wait);
            continue;
        }
        if (semaphore.available < wait->permits) break;
        auto *release = ::new (lyraGcAllocTyped<PermitRelease, offsetof(PermitRelease, semaphore)>())
            PermitRelease{&semaphore, wait->permits};
        lyraRuntime::GcNativeRoots keepRelease(release);
        auto *cleanup = lyraTaskCreate(releasePermits, release);
        lyraRuntime::GcNativeRoots keepCleanup(cleanup);
        require(attachCleanup(wait->scope, cleanup), "invalid semaphore cleanup");
        semaphore.available -= wait->permits;
        *wait->granted = 1;
        finishPermitWait(*wait);
    }
    semaphore.draining = false;
}

struct LocalScope {
    const void *key;
    void *boxed;
    LyraTask *body;
    bool installed;
};

void localScopeStep(LyraTask *self, void *storage) {
    auto *scope = static_cast<LocalScope *>(storage);
    if (lyraTaskCancelRequested(self)) { lyraTaskFinishCancelled(self); return; }
    if (!scope->installed) {
        require(lyraContextEnter(lyraContextWithLocal(lyraContextCurrent(), scope->key, scope->boxed)), "cannot install task local scope");
        scope->installed = true;
    }
    const LyraException *error;
    switch (lyraTaskAwaitValue(self, scope->body, &error)) {
        case LYRA_AWAIT_PENDING: return;
        case LYRA_AWAIT_VALUE: lyraTaskComplete(self, lyraTaskOutcome(scope->body)); return;
        case LYRA_AWAIT_EXCEPTION: lyraTaskFail(self, error); return;
        case LYRA_AWAIT_CANCELLED: case LYRA_AWAIT_CYCLE: require(false, "unexpected ordinary await status"); return;
    }
}

}

const LyraContext *lyraContextCurrent() { return currentTask ? currentTask->context : workerContext; }

uint8_t lyraContextEnter(const LyraContext *context) {
    if (!currentTask) return false;
    TaskLock lock;
    auto deadline = lyraContextDeadline(context);
    auto previous = lyraContextDeadline(currentTask->context);
    if (previous >= 0 && (deadline < 0 || previous < deadline)) return false;
    gcWrite(currentTask);
    currentTask->context = context;
    currentTask->deadline.store(deadline, std::memory_order_relaxed);
    if (deadline != previous) {
        stopDeadline(currentTask);
        armDeadline(currentTask, lyraContextRemaining(context));
    }
    return true;
}

LyraDomain *lyraDomainCreate() {
    auto *executor = allocateRuntime<Executor>("cannot allocate executor");
    auto *domain = allocateRuntime<LyraDomain>("cannot allocate execution domain");
    domain->executor = executor;
    initExecutor(*executor, false);
    return domain;
}

int64_t lyraTaskParallelism() { return static_cast<int64_t>(parallelWorkerCount()); }

size_t lyraDomainRun(LyraDomain *domain) {
    auto& executor = *domain->executor;
    {
        TaskLock lock;
        require(!domain->pooled && !executor.running && !currentExecutor, "event loop is not reentrant");
        executor.running = true;
        executor.steps = 0;
        refresh(executor);
    }
    currentExecutor = &executor;
    { GcBlocking gc; uv_run(&executor.loop, UV_RUN_DEFAULT); }
    currentExecutor = nullptr;
    TaskLock lock;
    auto steps = executor.steps;
    executor.running = false;
    return steps;
}

void lyraDomainDestroy(LyraDomain *domain) {
    auto *executor = domain->executor;
    {
        TaskLock lock;
        require(!domain->pooled && domain->live == 0 && !executor->running, "cannot close a domain with live tasks or a running event loop");
        if (executor->pool) for (size_t index = 0; index < executor->pool->workerCount; ++index) {
            auto& worker = executor->pool->workers[index];
            worker.stopping = true;
            require(uv_async_send(&worker.inbox) == 0, "cannot stop parallel executor");
        }
        closeExecutor(*executor);
    }
    if (auto *pool = executor->pool) {
        GcBlocking gc;
        for (size_t index = 0; index < pool->workerCount; ++index)
            require(uv_thread_join(&pool->workers[index].thread) == 0, "cannot join parallel executor");
        free(pool->workers);
        free(pool);
    }
    { GcBlocking gc; uv_run(&executor->loop, UV_RUN_DEFAULT); }
    require(uv_loop_close(&executor->loop) == 0, "event loop has unclosed handles");
    free(executor);
    free(domain);
}

LyraTask *lyraTaskCreate(LyraTaskStep step, void *frame) {
    auto *memory = lyraGcAllocTyped<LyraTask,
        offsetof(LyraTask, frame), offsetof(LyraTask, outcome), offsetof(LyraTask, error),
        offsetof(LyraTask, nextReady), offsetof(LyraTask, firstWaiter), offsetof(LyraTask, nextWaiter),
        offsetof(LyraTask, waitingOn), offsetof(LyraTask, nextWaitSearch), offsetof(LyraTask, wait),
        offsetof(LyraTask, owner), offsetof(LyraTask, firstChild), offsetof(LyraTask, lastChild),
        offsetof(LyraTask, previousChild), offsetof(LyraTask, nextChild), offsetof(LyraTask, failures),
        offsetof(LyraTask, cancelledCleanups), offsetof(LyraTask, context),
        offsetof(LyraTask, native), offsetof(LyraTask, nativeCleanups)>();
    auto *task = ::new (memory) LyraTask{};
    task->step = step;
    task->frame = frame;
    task->state = LYRA_TASK_COLD;
    return task;
}

#if defined(LYRA_TEST_PRECISE_ROOTS) || defined(LYRA_PRECISE_GC)
extern "C" LyraTask *lyraTaskCreateDescribed(LyraTaskStep step, void *frame) {
    auto *task = lyraTaskCreate(step, frame);
    task->describedFrame = true;
    return task;
}
#endif

#ifdef LYRA_TEST_PRECISE_ROOTS
int64_t lyraTestGcTrace(uint64_t decoy) {
    TaskLock lock;
    require(!blockingTask && (!currentExecutor || (currentTask && !currentExecutor->worker && !currentExecutor->pool)),
        "precise roots probe needs a synchronous call or a task on one executor");
    return lyraGcTraceClasses(currentTask, decoy);
}
#endif

LyraTask *lyraTaskNative(LyraNativeSubmit submit, LyraNativeCancel cancel, void *data, void *rejected, LyraNativeWait wait) {
    auto *memory = lyraGcAllocTyped<LyraNativeAsync, offsetof(LyraNativeAsync, data), offsetof(LyraNativeAsync, rejected), offsetof(LyraNativeAsync, task)>();
    auto *operation = ::new (memory) LyraNativeAsync{submit, cancel, data, rejected, nullptr, LyraNativeAsync::State::Cold, wait};
    auto *task = lyraTaskCreate(nullptr, operation);
    task->native = operation;
    operation->task = task;
    return task;
}

bool lyraNativeTryComplete(LyraNativeAsync *operation, void *boxed, LyraTask *cleanup, LyraTask *owner) {
    TaskLock lock;
    if (cancelled(operation->task)) return false;
    if (cleanup) {
        auto* scope = operation->task->owner;
        if (owner) {
            if (!containsScope(scope, owner) || cancelled(owner)) return false;
            scope = owner;
        }
        require(scope && attachCleanup(scope, cleanup), "invalid native cleanup task");
    }
    completeNative(lock, *operation, boxed);
    return true;
}

bool lyraNativeTryCompleteTransfer(LyraNativeAsync *operation, void *boxed, void (*prepare)(void *), void *data) {
    TaskLock lock;
    if (cancelled(operation->task)) return false;
    prepare(data);
    completeNative(lock, *operation, boxed);
    return true;
}

bool lyraNativeCancelled(LyraNativeAsync *operation) {
    TaskLock lock;
    return cancelled(operation->task);
}

uv_loop_t* lyraNativeLoop(LyraNativeAsync *operation) { return &operation->task->domain->executor->loop; }

void lyraNativeComplete(LyraNativeAsync *operation, void *boxed) {
    TaskLock lock;
    completeNative(lock, *operation, boxed);
}

void lyraNativeKeepCleanup(LyraTask *cleanup) {
    TaskLock lock;
    require(currentTask && attachCleanup(currentTask, cleanup), "invalid native cleanup task");
}

extern "C" LyraTask* lyraResourceScopeCurrent() { return currentTask; }

extern "C" uint8_t lyraResourceScopeCancelled(LyraTask* owner) {
    TaskLock lock;
    return cancelled(owner);
}

extern "C" AsyncSemaphore *lyraAsyncSemaphoreCreate(int64_t capacity) {
    return ::new (lyraGcAllocTyped<AsyncSemaphore, offsetof(AsyncSemaphore, first), offsetof(AsyncSemaphore, last)>())
        AsyncSemaphore{capacity};
}

extern "C" LyraTask *lyraAsyncSemaphoreAcquire(AsyncSemaphore *semaphore, LyraTask *scope, int64_t permits) {
    auto *granted = static_cast<uint8_t *>(lyraGcAllocAtomic(sizeof(uint8_t)));
    lyraRuntime::GcNativeRoots keepGrant(granted);
    *granted = 0;
    auto *wait = ::new (lyraGcAllocTyped<PermitWait, offsetof(PermitWait, semaphore), offsetof(PermitWait, scope),
        offsetof(PermitWait, operation), offsetof(PermitWait, previous), offsetof(PermitWait, next), offsetof(PermitWait, granted)>())
        PermitWait{.semaphore = semaphore, .scope = scope, .permits = permits, .granted = granted};
    lyraRuntime::GcNativeRoots keepWait(wait);
    return lyraTaskNative([](LyraNativeAsync *operation, void *storage) {
        auto& wait = *static_cast<PermitWait *>(storage);
        if (!containsScope(operation->task->owner, wait.scope)) return false;
        auto& semaphore = *wait.semaphore;
        gcWrite(&wait);
        gcWrite(&semaphore);
        wait.operation = operation;
        wait.previous = semaphore.last;
        if (semaphore.last) { gcWrite(semaphore.last); semaphore.last->next = &wait; }
        else semaphore.first = &wait;
        semaphore.last = &wait;
        wait.queued = true;
        drainPermits(semaphore);
        return true;
    }, [](void *storage) {
        auto& wait = *static_cast<PermitWait *>(storage);
        finishPermitWait(wait);
        drainPermits(*wait.semaphore);
    }, wait, granted, LyraNativeWait::Semaphore);
}

extern "C" uint8_t lyraResourceScopeAdopt(LyraTask* owner, LyraTask* cleanup) {
    TaskLock lock;
    for (auto* scope = blockingTask ? blockingTask : currentTask; scope; scope = scope->owner) {
        if (scope == owner) return attachCleanup(owner, cleanup);
        if (scope->cleanupTask) break;
    }
    return false;
}

LyraChannel *lyraChannelCreate(int64_t capacity, const void *closedType, const LyraException **error) {
    if (capacity < 0 || static_cast<uint64_t>(capacity) > SIZE_MAX / sizeof(void *)) {
        constexpr char message[] = "Channel capacity is outside the supported range";
        *error = lyraExceptionCreate(lyraStringFromBytes(message, sizeof(message) - 1));
        return nullptr;
    }
    auto *channel = ::new (lyraGcAllocTyped<LyraChannel, offsetof(LyraChannel, items)>()) LyraChannel{};
    channel->capacity = static_cast<size_t>(capacity);
    channel->closedType = closedType;
    return channel;
}

LyraTask *lyraChannelSend(LyraChannel *channel, void *boxed) {
    auto& set = makeWait(1, false);
    set.choices[0] = {.kind = WaitKind::Send, .channel = channel, .boxed = boxed, .set = &set};
    return set.task;
}

LyraTask *lyraChannelReceive(LyraChannel *channel, LyraChannelPack pack) {
    auto& set = makeWait(1, false);
    set.choices[0] = {.kind = WaitKind::Receive, .channel = channel, .pack = pack, .set = &set};
    return set.task;
}

uint8_t lyraChannelTrySend(LyraChannel *channel, void *boxed) {
    TaskLock lock;
    return sendMessage(*channel, boxed, lyraContextClock());
}

uint8_t lyraChannelTryReceive(LyraChannel *channel, void **boxed) {
    TaskLock lock;
    *boxed = nullptr;
    return receiveMessage(*channel, *boxed, lyraContextClock());
}

void lyraChannelClose(LyraChannel *channel) {
    TaskLock lock;
    if (channel->closed) return;
    channel->closed = true;
    auto now = lyraContextClock();
    while (channel->senders.first || channel->receivers.first) {
        auto *sender = channel->senders.first;
        auto *receiver = channel->receivers.first;
        if (sender && (!receiver || sender->ticket < receiver->ticket)) {
            if (eligible(*sender, now)) commitChoice(*sender, nullptr, true);
        } else if (eligible(*receiver, now)) commitChoice(*receiver, channel->count ? popMessage(*channel) : nullptr);
    }
}

LyraTask *lyraTaskSleep(int64_t milliseconds) {
    auto& set = makeWait(1, false);
    set.choices[0] = {.kind = WaitKind::Timer, .time = milliseconds, .set = &set};
    return set.task;
}

LyraTask *lyraTaskSelect(size_t arms) { return makeWait(arms, true).task; }

void lyraTaskSelectArm(LyraTask *select, size_t index, const LyraTask *operation) {
    auto& choice = select->wait->choices[index];
    gcWrite(&choice);
    choice = operation->wait->choices[0];
    choice.set = select->wait;
    choice.source = operation;
}

void lyraTaskSetCleanupOffset(LyraTask *task, size_t offset) {
    TaskLock lock;
    task->cleanupOffset = offset;
}

void lyraTaskCreatedAt(LyraTask *task, const char *file, uint64_t line, uint64_t column) {
    task->createdFile = file;
    task->createdLine = line;
    task->createdColumn = column;
}

LyraTask *lyraTaskBlocking(LyraBlockingBody body, void *environment) {
    auto *memory = lyraGcAllocTyped<BlockingClosure, offsetof(BlockingClosure, environment), offsetof(BlockingClosure, result),
        offsetof(BlockingClosure, outcome) + offsetof(LyraCallOutcome, error)>();
    auto *closure = ::new (memory) BlockingClosure{body, environment, nullptr, {}, false};
    return lyraTaskCreate(blockingStep, closure);
}

LyraTask *lyraTaskWithLocal(const void *key, void *boxed, LyraTask *body) {
    auto *memory = lyraGcAllocTyped<LocalScope, offsetof(LocalScope, key), offsetof(LocalScope, boxed), offsetof(LocalScope, body)>();
    auto *scope = ::new (memory) LocalScope{key, boxed, body, false};
    return lyraTaskCreate(localScopeStep, scope);
}

void lyraTaskSharedCopy(void *destination, const void *source, size_t bytes) {
    uv_once(&sharedInitialized, [] { lyraRuntime::initMutex(sharedAccess); });
    lyraRuntime::Lock lock(sharedAccess);
    memcpy(destination, source, bytes);
}

void lyraTaskStart(LyraDomain *domain, LyraTask *task) {
    TaskLock lock;
    startTask(domain, task);
}

LyraTask *lyraTaskSpawn(LyraTask *parent, LyraTask *target) {
    TaskLock lock;
    require(parent->state == LYRA_TASK_RUNNING && currentTask == parent, "spawn requires the current running task");
    startChild(parent, target, true, parent->domain);
    return target;
}

LyraTask *lyraTaskParallel(LyraTask *parent, LyraTask *target) {
    TaskLock lock;
    require(parent->state == LYRA_TASK_RUNNING && currentTask == parent, "parallel requires the current running task");
    if (target->state != LYRA_TASK_COLD) return target;
    auto& host = *parent->domain->executor;
    auto& pool = parallelPool(host);
    auto next = [&]() -> Executor* { return &pool.workers[pool.next++ % pool.workerCount]; };
    auto *executor = next();
    if (executor == &host && pool.workerCount > 1) executor = next();
    startParallelChild(parent, target, *executor, false);
    return target;
}

extern "C" int64_t lyraTaskReserveWorkerRange(int64_t count) {
    TaskLock lock;
    auto& pool = parallelPool(*currentTask->domain->executor);
    const auto first = pool.next % pool.workerCount;
    pool.next += static_cast<size_t>(count);
    return static_cast<int64_t>(first);
}

extern "C" void lyraTaskSpawnOnWorker(int64_t index, LyraTask *target) {
    TaskLock lock;
    auto *parent = currentTask;
    auto& pool = *parent->domain->executor->pool;
    // Keep independently accepting service domains on distinct workers.
    startParallelChild(parent, target, pool.workers[static_cast<size_t>(index) % pool.workerCount], true);
}

extern "C" void lyraTaskSpawnSibling(LyraTask *target) {
    TaskLock lock;
    auto *owner = currentTask->owner;
    startChild(owner, target, true, currentTask->domain);
}

int lyraTaskRunRoot(LyraTask *task, const void *cycleErrorType) {
    lyraRuntime::GcNativeRoots roots(task);
    auto *domain = lyraDomainCreate();
    domain->cycleErrorType = cycleErrorType;
    lyraTaskStart(domain, task);
    lyraDomainRun(domain);
    require(domain->live == 0, "no runnable work can complete the root task group");
    int status = task->state == LYRA_TASK_COMPLETED ? EXIT_SUCCESS : EXIT_FAILURE;
    if (task->state == LYRA_TASK_CANCELLED) fputs("Lyra runtime: async entry was cancelled\n", stderr);
    if (task->error) lyraExceptionReport(task->error);
    lyraDomainDestroy(domain);
    return status;
}

lyraRuntime::TaskSnapshot lyraRuntime::captureTasks(const LyraTask *root) {
    GcCallbackScope gc;
    uv_once(&taskStateInitialized, [] { initMutex(taskState); });
    TaskSnapshot result;
    if (uv_mutex_trylock(&taskState) != 0) {
        result.busy = true;
        return result;
    }
    struct Unlock { ~Unlock() { uv_mutex_unlock(&taskState); } } unlock;
    constexpr size_t maxTasks = 256;
    std::vector<const LyraTask *> pending;
    std::unordered_map<const LyraTask *, size_t> ids;
    auto enqueue = [&](const LyraTask *task) -> size_t {
        if (auto found = ids.find(task); found != ids.end()) return found->second;
        if (pending.size() == maxTasks) { result.truncated = true; return 0; }
        pending.push_back(task);
        ids.emplace(task, pending.size());
        return pending.size();
    };
    enqueue(root);
    for (size_t index = 0; index < pending.size(); ++index) {
        const auto *task = pending[index];
        const auto target = task->waitingOn ? enqueue(task->waitingOn) : 0;
        const auto owner = task->owner ? enqueue(task->owner) : 0;
        for (auto *child = task->firstChild; child && !result.truncated; child = child->nextChild) enqueue(child);
        constexpr const char *states[]{"cold", "ready", "running", "suspended", "completed", "failed", "cancelled"};
        constexpr const char *waits[]{"channel-send", "channel-receive", "timer"};
        const char *reason = nullptr;
        if (task->state == LYRA_TASK_SUSPENDED) {
            if (task->waitingOn) reason = "await";
            else if (task->joining || task->resumeAfterChildren) reason = "children";
            else if (task->blocking) reason = "blocking";
            else if (task->native) reason = task->native->wait == LyraNativeWait::Semaphore ? "semaphore" : "native-io";
            else if (task->wait) reason = task->wait->selecting ? "select" : waits[static_cast<size_t>(task->wait->choices[0].kind)];
            else reason = "suspended";
        }
        result.entries.push_back({index + 1, owner, target, states[task->state], reason,
            {task->createdFile, task->createdLine, task->createdColumn}, task->waitingSite ? *task->waitingSite : LyraTaskSite{},
            task->cancelRequested.load(std::memory_order_relaxed)});
    }
    return result;
}

LyraAwaitStatus lyraTaskAwaitValue(LyraTask *waiter, LyraTask *target, const LyraException **error) {
    return lyraTaskAwaitValueAt(waiter, target, error, nullptr);
}

LyraAwaitStatus lyraTaskAwaitValueAt(LyraTask *waiter, LyraTask *target, const LyraException **error, const LyraTaskSite *site) {
    *error = nullptr;
    // A completed target needs no changes to the wait graph.
    if (target->outcomeReady.load(std::memory_order_acquire) && !waiter->cancelRequested.load(std::memory_order_acquire))
        return LYRA_AWAIT_VALUE;
    TaskLock lock;
    auto status = awaitTask(waiter, target, site);
    if (status == LYRA_AWAIT_CYCLE) {
        *error = cycleError(waiter, "await would create a task wait cycle");
        return LYRA_AWAIT_EXCEPTION;
    }
    if (status == LYRA_AWAIT_EXCEPTION) *error = target->error;
    if (status == LYRA_AWAIT_CANCELLED) {
        if (waiter->failures && !waiter->cancelRequested) {
            finish(lock, waiter, LYRA_TASK_FAILED, nullptr);
            return LYRA_AWAIT_PENDING;
        }
        gcWrite(waiter);
        waiter->error = target->error;
        requestCancel(waiter);
        finish(lock, waiter, LYRA_TASK_CANCELLED, nullptr);
        return LYRA_AWAIT_PENDING;
    }
    return status;
}

LyraAwaitStatus lyraTaskAwaitOutcome(LyraTask *waiter, LyraTask *target, const LyraException **error) {
    return lyraTaskAwaitOutcomeAt(waiter, target, error, nullptr);
}

LyraAwaitStatus lyraTaskAwaitOutcomeAt(LyraTask *waiter, LyraTask *target, const LyraException **error, const LyraTaskSite *site) {
    TaskLock lock;
    cancelled(waiter);
    auto status = awaitTask(waiter, target, site);
    *error = status == LYRA_AWAIT_CYCLE ? cycleError(waiter, "awaitOutcome would create a task wait cycle") : nullptr;
    return status;
}

void lyraTaskSuspend(LyraTask *task) {
    TaskLock lock;
    require(task->state == LYRA_TASK_RUNNING, "only a running task can suspend");
    task->state = LYRA_TASK_SUSPENDED;
    if (task->cancelRequested) enqueue(task);
}

void lyraTaskWake(LyraTask *task) {
    TaskLock lock;
    if (task->state == LYRA_TASK_SUSPENDED && !task->waitingOn && !task->wait && !task->blocking && !task->native &&
        !task->joining && !task->resumeAfterChildren) enqueue(task);
}

void lyraTaskBlock(LyraTask *task, LyraNativeWork work, void *nativeData) {
    TaskLock lock;
    require(task->state == LYRA_TASK_RUNNING, "only a running task can schedule native work");
    if (task->cancelRequested) {
        enqueue(task);
        return;
    }
    auto *request = static_cast<BlockingRequest *>(calloc(1, sizeof(BlockingRequest)));
    require(request != nullptr, "cannot allocate native work request");
    request->task = task;
    request->work = work;
    request->nativeData = nativeData;
    request->payloadRoot = lyraGcRootCreate(nativeData);
    request->context = task->context;
    request->request.data = request;
    task->state = LYRA_TASK_SUSPENDED;
    task->blocking = request;
    ++task->domain->loopUsers;
    require(uv_queue_work(&task->domain->executor->loop, &request->request, runBlocking, finishBlocking) == 0, "cannot schedule native work");
}

void lyraTaskComplete(LyraTask *task, void *value) {
    TaskLock lock;
    if (task->cancelRequested) finish(lock, task, LYRA_TASK_CANCELLED, nullptr);
    else finish(lock, task, LYRA_TASK_COMPLETED, value);
}

void lyraTaskFail(LyraTask *task, const LyraException *error) {
    TaskLock lock;
    gcWrite(task);
    task->error = error;
    finish(lock, task, LYRA_TASK_FAILED, nullptr);
}

void lyraTaskRequestCancel(LyraTask *task) {
    TaskLock lock;
    requestCancel(task);
}

int lyraTaskCancelRequested(LyraTask *task) {
    if (task->cancelRequested.load(std::memory_order_acquire)) return true;
    auto deadline = task->deadline.load(std::memory_order_relaxed);
    if (deadline < 0 || lyraContextClock() < deadline) return false;
    TaskLock lock;
    return cancelled(task);
}

int lyraBlockingCancelled() { return blockingTask && lyraTaskCancelRequested(blockingTask); }

int lyraCancellationRequested() {
    auto *task = blockingTask ? blockingTask : currentTask;
    return task && lyraTaskCancelRequested(task);
}

int lyraCancellationPoll(int immediate) {
    auto *task = blockingTask ? blockingTask : currentTask;
    if (!task || lyraCancellationShielded()) return false;
    if (task->cancelRequested.load(std::memory_order_acquire)) return true;
    auto deadline = task->deadline.load(std::memory_order_relaxed);
    if (deadline < 0 || (!immediate && (deadlinePolls++ & 31u)) || lyraContextClock() < deadline) return false;
    TaskLock lock;
    return cancelled(task);
}

void lyraTaskFinishCancelled(LyraTask *task) { lyraTaskFinishCancelledWithFailure(task, nullptr); }

void lyraTaskFinishCancelledWithFailure(LyraTask *task, const LyraException *cleanup) {
    TaskLock lock;
    require(task->cancelRequested, "task has no cancellation request");
    if (cleanup) {
        gcWrite(task);
        task->error = task->error ? lyraExceptionAddCleanupFailure(task->error, cleanup) : cleanup;
    }
    finish(lock, task, LYRA_TASK_CANCELLED, nullptr);
}

LyraTaskState lyraTaskState(const LyraTask *task) {
    TaskLock lock;
    return task->state;
}

void *lyraTaskOutcome(const LyraTask *task) {
    // The result is immutable once publish has released it to observers.
    require(task->outcomeReady.load(std::memory_order_acquire), "task has no successful outcome");
    return task->outcome;
}

const LyraException *lyraTaskException(const LyraTask *task) {
    TaskLock lock;
    require(isTerminal(task), "task has not finished cleanup");
    return task->error;
}

LyraList *lyraTaskCancellationFailures(const LyraTask *task) {
    const LyraException *error;
    {
        TaskLock lock;
        require(task->state == LYRA_TASK_CANCELLED, "task has not finished cancellation");
        error = task->error;
    }
    return error ? lyraExceptionCleanupFailures(error) : lyraListCreate(lyraGcTypeLayout<const LyraException*, 0>(), 0);
}
