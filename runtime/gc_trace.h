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

template<class Visit>
void traceObject(const void* object, const LyraGcLayout* layout, size_t count, const Visit& visit) {
    if (layout->kind == LYRA_GC_LAYOUT_FRAME) {
        uint32_t pc;
        std::memcpy(&pc, object, sizeof(pc));
        if (pc == LYRA_GC_FRAME_RUNNING) return;
        const auto& frame = *layout->frame;
        if (pc == LYRA_GC_FRAME_CLEANUP) layout = frame.cleanup;
        else {
            if (pc >= frame.stateCount) reject("invalid async resume point", layout->name);
            layout = frame.states[pc];
        }
    }
    if (layout->kind == LYRA_GC_LAYOUT_OPAQUE) reject("unsupported object layout", layout->name);
    for (size_t index = 0; index < layout->referenceCount; ++index) {
        auto offset = layout->referenceOffsets[index];
        if (offset > layout->size || sizeof(void*) > layout->size - offset) reject("invalid reference offset", layout->name);
        for (size_t element = 0; element < count; ++element)
            visit(loadReference(static_cast<const unsigned char*>(object) + element * layout->size + offset), layout->name);
    }
}

}
