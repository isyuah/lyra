#ifndef LYRA_RUNTIME_LISTS_H
#define LYRA_RUNTIME_LISTS_H

#include <stdint.h>
#include "exceptions.h"
#include "precise_roots.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LyraList LyraList;
LyraList* lyraListCreate(const LyraGcLayout* element, size_t capacity);
int64_t lyraListSize(const LyraList* list);
int64_t lyraFrozenListSize(const LyraList* list);
const void* lyraFrozenListData(const LyraList* list);
LyraList* lyraListSlice(const LyraList* list, int64_t start);
LyraList* lyraListSliceRange(const LyraList* list, int64_t start, int64_t end, uint8_t inclusive, const void* errorType, const LyraException** error);
void lyraListCheckIndex(const LyraList* list, int64_t index, const void* errorType, const LyraException** error);
void lyraListGet(const LyraList* list, int64_t index, void* output, const void* errorType, const LyraException** error);
const void* lyraFrozenListGet(const LyraList* list, int64_t index, const void* errorType, const LyraException** error);
uint8_t lyraListGetOrNone(const LyraList* list, int64_t index, void* output);
uint8_t lyraListLastOrNone(const LyraList* list, void* output);
void lyraListSet(LyraList* list, int64_t index, size_t offset, size_t bytes, const void* value, const void* errorType, const LyraException** error);
void lyraListRemoveAt(LyraList* list, int64_t index, void* output, const void* errorType, const LyraException** error);
void lyraListClear(LyraList* list);
void lyraListAdd(LyraList* list, const void* value);
void lyraListExtend(LyraList* list, const LyraList* source);
void lyraListExtendAny(LyraList* list, const LyraList* source, const void* type);

#ifdef __cplusplus
}
#endif

#endif
