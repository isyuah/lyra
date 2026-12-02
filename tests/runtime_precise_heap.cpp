#include "precise_heap.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace {

using lyraRuntime::PreciseHeap;
using enum PreciseHeap::Collection;

void check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "precise heap test: %s\n", message);
        std::exit(EXIT_FAILURE);
    }
}

struct Node { uintptr_t number; Node* child; };
constexpr size_t childOffset[]{offsetof(Node, child)};
constexpr LyraGcLayout nodeLayout{sizeof(Node), 1, childOffset, "Node", LYRA_GC_LAYOUT_OBJECT, nullptr};

void fullCollectionUsesOnlyDeclaredReferences() {
    PreciseHeap heap;
    const auto emptyBytes = heap.spanBytes();
    auto* array = static_cast<Node*>(heap.allocate(nodeLayout, 3));
    auto* live = static_cast<Node*>(heap.allocate(nodeLayout));
    auto* dead = static_cast<Node*>(heap.allocate(nodeLayout));
    live->number = 42;
    array[2].child = live;
    array[0].number = reinterpret_cast<uintptr_t>(dead);
    dead->child = dead;
    const void* roots[]{array};
    auto collection = heap.collect(Full, roots);
    check(collection.reclaimedBytes == sizeof(Node), "pointer-shaped integer retained an unreachable cycle");
    check(array[2].child == live && live->number == 42, "array reference was lost or moved");
    check(heap.collect(Full, {}).reclaimedBytes == 4 * sizeof(Node), "unreachable objects were not released");
    check(heap.reservedBytes() == 0, "empty pages were not released");
    check(heap.spanBytes() == emptyBytes, "empty page index tables were not released");
}

void promotionAndInteriorWritesKeepYoungObjects() {
    PreciseHeap heap;
    heap.allocate(nodeLayout, 3);
    auto* array = static_cast<Node*>(heap.allocate(nodeLayout, 3));
    const void* roots[]{array};
    check(heap.collect(Young, roots, true).promotedBytes == 0, "object promoted after only one survival");
    auto* child = static_cast<Node*>(heap.allocate(nodeLayout));
    child->number = 42;
    array[2].child = child;
    check(heap.collect(Young, roots, true).promotedBytes == 3 * sizeof(Node), "array promotion did not happen in place");
    check(heap.collect(Young, roots, true).promotedBytes == sizeof(Node), "promoted parent lost its younger child");
    check(array[2].child->number == 42, "promotion changed an address or payload");

    auto* replacement = static_cast<Node*>(heap.allocate(nodeLayout));
    replacement->number = 17;
    heap.writeBarrier(&array[2].child);
    array[2].child = replacement;
    check(heap.collect(Young, roots, true).reclaimedBytes == 0, "minor collection swept tenured data or the replacement");
    check(array[2].child->number == 17, "interior write lost the replacement");
    check(heap.collect(Full, roots).reclaimedBytes == sizeof(Node), "full collection did not reclaim replaced old data");
    check(heap.collect(Full, {}).reclaimedBytes == 4 * sizeof(Node), "dropping the array did not release the graph");
}

void largeObjectsStartTenured() {
    PreciseHeap heap;
    constexpr size_t count = PreciseHeap::largeObjectBytes / sizeof(Node);
    auto* array = static_cast<Node*>(heap.allocate(nodeLayout, count));
    auto* child = static_cast<Node*>(heap.allocate(nodeLayout));
    array[count - 1].child = child;
    const void* roots[]{array};
    check(heap.collect(Young, roots, true).reclaimedBytes == 0, "fresh tenured page lost an initialized reference");
    array[count - 1].child = nullptr;
    check(heap.collect(Young, {}, true).reclaimedBytes == sizeof(Node), "minor collection reclaimed a large object or kept a detached child");

    auto* replacement = static_cast<Node*>(heap.allocate(nodeLayout));
    replacement->number = 17;
    heap.writeBarrier(&array[count - 1].child);
    array[count - 1].child = replacement;
    check(heap.collect(Young, roots, true).reclaimedBytes == 0 && array[count - 1].child->number == 17,
        "an interior write on the last page of a large object was lost");
    check(heap.collect(Full, {}).reclaimedBytes == sizeof(Node) * (count + 1), "major collection did not reclaim a large object");
}

void bulkWritesSpanMultipleCardBlocks() {
    PreciseHeap heap;
    constexpr size_t count = PreciseHeap::largeObjectBytes / sizeof(Node);
    constexpr size_t start = count / 2 - 1;
    auto* array = static_cast<Node*>(heap.allocate(nodeLayout, count));
    const void* roots[]{array};
    heap.collect(Young, roots, true);

    std::array<Node, PreciseHeap::cardBytes / sizeof(Node) + 3> source{};
    source.front().child = static_cast<Node*>(heap.allocate(nodeLayout));
    source.back().child = static_cast<Node*>(heap.allocate(nodeLayout));
    source.front().child->number = 17;
    source.back().child->number = 42;
    PreciseHeap::WriteCache cache;
    heap.writeBarrier(&array[start].child, &cache);
    heap.writeRange(array + start, sizeof(source), &cache);
    std::memcpy(array + start, source.data(), sizeof(source));
    cache.clear();

    check(heap.collect(Young, roots, true).reclaimedBytes == 0, "a cross-block write lost its young references");
    check(heap.collect(Young, roots, true).promotedBytes == 2 * sizeof(Node), "untouched cards lost their young references");
    check(array[start].child->number == 17 && array[start + source.size() - 1].child->number == 42,
        "the cross-block copy did not survive promotion");
}

void dirtyRangeIncludesOverlappingReference() {
    PreciseHeap heap;
    constexpr size_t boundary = PreciseHeap::largeObjectBytes / 2;
    constexpr static size_t offsets[]{boundary - sizeof(void*) / 2};
    constexpr static LyraGcLayout layout{PreciseHeap::largeObjectBytes, 1, offsets, "unaligned", LYRA_GC_LAYOUT_OBJECT, nullptr};
    auto* object = static_cast<unsigned char*>(heap.allocate(layout));
    const void* roots[]{object};
    heap.collect(Young, roots, true);

    auto* child = static_cast<Node*>(heap.allocate(nodeLayout));
    heap.writeBarrier(object + offsets[0]);
    std::memcpy(object + offsets[0], &child, sizeof(child));
    check(heap.collect(Young, roots, true).reclaimedBytes == 0, "dirty cards lost a reference spanning two card blocks");
    check(heap.collect(Young, roots, true).promotedBytes == sizeof(Node), "an overlapping reference was not retained");
}

void asyncLayoutFollowsOnlyCurrentState() {
    struct Frame { uint32_t pc; Node* initial; char padding[PreciseHeap::cardBytes]; Node* resumed; };
    constexpr static size_t initialOffsets[]{offsetof(Frame, initial)};
    constexpr static size_t resumedOffsets[]{offsetof(Frame, resumed)};
    constexpr static LyraGcLayout initial{sizeof(Frame), 1, initialOffsets, "initial", LYRA_GC_LAYOUT_OBJECT, nullptr};
    constexpr static LyraGcLayout resumed{sizeof(Frame), 1, resumedOffsets, "resumed", LYRA_GC_LAYOUT_OBJECT, nullptr};
    constexpr static LyraGcLayout cleanup{sizeof(Frame), 0, nullptr, "cleanup", LYRA_GC_LAYOUT_OBJECT, nullptr};
    constexpr static const LyraGcLayout* states[]{&initial, &resumed};
    constexpr static LyraGcFrameLayout frameLayout{2, states, &cleanup};
    constexpr static LyraGcLayout layout{sizeof(Frame), 0, nullptr, "frame", LYRA_GC_LAYOUT_FRAME, &frameLayout};

    PreciseHeap heap;
    auto* frame = static_cast<Frame*>(heap.allocate(layout));
    frame->initial = static_cast<Node*>(heap.allocate(nodeLayout));
    const void* roots[]{frame};
    heap.collect(Young, roots, true);
    heap.collect(Young, roots, true);
    frame->resumed = static_cast<Node*>(heap.allocate(nodeLayout));
    heap.writeObject(frame);
    frame->pc = 1;
    check(heap.collect(Young, roots, true).reclaimedBytes == 0, "a frame switch lost a reference on a later card");
    check(heap.collect(Full, roots).reclaimedBytes == sizeof(Node), "dead async state retained its temporaries");
    frame->pc = LYRA_GC_FRAME_CLEANUP;
    check(heap.collect(Young, roots, true).reclaimedBytes == sizeof(Node), "cleanup scanned the normal continuation");
}

unsigned finalizerCalls;

void finalizer(void* object, void*) {
    const auto* node = static_cast<const Node*>(object);
    check(node->child->number == 99, "finalizer lost a referenced object");
    ++finalizerCalls;
}

void finalizerRunsOnceAndCanResurrect(size_t markThreads) {
    finalizerCalls = 0;
    PreciseHeap heap(markThreads);
    auto* owner = static_cast<Node*>(heap.allocate(nodeLayout));
    owner->child = static_cast<Node*>(heap.allocate(nodeLayout));
    owner->child->number = 99;
    heap.finalizeUnordered(owner, finalizer);
    const auto cycle = heap.collect(Full, {});
    check(cycle.reclaimedBytes == 0 && cycle.finalizers.size() == 1, "finalizable graph was lost or queued twice");
    check(finalizerCalls == 0, "finalizer ran during marking");
    const auto pending = heap.collect(Full, {});
    check(pending.reclaimedBytes == 0 && pending.finalizers.empty(), "pending finalizer was reclaimed or queued again");
    const auto job = cycle.finalizers.front();
    job.call(job.object, nullptr);
    heap.finishFinalizer(job.object);
    const void* roots[]{job.object};
    check(heap.collect(Full, roots).reclaimedBytes == 0, "resurrected graph was reclaimed");
    const auto released = heap.collect(Full, {});
    check(released.reclaimedBytes == 2 * sizeof(Node) && released.finalizers.empty() && finalizerCalls == 1,
        "finished finalizer was repeated or retained dead objects");
}

void parallelFullCollectionPreservesSharedGraphsAndYoungEdges() {
    PreciseHeap heap(4);
    constexpr size_t count = 2048;
    auto* nodes = static_cast<Node*>(heap.allocate(nodeLayout, count));
    const void* roots[]{nodes};
    heap.collect(Young, roots, true);
    heap.collect(Young, roots, true);

    auto* shared = static_cast<Node*>(heap.allocate(nodeLayout));
    shared->child = shared;
    shared->number = 42;
    for (size_t index = 0; index < count; ++index) {
        auto* parent = static_cast<Node*>(heap.allocate(nodeLayout));
        parent->number = index;
        parent->child = shared;
        nodes[index].child = parent;
    }
    heap.allocate(nodeLayout);
    check(heap.collect(Full, roots).reclaimedBytes == sizeof(Node), "parallel mark lost reachable data or kept a dead object");
    check(heap.collect(Full, roots).reclaimedBytes == 0, "repeated parallel mark lost the graph");
    heap.allocate(nodeLayout);
    check(heap.collect(Young, roots, true).reclaimedBytes == sizeof(Node),
        "parallel mark did not restore the old-to-young set");
    check(nodes[0].child->child->number == 42 && nodes[count - 1].child->number == count - 1,
        "parallel mark changed reachable payloads");
    check(heap.collect(Full, {}).reclaimedBytes == (2 * count + 1) * sizeof(Node),
        "parallel mark retained an unreachable graph");
}

void concurrentWritesAreVisibleToParallelYoungCollection() {
    PreciseHeap heap(4);
    constexpr size_t cards = 1024, nodesPerCard = PreciseHeap::cardBytes / sizeof(Node);
    auto* array = static_cast<Node*>(heap.allocate(nodeLayout, cards * nodesPerCard));
    const void* roots[]{array};
    heap.collect(Young, roots, true);

    auto* shared = static_cast<Node*>(heap.allocate(nodeLayout));
    for (size_t card = 0; card < cards; ++card) {
        auto* child = static_cast<Node*>(heap.allocate(nodeLayout));
        child->number = card;
        child->child = shared;
        array[card * nodesPerCard].number = reinterpret_cast<uintptr_t>(child);
    }
    std::array<std::thread, 4> workers;
    for (size_t index = 0; index < workers.size(); ++index) {
        workers[index] = std::thread([&, index] {
            PreciseHeap::WriteCache cache;
            for (size_t card = index; card < cards; card += workers.size()) {
                auto& node = array[card * nodesPerCard];
                heap.writeBarrier(&node.child, &cache);
                node.child = reinterpret_cast<Node*>(node.number);
            }
        });
    }
    for (auto& worker : workers) worker.join();
    heap.allocate(nodeLayout);

    check(heap.collect(Young, roots, true).reclaimedBytes == sizeof(Node), "parallel young mark lost a concurrent write");
    check(heap.collect(Young, roots, true).promotedBytes == (cards + 1) * sizeof(Node),
        "parallel young mark failed to retain cards or their descendants");
}

}

int main() {
    fullCollectionUsesOnlyDeclaredReferences();
    promotionAndInteriorWritesKeepYoungObjects();
    largeObjectsStartTenured();
    bulkWritesSpanMultipleCardBlocks();
    dirtyRangeIncludesOverlappingReference();
    asyncLayoutFollowsOnlyCurrentState();
    finalizerRunsOnceAndCanResurrect(1);
    finalizerRunsOnceAndCanResurrect(4);
    parallelFullCollectionPreservesSharedGraphsAndYoungEdges();
    concurrentWritesAreVisibleToParallelYoungCollection();
}
