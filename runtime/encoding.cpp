#include "byte_buffer.h"
#include "encoding_legacy.h"
#include "locks.h"
#include "managed.h"
#include "strings.h"

#include <lyra/utf8.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <span>
#include <string>
#include <string_view>

namespace {

using namespace lyraRuntime::encoding;

enum class Status { Ok, OutputFull, Busy, Invalid, Truncated, Closed, Overflow, Unrepresentable };

struct Alphabet {
    std::string_view symbols;
    unsigned width;
    std::size_t bytes;
    std::size_t digits;
};

constexpr std::array alphabets{
    Alphabet{"0123456789abcdef", 4, 1, 2},
    Alphabet{"ABCDEFGHIJKLMNOPQRSTUVWXYZ234567", 5, 5, 8},
    Alphabet{"0123456789ABCDEFGHIJKLMNOPQRSTUV", 5, 5, 8},
    Alphabet{"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/", 6, 3, 4},
    Alphabet{"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_", 6, 3, 4},
};

struct Step {
    Status status{};
    std::size_t consumed{}, produced{}, offset{};
    const void* value{};
};

struct State {
    uv_mutex_t mutex{};
    Format source, target;
    bool decode, padded;
    const LegacyCodecOps* legacyOps;
    std::array<char, 8> input{}, output{};
    std::array<std::size_t, 8> positions{};
    std::size_t inputSize{}, outputStart{}, outputEnd{}, offset{};
    bool paddedEnd{}, finishing{}, finished{}, failed{};

    Step advance(std::span<const char> input, std::span<char> output, bool finish);
};

unsigned unsignedByte(char value) { return static_cast<unsigned char>(value); }

bool text(Format format) { return format >= Format::Utf8; }
bool legacy(Format format) { return format >= Format::Windows1252; }
bool littleEndian(Format format) { return format == Format::Utf16LE || format == Format::Utf32LE; }

std::uint32_t readWord(const char* bytes, std::size_t size, bool little) {
    std::uint32_t value = 0;
    for (std::size_t index = 0; index < size; ++index)
        value = (value << 8) | unsignedByte(bytes[little ? size - index - 1 : index]);
    return value;
}

void writeWord(char* bytes, std::size_t size, std::uint64_t value, bool little) {
    for (std::size_t index = 0; index < size; ++index) {
        bytes[little ? index : size - index - 1] = static_cast<char>(value & 255);
        value >>= 8;
    }
}

bool isHighSurrogate(std::uint32_t value) { return value >= 0xd800 && value <= 0xdbff; }
bool isLowSurrogate(std::uint32_t value) { return value >= 0xdc00 && value <= 0xdfff; }

std::size_t unicodeWidth(const State& state) {
    switch (state.source) {
        case Format::Utf8: {
            if (!state.inputSize) return 1;
            const auto first = unsignedByte(state.input[0]);
            if (first < 0x80) return 1;
            if (first >= 0xc2 && first <= 0xdf) return 2;
            if (first >= 0xe0 && first <= 0xef) return 3;
            if (first >= 0xf0 && first <= 0xf4) return 4;
            return 1;
        }
        case Format::Utf16LE:
        case Format::Utf16BE:
            if (state.inputSize < 2) return 2;
            return isHighSurrogate(readWord(state.input.data(), 2, littleEndian(state.source))) ? 4 : 2;
        default: return 4;
    }
}

bool asciiSpace(char value) {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f';
}

std::size_t sourceWidth(const State& state) {
    if (legacy(state.source)) return state.legacyOps->width(state.source, {state.input.data(), state.inputSize});
    if (text(state.source)) return unicodeWidth(state);
    if (state.source == Format::Ascii85) {
        if (state.decode && state.inputSize && state.input[0] == 'z') return 1;
        return state.decode ? 5 : 4;
    }
    const auto& alphabet = alphabets[static_cast<std::size_t>(state.source)];
    return state.decode ? alphabet.digits : alphabet.bytes;
}

bool shouldConvert(const State& state) {
    return state.inputSize > 0 && state.inputSize == sourceWidth(state);
}

void encodeUnicode(State& state, std::uint32_t scalar) {
    if (state.target == Format::Utf8) {
        state.outputEnd = lyra::utf8::encode(scalar, state.output.data());
        return;
    }
    const auto little = littleEndian(state.target);
    if (state.target == Format::Utf32LE || state.target == Format::Utf32BE) {
        state.outputEnd = 4;
        writeWord(state.output.data(), 4, scalar, little);
        return;
    }
    state.outputEnd = scalar < 0x10000 ? 2 : 4;
    if (state.outputEnd == 2) writeWord(state.output.data(), 2, scalar, little);
    else {
        scalar -= 0x10000;
        writeWord(state.output.data(), 2, 0xd800 + (scalar >> 10), little);
        writeWord(state.output.data() + 2, 2, 0xdc00 + (scalar & 0x3ff), little);
    }
}

Status decodeUnicode(const State& state, std::size_t first, std::size_t& invalid, std::uint32_t& scalar) {
    const auto width = unicodeWidth(state);
    if (state.source == Format::Utf8) {
        const auto leading = unsignedByte(state.input[0]);
        constexpr unsigned masks[] = {0, 0x7f, 0x1f, 0x0f, 0x07};
        constexpr unsigned minimum[] = {0, 0, 0x80, 0x800, 0x10000};
        if (leading >= 0x80 && width == 1) return Status::Invalid;
        scalar = leading & masks[width];
        for (std::size_t index = 1; index < state.inputSize; ++index) {
            const auto continuation = unsignedByte(state.input[index]);
            if ((continuation & 0xc0) != 0x80) {
                invalid = first + index;
                return Status::Invalid;
            }
            scalar = (scalar << 6) | (continuation & 0x3f);
        }
        if (state.inputSize < width) {
            if (state.inputSize > 1) {
                const auto second = unsignedByte(state.input[1]);
                if ((leading == 0xe0 && second < 0xa0) || (leading == 0xed && second >= 0xa0) ||
                    (leading == 0xf0 && second < 0x90) || (leading == 0xf4 && second > 0x8f)) return Status::Invalid;
            }
            return Status::Truncated;
        }
        if (scalar < minimum[width]) return Status::Invalid;
    } else {
        if (state.inputSize < width) return Status::Truncated;
        const auto little = littleEndian(state.source);
        if (state.source == Format::Utf16LE || state.source == Format::Utf16BE) {
            scalar = readWord(state.input.data(), 2, little);
            if (width == 4) {
                const auto low = readWord(state.input.data() + 2, 2, little);
                if (!isLowSurrogate(low)) {
                    invalid = first + 2;
                    return Status::Invalid;
                }
                scalar = 0x10000 + ((scalar - 0xd800) << 10) + (low - 0xdc00);
            }
        } else scalar = readWord(state.input.data(), 4, little);
    }
    return lyra::utf8::scalar(scalar) ? Status::Ok : Status::Invalid;
}

Status transcodeText(State& state, std::size_t first, std::size_t& invalid) {
    std::uint32_t scalar;
    if (legacy(state.source)) {
        const std::span input{state.input.data(), state.inputSize};
        if (const auto offset = state.legacyOps->invalidByte(state.source, input); offset != std::string_view::npos) {
            invalid = first + offset;
            return Status::Invalid;
        }
        if (state.inputSize != state.legacyOps->width(state.source, input)) return Status::Truncated;
        scalar = state.legacyOps->decode(state.source, input);
        if (scalar == invalidScalar) return Status::Invalid;
    } else if (const auto status = decodeUnicode(state, first, invalid, scalar); status != Status::Ok) return status;

    if (legacy(state.target)) {
        state.outputEnd = state.legacyOps->encode(state.target, scalar, state.output.data());
        return state.outputEnd ? Status::Ok : Status::Unrepresentable;
    }
    encodeUnicode(state, scalar);
    return Status::Ok;
}

void encodeRadix(State& state, const Alphabet& alphabet) {
    std::uint32_t bits = 0;
    unsigned available = 0;
    const auto mask = (1u << alphabet.width) - 1;
    for (std::size_t index = 0; index < state.inputSize; ++index) {
        bits = (bits << 8) | unsignedByte(state.input[index]);
        available += 8;
        while (available >= alphabet.width) {
            available -= alphabet.width;
            state.output[state.outputEnd++] = alphabet.symbols[(bits >> available) & mask];
        }
    }
    if (available) state.output[state.outputEnd++] = alphabet.symbols[(bits << (alphabet.width - available)) & mask];
    if (state.padded) while (state.outputEnd < alphabet.digits) state.output[state.outputEnd++] = '=';
}

Status decodeRadix(State& state, const Alphabet& alphabet, std::size_t first, std::size_t& invalid) {
    std::uint32_t bits = 0;
    unsigned available = 0;
    std::size_t digits = 0;
    while (digits < state.inputSize && state.input[digits] != '=') {
        auto digit = state.input[digits];
        if (state.source == Format::Hex && digit >= 'A' && digit <= 'F') digit += 'a' - 'A';
        const auto value = alphabet.symbols.find(digit);
        if (value == alphabet.symbols.npos) {
            invalid = first + digits;
            return Status::Invalid;
        }
        bits = (bits << alphabet.width) | static_cast<std::uint32_t>(value);
        available += alphabet.width;
        if (available >= 8) {
            available -= 8;
            state.output[state.outputEnd++] = static_cast<char>((bits >> available) & 255);
        }
        ++digits;
    }
    if (!digits || available >= alphabet.width || (bits & ((1u << available) - 1))) {
        invalid = first + (digits ? digits - 1 : 0);
        return Status::Invalid;
    }
    if (state.inputSize - digits != (state.padded ? alphabet.digits - digits : 0)) {
        invalid = first + digits;
        return Status::Invalid;
    }
    for (auto index = digits; index < state.inputSize; ++index) {
        if (state.input[index] != '=') {
            invalid = first + index;
            return Status::Invalid;
        }
    }
    state.paddedEnd = digits < state.inputSize;
    return Status::Ok;
}

Status ascii85(State& state, std::size_t& invalid) {
    if (!state.decode) {
        auto value = static_cast<std::uint64_t>(readWord(state.input.data(), state.inputSize, false)) << ((4 - state.inputSize) * 8);
        if (value == 0 && state.inputSize == 4) {
            state.output[0] = 'z';
            state.outputEnd = 1;
            return Status::Ok;
        }
        for (std::size_t index = 5; index > 0; --index) {
            state.output[index - 1] = static_cast<char>('!' + value % 85);
            value /= 85;
        }
        state.outputEnd = state.inputSize + 1;
        return Status::Ok;
    }
    if (state.inputSize == 1 && state.input[0] == 'z') {
        std::fill_n(state.output.data(), 4, 0);
        state.outputEnd = 4;
        return Status::Ok;
    }
    for (std::size_t index = 0; index < state.inputSize; ++index) {
        if (state.input[index] < '!' || state.input[index] > 'u') {
            invalid = state.positions[index];
            return Status::Invalid;
        }
    }
    if (state.inputSize == 1) return Status::Truncated;
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < 5; ++index)
        value = value * 85 + (index < state.inputSize ? state.input[index] - '!' : 84);
    if (value > UINT32_MAX) return Status::Invalid;
    writeWord(state.output.data(), 4, value, false);
    state.outputEnd = state.inputSize - 1;
    return Status::Ok;
}

Status prepare(State& state, std::size_t first, std::size_t& invalid) {
    state.outputStart = 0;
    state.outputEnd = 0;
    if (text(state.source)) return transcodeText(state, first, invalid);
    if (state.source == Format::Ascii85) return ascii85(state, invalid);
    const auto& alphabet = alphabets[static_cast<std::size_t>(state.source)];
    if (state.decode) return decodeRadix(state, alphabet, first, invalid);
    encodeRadix(state, alphabet);
    return Status::Ok;
}

Step State::advance(std::span<const char> sourceBytes, std::span<char> destination, bool finish) {
    Step step{};
    if (failed || (finishing && !finish)) return {Status::Closed, 0, 0, offset};
    if (finished) return step;
    if (sourceBytes.size() > static_cast<std::size_t>(INT64_MAX) - offset) return {Status::Overflow, 0, 0, offset};
    if (finish) finishing = true;
    while (true) {
        if (outputStart != outputEnd) {
            const auto size = std::min(destination.size() - step.produced, outputEnd - outputStart);
            if (size) std::memcpy(destination.data() + step.produced, output.data() + outputStart, size);
            outputStart += size;
            step.produced += size;
            if (outputStart != outputEnd) {
                step.status = Status::OutputFull;
                return step;
            }
        }
        if (shouldConvert(*this) || (finish && inputSize)) {
            const auto first = positions[0];
            step.offset = first;
            step.status = prepare(*this, first, step.offset);
            if (step.status != Status::Ok) {
                failed = true;
                return step;
            }
            inputSize = 0;
            continue;
        }
        if (step.consumed == sourceBytes.size()) {
            finished = finish;
            return step;
        }
        const auto next = sourceBytes[step.consumed];
        if (decode && source == Format::Ascii85 && asciiSpace(next)) {
            ++offset;
            ++step.consumed;
            continue;
        }
        if (paddedEnd) {
            failed = true;
            return {Status::Invalid, step.consumed, step.produced, offset};
        }
        positions[inputSize] = offset;
        input[inputSize++] = next;
        ++step.consumed;
        ++offset;
    }
}

Step* result(Step step) {
    lyraRuntime::GcNativeRoots roots(step.value);
    return ::new (lyraGcAllocTyped<Step, offsetof(Step, value)>()) Step(step);
}

bool validSize(std::size_t size) { return size == 1 || size == 2 || size == 4 || size == 8; }

}

static State* makeConverter(Format source, Format target, bool decode, bool padded, const LegacyCodecOps* codecs = nullptr) {
    auto* state = ::new (lyraGcAllocAtomic(sizeof(State))) State{.source = source,
        .target = target, .decode = decode, .padded = padded, .legacyOps = codecs};
    lyraRuntime::GcNativeRoots roots(state);
    lyraRuntime::initMutex(state->mutex);
    lyraGcFinalizeUnordered(state, [](void* object, void*) { uv_mutex_destroy(&static_cast<State*>(object)->mutex); });
    return state;
}

extern "C" State* lyraEncodingCreate(int64_t source, int64_t target, uint8_t decode, uint8_t padded) {
    return makeConverter(static_cast<Format>(source), static_cast<Format>(target), decode != 0, padded != 0);
}

void* lyraRuntime::encoding::createTextConverter(Format source, Format target, const LegacyCodecOps& codecs) {
    return makeConverter(source, target, false, false, &codecs);
}

extern "C" Step* lyraEncodingConvert(State* state, const LyraByteSlice* input, const LyraByteSlice* output) {
    lyraRuntime::GcNativeRoots roots(state, input, output);
    lyraRuntime::BufferLease read(*input, false);
    if (!read) return result({Status::Busy});
    lyraRuntime::BufferLease write(*output, true);
    if (!write) return result({Status::Busy});
    lyraRuntime::Lock lock(state->mutex);
    return result(state->advance({read.data(), input->size}, {write.writableData(), output->size}, false));
}

extern "C" Step* lyraEncodingFinish(State* state, const LyraByteSlice* output) {
    lyraRuntime::GcNativeRoots roots(state, output);
    lyraRuntime::BufferLease write(*output, true);
    if (!write) return result({Status::Busy});
    lyraRuntime::Lock lock(state->mutex);
    return result(state->advance({}, {write.writableData(), output->size}, true));
}

static Step* wholeConverter(Format source, Format target, bool decode, bool padded, const void* input,
                            const LegacyCodecOps* codecs = nullptr) {
    State state{.source = source, .target = target, .decode = decode, .padded = padded, .legacyOps = codecs};
    const std::span bytes{lyraStringBytes(input), lyraStringLength(input)};
    std::array<char, 4096> output;
    std::string value;
    std::size_t consumed = 0;
    bool finish = false;
    while (true) {
        auto step = state.advance(bytes.subspan(consumed), output, finish);
        if (step.status != Status::Ok && step.status != Status::OutputFull) {
            step.consumed += consumed;
            step.produced += value.size();
            return result(step);
        }
        value.append(output.data(), step.produced);
        consumed += step.consumed;
        if (step.status == Status::OutputFull) continue;
        if (finish) return result({.value = lyraStringFromBytes(value.data(), value.size())});
        finish = true;
    }
}

extern "C" Step* lyraEncodingWhole(int64_t source, int64_t target, uint8_t decode, uint8_t padded, const void* input) {
    return wholeConverter(static_cast<Format>(source), static_cast<Format>(target), decode != 0, padded != 0, input);
}

void* lyraRuntime::encoding::convertText(Format source, Format target, const void* input, const LegacyCodecOps& codecs) {
    return wholeConverter(source, target, false, false, input, &codecs);
}

extern "C" int64_t lyraEncodingStatus(const Step* step) { return static_cast<int64_t>(step->status); }
extern "C" int64_t lyraEncodingConsumed(const Step* step) { return step->consumed; }
extern "C" int64_t lyraEncodingProduced(const Step* step) { return step->produced; }
extern "C" int64_t lyraEncodingOffset(const Step* step) { return step->offset; }
extern "C" const void* lyraEncodingValue(const Step* step) { return step->value; }

extern "C" int64_t lyraBinaryWrite(const LyraByteSlice* output, uint64_t value, int64_t count, uint8_t little) {
    const auto size = static_cast<std::size_t>(count);
    if (!validSize(size)) return static_cast<int64_t>(Status::Invalid);
    if (size > output->size) return static_cast<int64_t>(Status::OutputFull);
    if (size < 8 && value >> (size * 8)) return static_cast<int64_t>(Status::Overflow);
    lyraRuntime::BufferLease lease(*output, true);
    if (!lease) return static_cast<int64_t>(Status::Busy);
    writeWord(lease.writableData(), size, value, little != 0);
    return 0;
}

struct BinaryValue { Status status{}; std::uint64_t value{}; std::size_t size{}; };

static BinaryValue* binaryResult(BinaryValue value) {
    return ::new (lyraGcAllocAtomic(sizeof(BinaryValue))) BinaryValue(value);
}

extern "C" BinaryValue* lyraBinaryRead(const LyraByteSlice* input, int64_t count, uint8_t little) {
    const auto size = static_cast<std::size_t>(count);
    if (!validSize(size)) return binaryResult({Status::Invalid});
    if (size > input->size) return binaryResult({Status::Truncated});
    lyraRuntime::GcNativeRoots roots(input);
    lyraRuntime::BufferLease lease(*input, false);
    if (!lease) return binaryResult({Status::Busy});
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < size; ++index)
        value = (value << 8) | unsignedByte(lease.data()[little ? size - index - 1 : index]);
    return binaryResult({Status::Ok, value, size});
}

extern "C" int64_t lyraBinaryWriteVarint(const LyraByteSlice* output, uint64_t value) {
    std::array<char, 10> data;
    std::size_t size = 0;
    while (value >= 128) {
        data[size++] = static_cast<char>((value & 127) | 128);
        value >>= 7;
    }
    data[size++] = static_cast<char>(value);
    if (size > output->size) return -static_cast<int64_t>(Status::OutputFull);
    lyraRuntime::BufferLease lease(*output, true);
    if (!lease) return -static_cast<int64_t>(Status::Busy);
    std::memcpy(lease.writableData(), data.data(), size);
    return static_cast<int64_t>(size);
}

extern "C" BinaryValue* lyraBinaryReadVarint(const LyraByteSlice* input) {
    lyraRuntime::GcNativeRoots roots(input);
    lyraRuntime::BufferLease lease(*input, false);
    if (!lease) return binaryResult({Status::Busy});
    std::uint64_t value = 0;
    for (std::size_t index = 0; index < std::min<std::size_t>(10, input->size); ++index) {
        const auto digit = unsignedByte(lease.data()[index]);
        if (index == 9 && digit > 1) return binaryResult({Status::Overflow});
        value |= static_cast<std::uint64_t>(digit & 127) << (index * 7);
        if (!(digit & 128)) {
            if (!digit && index) return binaryResult({Status::Invalid});
            return binaryResult({Status::Ok, value, index + 1});
        }
    }
    return binaryResult({Status::Truncated});
}

extern "C" int64_t lyraBinaryStatus(const BinaryValue* value) { return static_cast<int64_t>(value->status); }
extern "C" uint64_t lyraBinaryValue(const BinaryValue* value) { return value->value; }
extern "C" int64_t lyraBinarySize(const BinaryValue* value) { return value->size; }
