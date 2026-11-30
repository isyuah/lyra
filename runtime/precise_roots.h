#ifndef LYRA_RUNTIME_PRECISE_ROOTS_H
#define LYRA_RUNTIME_PRECISE_ROOTS_H

#include <stddef.h>
#include <stdint.h>

enum { LYRA_GC_LAYOUT_OPAQUE, LYRA_GC_LAYOUT_OBJECT, LYRA_GC_LAYOUT_CLASS };

typedef struct LyraGcLayout {
    size_t size;
    size_t referenceCount;
    const size_t *referenceOffsets;
    const char *name;
    uint32_t kind;
} LyraGcLayout;

#ifdef __cplusplus
extern "C" {
#endif

void *lyraGcAllocDescribed(const LyraGcLayout *layout);
void lyraGcDescribeStatic(const void *object, const LyraGcLayout *layout);
uint64_t lyraTestGcDecoy(void);
int64_t lyraTestGcTraceSuspended(uint64_t decoy);

#ifdef __cplusplus
}

struct LyraGcRoot;
void lyraGcForgetLayout(const void *object);
int64_t lyraGcTraceClasses(const LyraGcRoot *root, uint64_t decoy);
#endif

#endif
