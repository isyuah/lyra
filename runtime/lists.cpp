#include "lists.h"
#include "locks.h"
#include "managed.h"
#include "reflection.h"
#include "strings.h"

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <lyra/list_slice.hpp>
#include <new>

struct LyraList {
    std::byte* items;
    const LyraGcLayout* element;
    std::size_t count, capacity;

    std::byte* slot(std::size_t index) const { return items + index * element->size; }
};

namespace {

constexpr std::size_t stripes = 32;
uv_mutex_t listLocks[stripes];
uv_once_t initialized = UV_ONCE_INIT;

std::size_t stripe(const LyraList* list) { return (reinterpret_cast<std::uintptr_t>(list) >> 4) % stripes; }

std::size_t maxElements(const LyraGcLayout& element) {
    return std::min(static_cast<std::size_t>(INT64_MAX), SIZE_MAX / std::max(element.size, std::size_t{1}));
}

void grow(LyraList* list, std::size_t capacity) {
    const auto& element = *list->element;
    if (capacity > maxElements(element)) {
        std::fputs("Lyra runtime: list is too large\n", stderr);
        std::abort();
    }
    if (element.size) {
        auto* items = static_cast<std::byte*>(element.referenceCount ? lyraGcAllocArray(&element, capacity) :
            lyraGcAllocAtomic(element.size * capacity));
        if (list->count) std::memcpy(items, list->items, list->count * element.size);
        lyraRuntime::gcWrite(&list->items);
        list->items = items;
    }
    list->capacity = capacity;
}

void reserve(LyraList* list, std::size_t extra) {
    auto needed = list->count + extra;
    if (needed <= list->capacity) return;
    auto growth = std::min(maxElements(*list->element), std::max<std::size_t>(4, list->capacity * 2));
    grow(list, std::max(needed, growth));
}

void copyElementBytes(void* destination, const void* source, std::size_t bytes) {
    if (bytes == sizeof(std::uint64_t)) std::memcpy(destination, source, sizeof(std::uint64_t));
    else std::memcpy(destination, source, bytes);
}

void write(LyraList* list, std::byte* destination, const void* source, std::size_t bytes) {
    if (list->element->referenceCount) lyraRuntime::gcWriteRange(destination, bytes);
    copyElementBytes(destination, source, bytes);
}

void read(const LyraList* list, std::size_t index, void* output) {
    if (auto bytes = list->element->size) copyElementBytes(output, list->slot(index), bytes);
}

void lockedLists(LyraList* list, const LyraList* source, const auto& work) {
    auto first = stripe(list), second = stripe(source);
    lyraRuntime::Lock lower(listLocks[std::min(first, second)]);
    if (first == second) work();
    else { lyraRuntime::Lock upper(listLocks[std::max(first, second)]); work(); }
}

LyraList* copySlice(const LyraList* source, lyra::ListSliceBounds bounds) {
    auto* result = lyraListCreate(source->element, bounds.count);
    if (auto bytes = bounds.count * source->element->size) std::memcpy(result->items, source->slot(bounds.start), bytes);
    result->count = bounds.count;
    return result;
}

const LyraException* checkIndex(const LyraList* list, std::int64_t index, const void* type) {
    return static_cast<std::uint64_t>(index) >= list->count ? lyraIndexError(type, "list", index, list->count) : nullptr;
}

}

LyraList* lyraListCreate(const LyraGcLayout* element, std::size_t capacity) {
    uv_once(&initialized, [] { for (auto& mutex : listLocks) lyraRuntime::initMutex(mutex); });
    auto* list = ::new (lyraGcAllocTyped<LyraList, offsetof(LyraList, items)>()) LyraList{nullptr, element, 0, 0};
    if (capacity) grow(list, capacity);
    return list;
}

std::int64_t lyraListSize(const LyraList* list) {
    lyraRuntime::Lock guard(listLocks[stripe(list)]);
    return lyraFrozenListSize(list);
}

std::int64_t lyraFrozenListSize(const LyraList* list) { return static_cast<std::int64_t>(list->count); }

const void* lyraFrozenListData(const LyraList* list) { return list->items; }

// The compiler selects Local entry points for lists confined to one mutator at a time.
extern "C" LyraList* lyraListSliceLocal(const LyraList* source, std::int64_t start) {
    if (static_cast<std::uint64_t>(start) > source->count) {
        std::fputs("Lyra runtime: invalid list slice start\n", stderr);
        std::abort();
    }
    auto offset = static_cast<std::size_t>(start);
    return copySlice(source, {offset, source->count - offset});
}

LyraList* lyraListSlice(const LyraList* source, std::int64_t start) {
    lyraRuntime::Lock guard(listLocks[stripe(source)]);
    return lyraListSliceLocal(source, start);
}

extern "C" LyraList* lyraListSliceRangeLocal(const LyraList* source, std::int64_t start, std::int64_t end,
                                             std::uint8_t inclusive, const void* errorType, const LyraException** error) {
    auto bounds = lyra::listSliceBounds(source->count, start, end, inclusive);
    if (!bounds) {
        char message[128];
        auto length = std::snprintf(message, sizeof(message), "list slice %" PRId64 "%s%" PRId64 " out of bounds (size %zu)",
                                    start, inclusive ? ".." : "..<", end, source->count);
        *error = lyraExceptionCreateTyped(lyraStringFromBytes(message, length), errorType, "BoundsError");
        return nullptr;
    }
    *error = nullptr;
    return copySlice(source, *bounds);
}

LyraList* lyraListSliceRange(const LyraList* source, std::int64_t start, std::int64_t end, std::uint8_t inclusive,
                            const void* errorType, const LyraException** error) {
    lyraRuntime::Lock guard(listLocks[stripe(source)]);
    return lyraListSliceRangeLocal(source, start, end, inclusive, errorType, error);
}

extern "C" void lyraListCheckIndexLocal(const LyraList* list, std::int64_t index, const void* errorType, const LyraException** error) {
    *error = checkIndex(list, index, errorType);
}

void lyraListCheckIndex(const LyraList* list, std::int64_t index, const void* errorType, const LyraException** error) {
    lyraRuntime::Lock guard(listLocks[stripe(list)]);
    lyraListCheckIndexLocal(list, index, errorType, error);
}

extern "C" void lyraListGetLocal(const LyraList* list, std::int64_t index, void* output, const void* errorType, const LyraException** error) {
    if (!(*error = checkIndex(list, index, errorType))) read(list, index, output);
}

void lyraListGet(const LyraList* list, std::int64_t index, void* output, const void* errorType, const LyraException** error) {
    lyraRuntime::Lock guard(listLocks[stripe(list)]);
    lyraListGetLocal(list, index, output, errorType, error);
}

const void* lyraFrozenListGet(const LyraList* list, std::int64_t index, const void* errorType, const LyraException** error) {
    if ((*error = checkIndex(list, index, errorType)) || !list->element->size) return nullptr;
    return list->slot(index);
}

extern "C" std::uint8_t lyraListGetOrNoneLocal(const LyraList* list, std::int64_t index, void* output) {
    if (static_cast<std::uint64_t>(index) >= list->count) return false;
    read(list, index, output);
    return true;
}

std::uint8_t lyraListGetOrNone(const LyraList* list, std::int64_t index, void* output) {
    lyraRuntime::Lock guard(listLocks[stripe(list)]);
    return lyraListGetOrNoneLocal(list, index, output);
}

extern "C" std::uint8_t lyraListLastOrNoneLocal(const LyraList* list, void* output) {
    if (!list->count) return false;
    read(list, list->count - 1, output);
    return true;
}

std::uint8_t lyraListLastOrNone(const LyraList* list, void* output) {
    lyraRuntime::Lock guard(listLocks[stripe(list)]);
    return lyraListLastOrNoneLocal(list, output);
}

extern "C" void lyraListSetLocal(LyraList* list, std::int64_t index, std::size_t offset, std::size_t bytes, const void* value,
                                 const void* errorType, const LyraException** error) {
    if (!(*error = checkIndex(list, index, errorType)) && bytes) write(list, list->slot(index) + offset, value, bytes);
}

void lyraListSet(LyraList* list, std::int64_t index, std::size_t offset, std::size_t bytes, const void* value,
                 const void* errorType, const LyraException** error) {
    lyraRuntime::Lock guard(listLocks[stripe(list)]);
    lyraListSetLocal(list, index, offset, bytes, value, errorType, error);
}

extern "C" void lyraListRemoveAtLocal(LyraList* list, std::int64_t index, void* output, const void* errorType, const LyraException** error) {
    if ((*error = checkIndex(list, index, errorType))) return;
    read(list, index, output);
    --list->count;
    if (auto stride = list->element->size) {
        auto* slot = list->slot(index);
        auto bytes = (list->count - static_cast<std::size_t>(index)) * stride;
        if (bytes) {
            if (list->element->referenceCount) lyraRuntime::gcWriteRange(slot, bytes);
            std::memmove(slot, slot + stride, bytes);
        }
        if (list->element->referenceCount) std::memset(list->slot(list->count), 0, stride);
    }
}

void lyraListRemoveAt(LyraList* list, std::int64_t index, void* output, const void* errorType, const LyraException** error) {
    lyraRuntime::Lock guard(listLocks[stripe(list)]);
    lyraListRemoveAtLocal(list, index, output, errorType, error);
}

extern "C" void lyraListClearLocal(LyraList* list) {
    if (list->count && list->element->referenceCount) std::memset(list->items, 0, list->count * list->element->size);
    list->count = 0;
}

void lyraListClear(LyraList* list) {
    lyraRuntime::Lock guard(listLocks[stripe(list)]);
    lyraListClearLocal(list);
}

extern "C" void lyraListAddLocal(LyraList* list, const void* value) {
    if (list->count == list->capacity) reserve(list, 1);
    if (auto bytes = list->element->size) write(list, list->slot(list->count), value, bytes);
    ++list->count;
}

void lyraListAdd(LyraList* list, const void* value) {
    lyraRuntime::Lock guard(listLocks[stripe(list)]);
    lyraListAddLocal(list, value);
}

extern "C" void lyraListExtendLocal(LyraList* list, const LyraList* source) {
    auto count = source->count;
    if (!count) return;
    reserve(list, count);
    if (auto bytes = count * list->element->size) write(list, list->slot(list->count), source->items, bytes);
    list->count += count;
}

void lyraListExtend(LyraList* list, const LyraList* source) {
    lockedLists(list, source, [&] { lyraListExtendLocal(list, source); });
}

extern "C" void lyraListExtendAnyLocal(LyraList* list, const LyraList* source, const void* type) {
    auto count = source->count;
    if (!count) return;
    reserve(list, count);
    auto* destination = list->slot(list->count);
    lyraRuntime::gcWriteRange(destination, count * sizeof(LyraAnyValue));
    const auto& element = *source->element;
    for (std::size_t index = 0; index < count; ++index) {
        auto* boxed = lyraGcAllocArray(&element, 1);
        if (element.size) std::memcpy(boxed, source->slot(index), element.size);
        const LyraAnyValue value{type, boxed};
        std::memcpy(destination + index * sizeof(value), &value, sizeof(value));
    }
    list->count += count;
}

void lyraListExtendAny(LyraList* list, const LyraList* source, const void* type) {
    lockedLists(list, source, [&] { lyraListExtendAnyLocal(list, source, type); });
}
