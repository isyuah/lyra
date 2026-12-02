#pragma once

#include "precise_roots.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace lyraRuntime::gc {

[[noreturn]] inline void reject(const char* message, const char* from) {
    std::fprintf(stderr, "Lyra precise roots: %s (%s)\n", message, from);
    std::fflush(stderr);
    std::_Exit(EXIT_FAILURE);
}

inline const void* loadReference(const void* address) {
    const void* value;
    std::memcpy(&value, address, sizeof(value));
    return value;
}

template<class Visit>
void traceStack(const LyraGcStackFrame* frame, const Visit& visit) {
    for (; frame; frame = frame->previous) {
        if (frame->asyncPc && *frame->asyncPc == LYRA_GC_FRAME_CLEANUP) continue;
        if (frame->unclassified) reject("unsupported object layout", frame->unclassified);
        for (size_t index = 0; index < frame->count; ++index) {
            auto* location = frame->locations[index];
            if (!location) reject("unsupported object layout", "stack root");
            visit(loadReference(location), "stack root");
        }
    }
}

inline const LyraGcLayout* referenceLayout(const void* object, const LyraGcLayout* layout) {
    if (layout->kind == LYRA_GC_LAYOUT_FRAME) {
        uint32_t pc;
        std::memcpy(&pc, object, sizeof(pc));
        if (pc == LYRA_GC_FRAME_RUNNING) return nullptr;
        const auto& frame = *layout->frame;
        if (pc == LYRA_GC_FRAME_CLEANUP) layout = frame.cleanup;
        else {
            if (pc >= frame.stateCount) reject("invalid async resume point", layout->name);
            layout = frame.states[pc];
        }
    }
    if (layout->kind == LYRA_GC_LAYOUT_OPAQUE) reject("unsupported object layout", layout->name);
    return layout;
}

inline size_t referenceOffset(const LyraGcLayout& layout, size_t index) {
    auto offset = layout.referenceOffsets[index];
    if (offset > layout.size || sizeof(void*) > layout.size - offset) reject("invalid reference offset", layout.name);
    return offset;
}

template<class Visit>
void traceSlots(const void* object, const LyraGcLayout* layout, size_t count, const Visit& visit) {
    layout = referenceLayout(object, layout);
    if (!layout) return;
    auto* base = static_cast<const unsigned char*>(object);
    if (count == 1) {
        for (size_t index = 0; index < layout->referenceCount; ++index)
            visit(base + referenceOffset(*layout, index), layout->name);
        return;
    }
    for (size_t index = 0; index < layout->referenceCount; ++index) {
        auto offset = referenceOffset(*layout, index);
        for (size_t element = 0; element < count; ++element)
            visit(base + element * layout->size + offset, layout->name);
    }
}

template<class Visit>
void traceSlotsInRange(const void* object, const LyraGcLayout* layout, size_t count, size_t begin, size_t end, const Visit& visit) {
    layout = referenceLayout(object, layout);
    if (!layout) return;
    auto* base = static_cast<const unsigned char*>(object);
    // Include a reference that crosses the beginning of the dirty range.
    auto firstByte = begin < sizeof(void*) ? 0 : begin - (sizeof(void*) - 1);
    if (count == 1) {
        for (size_t index = 0; index < layout->referenceCount; ++index) {
            auto offset = referenceOffset(*layout, index);
            if (offset >= firstByte && offset < end) visit(base + offset, layout->name);
        }
        return;
    }
    for (size_t index = 0; index < layout->referenceCount; ++index) {
        auto offset = referenceOffset(*layout, index);
        if (offset >= end) continue;
        auto first = firstByte <= offset ? 0 : 1 + (firstByte - offset - 1) / layout->size;
        auto last = 1 + (end - offset - 1) / layout->size;
        for (auto element = first; element < last && element < count; ++element)
            visit(base + element * layout->size + offset, layout->name);
    }
}

template<class Visit>
void traceObject(const void* object, const LyraGcLayout* layout, size_t count, const Visit& visit) {
    traceSlots(object, layout, count, [&](const void* slot, const char* name) { visit(loadReference(slot), name); });
}

}
