#include "byte_buffer.h"
#include "managed.h"
#include "strings.h"

#include <archive.h>
#include <archive_entry.h>
#include <algorithm>
#include <clocale>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <string>

struct LyraCallback;
extern "C" void lyraCallbackClose(LyraCallback* callback);

namespace {

constexpr std::size_t chunk = 32768;
enum Status : int64_t { Ok, End, Invalid, Closed, Busy, Malformed, Unsupported, Io, Native };

using Pull = int64_t (*)(LyraCallback*, void*, int64_t, int64_t);
using Push = int64_t (*)(LyraCallback*, const void*, int64_t);

// libarchive converts names through the active C character locale. Keep the
// conversion scoped to this thread so it works in programs using the C locale.
class Utf8Locale {
public:
    Utf8Locale() {
#ifdef _WIN32
        mode = _configthreadlocale(_ENABLE_PER_THREAD_LOCALE);
        if (mode < 0) return;
        if (const auto* name = std::setlocale(LC_CTYPE, nullptr)) previous = name;
        ready = std::setlocale(LC_CTYPE, ".UTF-8") != nullptr;
#else
        static auto utf8 = newlocale(LC_CTYPE_MASK, "C.utf8", nullptr);
        if (utf8) previous = uselocale(utf8);
        ready = previous != nullptr;
#endif
    }
    ~Utf8Locale() {
#ifdef _WIN32
        if (mode < 0) return;
        if (!previous.empty()) std::setlocale(LC_CTYPE, previous.c_str());
        _configthreadlocale(mode);
#else
        if (previous) uselocale(previous);
#endif
    }
    explicit operator bool() const { return ready; }

private:
    bool ready = false;
#ifdef _WIN32
    int mode = -1;
    std::string previous;
#else
    locale_t previous = nullptr;
#endif
};

const void* bytes(const char* value) {
    return lyraStringFromBytes(value, value ? std::strlen(value) : 0);
}

struct State {
    archive* handle;
    LyraCallback* callback;
    Pull pull = nullptr;
    Push push = nullptr;
    bool ownsCallback = false;
    char* input = nullptr;
    int64_t length = 0;
    int64_t offset = 0;
    archive_entry* entry = nullptr;
    const void* block = nullptr;
    int64_t blockStart = 0;
    int64_t blockEnd = 0;
    int64_t position = 0;
    bool atEnd = false;

    void close() {
        if (!handle) return;
        if (pull) archive_read_free(handle);
        else { archive_write_fail(handle); archive_write_free(handle); }
        handle = nullptr;
        std::free(input);
        input = nullptr;
        if (ownsCallback) lyraCallbackClose(callback);
    }
};

struct Open { State* state; const void* detail; Status status; };

const Open* opened(State* state, Status status, const void* detail = nullptr) {
    lyraRuntime::GcNativeRoots roots(state, detail);
    return ::new (lyraGcAllocTyped<Open, offsetof(Open, state), offsetof(Open, detail)>()) Open{state, detail, status};
}

const Open* completeOpen(State* state, int native) {
    if (native != ARCHIVE_OK) {
        auto* detail = bytes(archive_error_string(state->handle));
        state->close();
        return opened(nullptr, state->pull ? Malformed : Native, detail);
    }
    state->ownsCallback = true;
    lyraGcFinalizeUnordered(state, [](void* object, void*) { static_cast<State*>(object)->close(); });
    return opened(state, Ok);
}

la_ssize_t pull(archive* archive, void* context, const void** buffer) {
    auto& state = *static_cast<State*>(context);
    *buffer = state.input;
    if (state.offset == state.length) return 0;
    const auto requested = std::min<int64_t>(chunk, state.length - state.offset);
    const auto got = state.pull(state.callback, state.input, state.offset, requested);
    if (got <= 0 || got > requested) {
        archive_set_error(archive, 0, "archive input failed before its declared length");
        return -1;
    }
    state.offset += got;
    return static_cast<la_ssize_t>(got);
}

la_int64_t seek(archive*, void* context, la_int64_t offset, int origin) {
    auto& state = *static_cast<State*>(context);
    const auto base = origin == SEEK_SET ? 0 : origin == SEEK_CUR ? state.offset : state.length;
    if (offset < -base || offset > state.length - base) return ARCHIVE_FATAL;
    state.offset = base + offset;
    return state.offset;
}

la_int64_t skip(archive*, void* context, la_int64_t distance) {
    auto& state = *static_cast<State*>(context);
    const auto skipped = std::min(distance, state.length - state.offset);
    state.offset += skipped;
    return skipped;
}

la_ssize_t push(archive* archive, void* context, const void* buffer, std::size_t size) {
    auto& state = *static_cast<State*>(context);
    const auto* data = static_cast<const char*>(buffer);
    std::size_t offset = 0;
    while (offset < size) {
        const auto count = std::min(chunk, size - offset);
        if (state.push(state.callback, data + offset, count) != static_cast<int64_t>(count)) {
            archive_set_error(archive, 0, "archive output failed");
            return -1;
        }
        offset += count;
    }
    return static_cast<la_ssize_t>(size);
}

Status classify(int native) {
    if (native == ARCHIVE_OK) return Ok;
    if (native == ARCHIVE_EOF) return End;
    return Malformed;
}

enum Kind : int64_t { Regular, Directory, Symlink, Hardlink, Other };

Kind kind(archive_entry* entry) {
    if (archive_entry_hardlink(entry) || archive_entry_hardlink_utf8(entry)) return Hardlink;
    switch (archive_entry_filetype(entry)) {
        case AE_IFREG: return Regular;
        case AE_IFDIR: return Directory;
        case AE_IFLNK: return Symlink;
        default: return Other;
    }
}

}

extern "C" const Open* lyraArchiveOpenRead(int64_t format, int64_t length, Pull callback, LyraCallback* context) {
    if (length < 0) return opened(nullptr, Invalid);
    const Utf8Locale locale;
    if (!locale) return opened(nullptr, Native, bytes("UTF-8 character locale unavailable"));
    auto* handle = archive_read_new();
    if (!handle) return opened(nullptr, Native);
    auto* state = ::new (lyraGcAllocAtomic(sizeof(State))) State{.handle = handle, .callback = context,
        .pull = callback, .input = static_cast<char*>(std::malloc(chunk)), .length = length};
    lyraRuntime::GcNativeRoots roots(state);
    if (!state->input) { state->close(); return opened(nullptr, Native); }
    auto result = archive_read_support_filter_none(handle);
    if (result == ARCHIVE_OK && format != 1) result = archive_read_support_format_tar(handle);
    if (result == ARCHIVE_OK && format != 0) result = archive_read_support_format_zip_seekable(handle);
    if (result == ARCHIVE_OK) result = archive_read_set_seek_callback(handle, seek);
    if (result == ARCHIVE_OK) result = archive_read_open2(handle, state, nullptr, pull, skip, nullptr);
    return completeOpen(state, result);
}

extern "C" const Open* lyraArchiveOpenWrite(int64_t format, uint8_t zip64, Push callback, LyraCallback* context) {
    const Utf8Locale locale;
    if (!locale) return opened(nullptr, Native, bytes("UTF-8 character locale unavailable"));
    auto* handle = archive_write_new();
    if (!handle) return opened(nullptr, Native);
    auto* state = ::new (lyraGcAllocAtomic(sizeof(State))) State{.handle = handle, .callback = context, .push = callback};
    lyraRuntime::GcNativeRoots roots(state);
    auto result = format == 0 ? archive_write_set_format_pax(handle) : archive_write_set_format_zip(handle);
    if (result == ARCHIVE_OK && format == 1) result = archive_write_set_format_option(handle, "zip", "hdrcharset", "UTF-8");
    if (result == ARCHIVE_OK && zip64 && format == 1) result = archive_write_set_format_option(handle, "zip", "zip64", "1");
    if (result == ARCHIVE_OK) result = archive_write_set_bytes_per_block(handle, chunk);
    if (result == ARCHIVE_OK) result = archive_write_set_bytes_in_last_block(handle, 1);
    if (result == ARCHIVE_OK) result = archive_write_open(handle, state, nullptr, push, nullptr);
    return completeOpen(state, result);
}

extern "C" int64_t lyraArchiveOpenStatus(const Open* result) { return result->status; }
extern "C" State* lyraArchiveOpenState(const Open* result) { return result->state; }
extern "C" const void* lyraArchiveOpenDetail(const Open* result) { return result->detail ? result->detail : bytes(nullptr); }
extern "C" const void* lyraArchiveDetail(const State* state) { return bytes(state->handle ? archive_error_string(state->handle) : nullptr); }

extern "C" void lyraArchiveClose(State* state) {
    lyraRuntime::GcNativeRoots roots(state);
    state->close();
}

extern "C" int64_t lyraArchiveNext(State* state) {
    lyraRuntime::GcNativeRoots roots(state);
    if (!state->handle) return Closed;
    const Utf8Locale locale;
    if (!locale) return Native;
    state->block = nullptr;
    state->blockStart = state->blockEnd = state->position = 0;
    state->atEnd = false;
    return classify(archive_read_next_header(state->handle, &state->entry));
}

extern "C" int64_t lyraArchiveKind(const State* state) { return kind(state->entry); }

extern "C" const void* lyraArchiveName(State* state) {
    lyraRuntime::GcNativeRoots roots(state);
    const Utf8Locale locale;
    const auto* value = archive_entry_pathname_utf8(state->entry);
    return bytes(value ? value : archive_entry_pathname(state->entry));
}

extern "C" const void* lyraArchiveLink(State* state) {
    lyraRuntime::GcNativeRoots roots(state);
    const Utf8Locale locale;
    if (kind(state->entry) == Hardlink) {
        const auto* value = archive_entry_hardlink_utf8(state->entry);
        return bytes(value ? value : archive_entry_hardlink(state->entry));
    }
    const auto* value = archive_entry_symlink_utf8(state->entry);
    return bytes(value ? value : archive_entry_symlink(state->entry));
}

extern "C" int64_t lyraArchiveNumber(State* state, int64_t field) {
    auto* entry = state->entry;
    switch (field) {
        case 0: return archive_entry_size_is_set(entry) ? archive_entry_size(entry) : -1;
        case 1: return archive_entry_perm(entry);
        case 2: return archive_entry_uid_is_set(entry) ? archive_entry_uid(entry) : -1;
        case 3: return archive_entry_gid_is_set(entry) ? archive_entry_gid(entry) : -1;
        case 4: return archive_entry_mtime(entry);
        case 5: return archive_entry_mtime_is_set(entry) ? archive_entry_mtime_nsec(entry) : -1;
        case 6: return archive_entry_atime(entry);
        case 7: return archive_entry_atime_is_set(entry) ? archive_entry_atime_nsec(entry) : -1;
        default: return archive_entry_symlink_type(entry) == AE_SYMLINK_TYPE_DIRECTORY;
    }
}

extern "C" int64_t lyraArchiveRead(State* state, const LyraByteSlice* destination) {
    lyraRuntime::GcNativeRoots roots(state, destination);
    if (!state->handle) return -Closed;
    if (!state->entry || kind(state->entry) != Regular) return -Invalid;
    if (!destination->size) return 0;
    const lyraRuntime::BufferLease output(*destination, true);
    if (!output) return -Busy;
    const auto size = archive_entry_size(state->entry);
    while (!state->atEnd && state->position == state->blockEnd) {
        std::size_t blockSize;
        const auto result = archive_read_data_block(state->handle, &state->block, &blockSize, &state->blockStart);
        if (result == ARCHIVE_EOF) {
            if (state->blockStart != size) return -Malformed;
            state->atEnd = true;
        }
        else if (result != ARCHIVE_OK) return -Malformed;
        else if (state->blockStart < state->position || state->blockStart > size ||
            blockSize > static_cast<uint64_t>(size - state->blockStart)) return -Malformed;
        else state->blockEnd = state->blockStart + blockSize;
    }
    if (state->atEnd && state->position == size) return 0;
    const auto gapEnd = state->atEnd ? size : state->blockStart;
    const bool gap = state->position < gapEnd;
    const auto limit = gap ? gapEnd : state->blockEnd;
    const auto count = std::min<std::size_t>(limit - state->position, destination->size);
    if (!count) return -Malformed;
    if (gap) std::memset(output.writableData(), 0, count);
    else std::memcpy(output.writableData(), static_cast<const char*>(state->block) + state->position - state->blockStart, count);
    state->position += count;
    return count;
}

extern "C" int64_t lyraArchiveWriteHeader(State* state, const void* name, int64_t type, const void* target, uint8_t directoryLink,
    int64_t size, int64_t mode, int64_t uid, int64_t gid, int64_t msec, int64_t mns, int64_t asec, int64_t ans) {
    lyraRuntime::GcNativeRoots roots(state, name, target);
    if (!state->handle) return Closed;
    const Utf8Locale locale;
    if (!locale) return Native;
    auto* entry = archive_entry_new2(state->handle);
    if (!entry) return Native;
    const std::string path(lyraStringBytes(name), lyraStringLength(name));
    const std::string linkName(lyraStringBytes(target), lyraStringLength(target));
    archive_entry_set_pathname_utf8(entry, path.c_str());
    archive_entry_set_filetype(entry, type == Directory ? AE_IFDIR : type == Symlink ? AE_IFLNK : AE_IFREG);
    archive_entry_set_perm(entry, static_cast<mode_t>(mode));
    archive_entry_set_size(entry, size);
    if (uid >= 0) archive_entry_set_uid(entry, uid);
    if (gid >= 0) archive_entry_set_gid(entry, gid);
    if (mns >= 0) archive_entry_set_mtime(entry, msec, static_cast<long>(mns));
    if (ans >= 0) archive_entry_set_atime(entry, asec, static_cast<long>(ans));
    if (type == Symlink) {
        archive_entry_set_symlink_utf8(entry, linkName.c_str());
        archive_entry_set_symlink_type(entry, directoryLink ? AE_SYMLINK_TYPE_DIRECTORY : AE_SYMLINK_TYPE_FILE);
    } else if (type == Hardlink) archive_entry_set_hardlink_utf8(entry, linkName.c_str());
    const auto result = archive_write_header(state->handle, entry);
    archive_entry_free(entry);
    return classify(result);
}

extern "C" int64_t lyraArchiveWrite(State* state, const LyraByteSlice* source) {
    lyraRuntime::GcNativeRoots roots(state, source);
    if (!state->handle) return -Closed;
    const lyraRuntime::BufferLease input(*source, false);
    if (!input) return -Busy;
    const auto result = archive_write_data(state->handle, input.data(), source->size);
    return result < 0 ? -static_cast<int64_t>(Native) : result;
}

extern "C" int64_t lyraArchiveFinishEntry(State* state) {
    lyraRuntime::GcNativeRoots roots(state);
    return state->handle ? classify(archive_write_finish_entry(state->handle)) : Closed;
}

extern "C" int64_t lyraArchiveFinish(State* state) {
    lyraRuntime::GcNativeRoots roots(state);
    if (!state->handle) return Closed;
    const auto status = classify(archive_write_close(state->handle));
    if (status == Ok) state->close();
    return status;
}

extern "C" int64_t lyraArchiveCopyIn(const void* data, const LyraByteSlice* destination) {
    const lyraRuntime::BufferLease output(*destination, true);
    if (!output) return -Busy;
    std::memcpy(output.writableData(), data, destination->size);
    return destination->size;
}

extern "C" int64_t lyraArchiveCopyOut(void* data, const LyraByteSlice* source) {
    const lyraRuntime::BufferLease input(*source, false);
    if (!input) return -Busy;
    std::memcpy(data, input.data(), source->size);
    return source->size;
}
