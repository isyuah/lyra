#include "strings.h"
#include "managed.h"
#include "locks.h"
#include <lyra/utf8.hpp>

#include <new>
#include <string>

namespace {

struct StringBuilder {
    uv_mutex_t mutex{};
    std::string text;
};

}

extern "C" StringBuilder* lyraTextBuilderCreate(int64_t capacity) {
    auto* handle = ::new (lyraGcAllocAtomic(sizeof(StringBuilder))) StringBuilder{};
    lyraRuntime::GcNativeRoots roots(handle);
    lyraRuntime::initMutex(handle->mutex);
    handle->text.reserve(static_cast<std::size_t>(capacity));
    lyraGcFinalizeUnordered(handle, [](void* object, void*) {
        auto* builder = static_cast<StringBuilder*>(object);
        uv_mutex_destroy(&builder->mutex);
        builder->~StringBuilder();
    });
    return handle;
}

extern "C" void lyraTextBuilderAppend(StringBuilder* builder, const void* text) {
    lyraRuntime::Lock lock(builder->mutex);
    builder->text.append(lyraStringBytes(text), lyraStringLength(text));
}

extern "C" void lyraTextBuilderChar(StringBuilder* builder, uint32_t codePoint) {
    char bytes[4];
    const auto size = lyra::utf8::encode(codePoint, bytes);
    lyraRuntime::Lock lock(builder->mutex);
    builder->text.append(bytes, size);
}

extern "C" int64_t lyraTextBuilderSize(StringBuilder* builder) {
    lyraRuntime::Lock lock(builder->mutex);
    return static_cast<int64_t>(builder->text.size());
}

extern "C" void lyraTextBuilderClear(StringBuilder* builder) {
    lyraRuntime::Lock lock(builder->mutex);
    builder->text.clear();
}

extern "C" const void* lyraTextBuilderSnapshot(StringBuilder* builder) {
    lyraRuntime::GcNativeRoots roots(builder);
    lyraRuntime::Lock lock(builder->mutex);
    return lyraStringFromBytes(builder->text.data(), builder->text.size());
}

extern "C" const void* lyraTextCopyRange(const void* text, int64_t start, int64_t end) {
    if (start == 0 && static_cast<size_t>(end) == lyraStringLength(text)) return text;
    return lyraStringFromBytes(lyraStringBytes(text) + start, static_cast<size_t>(end - start));
}

extern "C" const void** lyraTextParts(int64_t count) {
    return lyraGcAllocRefs<const void*>(static_cast<std::size_t>(count));
}

extern "C" void lyraTextPart(const void** parts, int64_t index, const void* text) {
    lyraRuntime::gcWrite(parts + index);
    parts[index] = text;
}

extern "C" const void* lyraTextInsertAtScalars(const void* text, const void* inserted) {
    std::string_view input(lyraStringBytes(text), lyraStringLength(text));
    std::string_view separator(lyraStringBytes(inserted), lyraStringLength(inserted));
    std::string output;
    output.append(separator);
    for (std::size_t offset = 0; offset < input.size();) {
        auto width = lyra::utf8::sequenceWidth(static_cast<unsigned char>(input[offset]));
        output.append(input.substr(offset, width)).append(separator);
        offset += width;
    }
    return lyraStringFromBytes(output.data(), output.size());
}

extern "C" const void* lyraBytesHex(const void* bytes) {
    constexpr std::string_view digits = "0123456789abcdef";
    auto size = lyraStringLength(bytes);
    std::string output(size * 2, '\0');
    for (std::size_t index = 0; index < size; ++index) {
        auto byte = lyraBytesAtByte(bytes, index);
        output[2 * index] = digits[byte >> 4];
        output[2 * index + 1] = digits[byte & 15];
    }
    return lyraStringFromBytes(output.data(), output.size());
}

extern "C" const void* lyraBytesFromHex(const void* text) {
    auto size = lyraStringLength(text);
    if (size % 2) return nullptr;
    auto* input = lyraStringBytes(text);
    auto digit = [](unsigned char byte) -> int {
        if ('0' <= byte && byte <= '9') return byte - '0';
        if ('a' <= byte && byte <= 'f') return byte - 'a' + 10;
        if ('A' <= byte && byte <= 'F') return byte - 'A' + 10;
        return -1;
    };
    std::string output(size / 2, '\0');
    for (std::size_t index = 0; index < output.size(); ++index) {
        auto high = digit(input[2 * index]), low = digit(input[2 * index + 1]);
        if (high < 0 || low < 0) return nullptr;
        output[index] = static_cast<char>(high * 16 + low);
    }
    return lyraStringFromBytes(output.data(), output.size());
}
