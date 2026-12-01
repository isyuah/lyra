#include "sync.h"
#include "managed.h"

#include <atomic>
#include <cstdlib>
#include <new>
#include <uv.h>

struct LyraMutex {
    uv_mutex_t handle;
};

struct LyraRwLock { uv_rwlock_t handle; };

struct LyraAtomicInt {
    std::atomic<int64_t> value;
};

static_assert(std::atomic<int64_t>::is_always_lock_free);

LyraMutex *lyraMutexCreate() {
    auto *mutex = ::new (lyraGcAllocAtomic(sizeof(LyraMutex))) LyraMutex{};
    if (uv_mutex_init_recursive(&mutex->handle)) std::abort();
    lyraGcFinalizeUnordered(mutex, [](void *object, void *) {
        uv_mutex_destroy(&static_cast<LyraMutex *>(object)->handle);
    });
    return mutex;
}

void lyraMutexLock(LyraMutex *mutex) {
    { lyraRuntime::GcBlocking gc; uv_mutex_lock(&mutex->handle); }
    lyraCancellationShieldEnter();
    lyraGcKeepAlive(mutex);
}

void lyraMutexUnlock(LyraMutex *mutex) {
    uv_mutex_unlock(&mutex->handle);
    lyraCancellationShieldLeave();
    lyraGcKeepAlive(mutex);
}

extern "C" LyraRwLock *lyraRwLockCreate() {
    auto *lock = ::new (lyraGcAllocAtomic(sizeof(LyraRwLock))) LyraRwLock{};
    if (uv_rwlock_init(&lock->handle)) std::abort();
    lyraGcFinalizeUnordered(lock, [](void *object, void *) {
        uv_rwlock_destroy(&static_cast<LyraRwLock *>(object)->handle);
    });
    return lock;
}

extern "C" void lyraRwLockAcquire(LyraRwLock *lock, uint8_t writing) {
    {
        lyraRuntime::GcBlocking gc;
        if (writing) uv_rwlock_wrlock(&lock->handle);
        else uv_rwlock_rdlock(&lock->handle);
    }
    lyraCancellationShieldEnter();
    lyraGcKeepAlive(lock);
}

extern "C" void lyraRwLockRelease(LyraRwLock *lock, uint8_t writing) {
    if (writing) uv_rwlock_wrunlock(&lock->handle);
    else uv_rwlock_rdunlock(&lock->handle);
    lyraCancellationShieldLeave();
    lyraGcKeepAlive(lock);
}

LyraAtomicInt *lyraAtomicIntCreate(int64_t value) {
    return ::new (lyraGcAllocAtomic(sizeof(LyraAtomicInt))) LyraAtomicInt{value};
}

int64_t lyraAtomicIntLoad(const LyraAtomicInt *number) {
    return number->value.load(std::memory_order_seq_cst);
}

void lyraAtomicIntStore(LyraAtomicInt *number, int64_t value) {
    number->value.store(value, std::memory_order_seq_cst);
}

int64_t lyraAtomicIntFetchAdd(LyraAtomicInt *number, int64_t amount) {
    return number->value.fetch_add(amount, std::memory_order_seq_cst);
}

uint8_t lyraAtomicIntCompareExchange(LyraAtomicInt *number, int64_t expected, int64_t replacement) {
    return number->value.compare_exchange_strong(expected, replacement, std::memory_order_seq_cst);
}
