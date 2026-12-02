#include "managed.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef LYRA_PRECISE_GC
#include <array>
#include <barrier>
#include <thread>
#endif

namespace {

void check(bool condition, const char *message) {
    if (!condition) {
        fprintf(stderr, "managed test: %s\n", message);
        exit(EXIT_FAILURE);
    }
}

struct Value {
    int64_t number;
};

struct Closure {
    int64_t (*invoke)(const Value *);
    Value *capture;
};

struct Collection {
    Value *entries[2];
    Closure *closure;
    char *bytes;
};

int64_t readCapture(const Value *value) {
    return value->number;
}

[[gnu::noinline]] LyraGcRoot *makeGraph() {
    auto *collection = lyraGcAllocTyped<Collection, offsetof(Collection, entries), offsetof(Collection, entries) + sizeof(Value *),
        offsetof(Collection, closure), offsetof(Collection, bytes)>();
    check(!collection->entries[0] && !collection->entries[1] && !collection->closure && !collection->bytes, "traced allocation was not zeroed");
    collection->entries[0] = lyraGcAllocTyped<Value>();
    collection->entries[1] = collection->entries[0];
    collection->closure = lyraGcAllocTyped<Closure, offsetof(Closure, capture)>();
    collection->closure->invoke = readCapture;
    collection->closure->capture = collection->entries[0];
    collection->closure->capture->number = 314;
    collection->bytes = static_cast<char *>(lyraGcAllocAtomic(6));
    memcpy(collection->bytes, "alive", 6);
    return lyraGcRootCreate(collection);
}

#ifdef LYRA_PRECISE_GC
unsigned finalizedLargeObjects;

void collectsLargeObjectsWithoutYoungChurn() {
    constexpr unsigned count = 160;
    for (unsigned index = 0; index < count; ++index) {
        auto* buffer = lyraGcAllocAtomic(128 * 1024);
        lyraGcFinalizeUnordered(buffer, [](void*, void*) { ++finalizedLargeObjects; });
        lyraGcPoll();
    }
    check(finalizedLargeObjects != 0, "old generation grew without an automatic collection");
    lyraGcCollect();
    check(finalizedLargeObjects == count, "a large-object finalizer was lost or repeated");
}

void keepsThreadLocalAllocationsAcrossStops() {
    struct Link { size_t number; Link* next; };
    constexpr size_t workers = 4, rounds = 16, length = 179;
    std::barrier ready(workers + 1), collected(workers + 1);
    std::array<std::thread, workers> threads;
    for (size_t worker = 0; worker < workers; ++worker) threads[worker] = std::thread([&, worker] {
        lyraRuntime::GcCallbackScope attached;
        Link* head = nullptr;
        lyraRuntime::GcNativeRoots roots(head);
        for (size_t round = 0; round < rounds; ++round) {
            head = nullptr;
            auto start = (worker * rounds + round) * length;
            for (size_t index = 0; index < length; ++index) {
                auto* link = lyraGcAllocTyped<Link, offsetof(Link, next)>();
                check(!link->next, "reused slot was not cleared before publication");
                link->number = start + index;
                link->next = head;
                head = link;
                lyraGcPoll();
            }
            auto* original = head;
            {
                lyraRuntime::GcBlocking parked;
                ready.arrive_and_wait();
                collected.arrive_and_wait();
            }
            check(head == original, "parked thread's object changed address");
            auto* cursor = head;
            for (size_t remaining = length; remaining != 0; --remaining) {
                check(cursor && cursor->number == start + remaining - 1, "cross-thread collection lost the chain");
                cursor = cursor->next;
            }
            check(!cursor, "two live objects aliased after collection");
        }
    });
    for (size_t round = 0; round < rounds; ++round) {
        {
            lyraRuntime::GcBlocking parked;
            ready.arrive_and_wait();
        }
        lyraGcCollect();
        {
            lyraRuntime::GcBlocking parked;
            collected.arrive_and_wait();
        }
    }
    for (auto& thread : threads) thread.join();
}

void keepsWritesToPromotedObjectsAcrossStops() {
    struct Link { size_t number; Link* next; };
    auto* shared = lyraGcAllocTyped<Link, offsetof(Link, next)>(3);
    Link* local = nullptr;
    Link* sharedChild = nullptr;
    Link* localChild = nullptr;
    lyraRuntime::GcNativeRoots roots(shared, local, sharedChild, localChild);
    std::barrier initialized(2), resume(2);
    std::thread writer([&] {
        lyraRuntime::GcCallbackScope attached;
        lyraRuntime::gcWrite(&shared[2].next);
        shared[2].next = shared;
        local = lyraGcAllocTyped<Link, offsetof(Link, next)>(3);
        {
            lyraRuntime::GcBlocking parked;
            initialized.arrive_and_wait();
            resume.arrive_and_wait();
        }
        lyraRuntime::gcWrite(&shared[2].next);
        shared[2].next = sharedChild;
        lyraRuntime::gcWrite(&local[2].next);
        local[2].next = localChild;
    });
    {
        lyraRuntime::GcBlocking parked;
        initialized.arrive_and_wait();
    }

    auto churn = [] {
        // Allow two nursery collections even at the maximum 16 MiB nursery budget.
        for (size_t bytes = 0; bytes < 32 * 1024 * 1024; bytes += 4096) {
            lyraGcAllocAtomic(4096);
            lyraGcPoll();
        }
    };
    auto makeChild = [](size_t number) {
        auto* child = lyraGcAllocTyped<Link, offsetof(Link, next)>();
        child->number = number;
        lyraGcFinalizeUnordered(child, [](void*, void*) { check(false, "promoted object lost its newly linked child"); });
        return child;
    };
    churn();
    sharedChild = makeChild(41);
    localChild = makeChild(42);
    {
        lyraRuntime::GcBlocking parked;
        resume.arrive_and_wait();
        writer.join();
    }
    sharedChild = localChild = nullptr;
    churn();
    check(shared[2].next->number == 41 && local[2].next->number == 42, "cross-thread writes lost reachable payloads");
    lyraGcFinalizeUnordered(shared[2].next, nullptr);
    lyraGcFinalizeUnordered(local[2].next, nullptr);
}
#endif

}

int main() {
    auto *empty = lyraGcAllocAtomic(0);
    check(empty != lyraGcAllocAtomic(0), "distinct empty objects must have distinct identities");
    auto *local = lyraGcAllocTyped<Value>();
    lyraRuntime::GcNativeRoots roots(local);
    local->number = 41;
    auto *root = makeGraph();
    for (int round = 0; round < 4; ++round) {
        for (int index = 0; index < 4096; ++index) lyraGcAllocAtomic(192);
        lyraGcCollect();
    }
    auto *collection = static_cast<Collection *>(lyraGcRootGet(root));
    check(local->number == 41, "local was lost across collection");
    check(collection->entries[1] == collection->entries[0] && collection->entries[0] == collection->closure->capture, "shared object identity changed");
    check(collection->closure->invoke(collection->closure->capture) == 314, "captured value was lost");
    check(strcmp(collection->bytes, "alive") == 0, "pointer-free byte allocation was lost");
    lyraGcRootDrop(root);
#ifdef LYRA_PRECISE_GC
    keepsWritesToPromotedObjectsAcrossStops();
    keepsThreadLocalAllocationsAcrossStops();
    collectsLargeObjectsWithoutYoungChurn();
#endif
}
