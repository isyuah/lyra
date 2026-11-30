#ifndef LYRA_RUNTIME_PRECISE_ROOTS_H
#define LYRA_RUNTIME_PRECISE_ROOTS_H

#include <stddef.h>
#include <stdint.h>

enum { LYRA_GC_LAYOUT_OPAQUE, LYRA_GC_LAYOUT_OBJECT, LYRA_GC_LAYOUT_CLASS, LYRA_GC_LAYOUT_FRAME };

#define LYRA_GC_FRAME_RUNNING UINT32_MAX
#define LYRA_GC_FRAME_CLEANUP (UINT32_MAX - 1)

typedef struct LyraGcFrameLayout LyraGcFrameLayout;

typedef struct LyraGcLayout {
    size_t size;
    size_t referenceCount;
    const size_t *referenceOffsets;
    const char *name;
    uint32_t kind;
    const LyraGcFrameLayout *frame;
} LyraGcLayout;

struct LyraGcFrameLayout {
    size_t stateCount;
    const LyraGcLayout *const *states;
    const LyraGcLayout *cleanup;
};

typedef struct LyraGcStackFrame {
    struct LyraGcStackFrame *previous;
    const void *const *locations;
    size_t count;
    const uint32_t *asyncPc;
    const char *unclassified;
} LyraGcStackFrame;

#ifdef __cplusplus
extern "C" {
#endif

void *lyraGcAllocDescribed(const LyraGcLayout *layout);
void lyraGcDescribeStatic(const void *object, const LyraGcLayout *layout);
void lyraGcPushRoots(LyraGcStackFrame *frame, const void *const *locations, size_t count, const uint32_t *asyncPc, const char *unclassified);
void lyraGcPopRoots(LyraGcStackFrame *frame);
uint64_t lyraTestGcDecoy(void);
int64_t lyraTestGcTrace(uint64_t decoy);

#ifdef __cplusplus
}

void lyraGcForgetLayout(const void *object);
void lyraGcDescribeArray(const void *object, const LyraGcLayout *layout, size_t count);
void lyraGcDescribeAtomic(const void *object);
void lyraGcFinishFrame(void *frame);
int64_t lyraGcTraceClasses(const void *task, uint64_t decoy);
#endif

#endif
