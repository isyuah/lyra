#include "byte_buffer.h"
#include "managed.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <new>
#include <span>
#include <zlib.h>
#include <zstd.h>
#include <zstd_errors.h>

namespace {

enum class Format : int64_t { Gzip, Zlib, Deflate, Zstd };
enum class Status : int64_t { NeedInput, NeedOutput, Finished, Invalid, Busy, Closed, InvalidData, Truncated, Limit, Window, Native };

struct Step {
    Status status;
    std::size_t consumed = 0;
    std::size_t produced = 0;
    int code = 0;
};

struct Codec {
    Format format;
    bool decoding;
    uint64_t remaining;
    std::atomic_flag busy{};
    bool active = false;
    bool atBoundary = false;
    bool finishing = false;
    bool finished = false;
    z_stream zlib{};
    ZSTD_CCtx* compressor = nullptr;
    ZSTD_DCtx* decompressor = nullptr;

    void close() {
        if (!active) return;
        active = false;
        if (format == Format::Zstd) {
            if (decoding) ZSTD_freeDCtx(decompressor);
            else ZSTD_freeCCtx(compressor);
        } else if (decoding) inflateEnd(&zlib);
        else deflateEnd(&zlib);
    }

    bool concatenated() const { return format == Format::Gzip || format == Format::Zstd; }

    Step advance(std::span<const char> input, std::span<char> output, bool finish);
    Step advanceZlib(std::span<const char> input, std::span<char> output, bool finish);
    Step advanceZstd(std::span<const char> input, std::span<char> output, bool finish);
};

struct Exclusive {
    explicit Exclusive(Codec& codec) : flag(codec.busy), held(!flag.test_and_set(std::memory_order_acquire)) {}
    ~Exclusive() { if (held) flag.clear(std::memory_order_release); }
    std::atomic_flag& flag;
    bool held;
};

struct Open { Status status; Codec* codec; int code; };

const Open* opened(Status status, Codec* codec = nullptr, int code = 0) {
    lyraRuntime::GcNativeRoots roots(codec);
    return ::new (lyraGcAllocTyped<Open, offsetof(Open, codec)>()) Open{status, codec, code};
}

const Step* stepped(Step step) {
    return ::new (lyraGcAllocAtomic(sizeof(Step))) Step(step);
}

int windowBits(Format format) {
    if (format == Format::Gzip) return MAX_WBITS + 16;
    return format == Format::Deflate ? -MAX_WBITS : MAX_WBITS;
}

Step Codec::advanceZlib(std::span<const char> input, std::span<char> output, bool finish) {
    const auto limited = [](std::size_t size) { return static_cast<uInt>(std::min<std::size_t>(size, std::numeric_limits<uInt>::max())); };
    const auto inputSize = limited(input.size());
    const auto outputSize = limited(output.size());
    if (decoding && atBoundary) {
        if (const auto code = inflateReset(&zlib); code != Z_OK) return {Status::Native, 0, 0, code};
        atBoundary = false;
    }
    zlib.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(input.data()));
    zlib.avail_in = inputSize;
    zlib.next_out = reinterpret_cast<Bytef*>(output.data());
    zlib.avail_out = outputSize;
    const auto code = decoding ? inflate(&zlib, Z_NO_FLUSH) : deflate(&zlib, finish ? Z_FINISH : Z_NO_FLUSH);
    const auto consumed = inputSize - zlib.avail_in;
    const auto produced = outputSize - zlib.avail_out;
    zlib.next_in = zlib.next_out = nullptr;
    zlib.avail_in = zlib.avail_out = 0;

    if (code == Z_STREAM_END) return {Status::Finished, consumed, produced};
    if (code == Z_DATA_ERROR || code == Z_NEED_DICT) return {Status::InvalidData, consumed, produced, code};
    if (code != Z_OK && code != Z_BUF_ERROR) return {Status::Native, consumed, produced, code};
    return {produced == outputSize || consumed < input.size() ? Status::NeedOutput : Status::NeedInput, consumed, produced};
}

Step Codec::advanceZstd(std::span<const char> input, std::span<char> output, bool finish) {
    ZSTD_inBuffer in{input.data(), input.size(), 0};
    ZSTD_outBuffer out{output.data(), output.size(), 0};
    const auto code = decoding ? ZSTD_decompressStream(decompressor, &out, &in)
        : ZSTD_compressStream2(compressor, &out, &in, finish ? ZSTD_e_end : ZSTD_e_continue);
    if (ZSTD_isError(code)) {
        const auto reason = ZSTD_getErrorCode(code);
        auto status = Status::Native;
        if (reason == ZSTD_error_frameParameter_windowTooLarge) status = Status::Window;
        else if (decoding && reason != ZSTD_error_memory_allocation) status = Status::InvalidData;
        return {status, in.pos, out.pos, static_cast<int>(reason)};
    }
    if (code == 0 && (decoding || finish)) return {Status::Finished, in.pos, out.pos};
    return {out.pos == out.size || in.pos < in.size || (finish && !decoding) ? Status::NeedOutput : Status::NeedInput, in.pos, out.pos};
}

Step Codec::advance(std::span<const char> input, std::span<char> output, bool finish) {
    if (!active) return {finish && finished ? Status::Finished : Status::Closed};
    if (finishing && !finish) return {Status::Closed};
    finishing = finish;
    if (decoding && atBoundary) {
        if (finish) { finished = true; close(); return {Status::Finished}; }
        if (input.empty()) return {Status::NeedInput};
        if (!concatenated()) { close(); return {Status::InvalidData}; }
    }
    if (output.empty()) return {Status::NeedOutput};

    // Let the decoder consume a checksum/trailer even at the exact output limit.
    char extra;
    const bool probe = decoding && remaining == 0;
    if (probe) output = {&extra, 1};
    else if (decoding && remaining < output.size()) output = output.first(remaining);
    auto step = format == Format::Zstd ? advanceZstd(input, output, finish) : advanceZlib(input, output, finish);
    if (decoding) {
        atBoundary = step.status == Status::Finished;
        if (probe && step.produced != 0) step = {Status::Limit, step.consumed};
        else remaining -= step.produced;
        if (atBoundary && step.status == Status::Finished && !finish) {
            if (step.consumed == input.size()) step.status = Status::NeedInput;
            else if (concatenated()) step.status = Status::NeedOutput;
            else step.status = Status::InvalidData;
        }
        if (finish && step.status == Status::NeedInput) step.status = Status::Truncated;
    }
    if (step.status == Status::Finished) { finished = true; close(); }
    else if (step.status > Status::Finished) close();
    return step;
}

}

extern "C" const Open* lyraCompressionOpen(int64_t formatId, uint8_t decoding, int64_t level, int64_t limit, int64_t windowLog) {
    const auto format = static_cast<Format>(formatId);
    if (limit < 0 || (format != Format::Zstd && !decoding && (level < -1 || level > 9))) return opened(Status::Invalid);
    if (format == Format::Zstd && (decoding ? windowLog < 10 || windowLog > 31
        : level < ZSTD_minCLevel() || level > ZSTD_maxCLevel())) return opened(Status::Invalid);
    auto* codec = ::new (lyraGcAllocAtomic(sizeof(Codec))) Codec{format, decoding != 0, static_cast<uint64_t>(limit)};
    lyraRuntime::GcNativeRoots roots(codec);
    if (format == Format::Zstd) {
        if (decoding) codec->decompressor = ZSTD_createDCtx();
        else codec->compressor = ZSTD_createCCtx();
        if (!codec->decompressor && !codec->compressor) return opened(Status::Native, nullptr, ZSTD_error_memory_allocation);
        codec->active = true;
        const auto code = decoding ? ZSTD_DCtx_setParameter(codec->decompressor, ZSTD_d_windowLogMax, static_cast<int>(windowLog))
            : ZSTD_CCtx_setParameter(codec->compressor, ZSTD_c_compressionLevel, static_cast<int>(level));
        if (ZSTD_isError(code)) {
            codec->close();
            return opened(Status::Invalid, nullptr, ZSTD_getErrorCode(code));
        }
    } else {
        const auto code = decoding ? inflateInit2(&codec->zlib, windowBits(format))
            : deflateInit2(&codec->zlib, static_cast<int>(level), Z_DEFLATED, windowBits(format), 8, Z_DEFAULT_STRATEGY);
        if (code != Z_OK) return opened(Status::Native, nullptr, code);
        codec->active = true;
    }
    lyraGcFinalizeUnordered(codec, [](void* object, void*) { static_cast<Codec*>(object)->close(); });
    return opened(Status::NeedInput, codec);
}

extern "C" const Step* lyraCompressionUpdate(Codec* codec, const LyraByteSlice* source, const LyraByteSlice* destination) {
    lyraRuntime::GcNativeRoots roots(codec, source, destination);
    const Exclusive lock(*codec);
    if (!lock.held) return stepped({Status::Busy});
    const lyraRuntime::BufferLease input(*source, false);
    if (!input) return stepped({Status::Busy});
    const lyraRuntime::BufferLease output(*destination, true);
    if (!output) return stepped({Status::Busy});
    return stepped(codec->advance({input.data(), source->size}, {output.writableData(), destination->size}, false));
}

extern "C" const Step* lyraCompressionFinish(Codec* codec, const LyraByteSlice* destination) {
    lyraRuntime::GcNativeRoots roots(codec, destination);
    const Exclusive lock(*codec);
    if (!lock.held) return stepped({Status::Busy});
    const lyraRuntime::BufferLease output(*destination, true);
    if (!output) return stepped({Status::Busy});
    return stepped(codec->advance({}, {output.writableData(), destination->size}, true));
}

extern "C" int64_t lyraCompressionClose(Codec* codec) {
    lyraRuntime::GcNativeRoots roots(codec);
    const Exclusive lock(*codec);
    if (!lock.held) return static_cast<int64_t>(Status::Busy);
    codec->close();
    return 0;
}

extern "C" int64_t lyraCompressionOpenStatus(const Open* result) { return static_cast<int64_t>(result->status); }
extern "C" Codec* lyraCompressionOpenHandle(const Open* result) { return result->codec; }
extern "C" int64_t lyraCompressionOpenCode(const Open* result) { return result->code; }
extern "C" int64_t lyraCompressionStatus(const Step* step) { return static_cast<int64_t>(step->status); }
extern "C" int64_t lyraCompressionCode(const Step* step) { return step->code; }
extern "C" int64_t lyraCompressionConsumed(const Step* step) { return step->consumed; }
extern "C" int64_t lyraCompressionProduced(const Step* step) { return step->produced; }
