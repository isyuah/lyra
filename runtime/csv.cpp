#include "byte_buffer.h"
#include "managed.h"
#include "strings.h"

#include <cstdint>
#include <new>
#include <string>
#include <vector>

namespace {

enum Status { NeedInput, Record, End, Invalid, InvalidUtf8, FieldLimit, RecordLimit, ColumnLimit, ColumnCount, Busy };
enum class Mode { Start, Bare, Quoted, Quote, CarriageReturn };

struct Result {
    Status status;
    int64_t consumed, offset, number;
    const void** fields{};
    std::size_t count{};
};

struct Decoder {
    char separator;
    std::size_t maxField, maxRecord, maxColumns, expected;
    Mode mode = Mode::Start;
    std::string field;
    std::vector<std::string> row;
    int64_t offset{}, number{1};
    std::size_t recordBytes{};

    Status push(char byte) {
        if (field.size() == maxField) return FieldLimit;
        field.push_back(byte);
        return NeedInput;
    }

    Status completeField() {
        if (row.size() == maxColumns) return ColumnLimit;
        if (!lyraUtf8Valid(field.data(), field.size())) return InvalidUtf8;
        row.push_back(std::move(field));
        field.clear();
        return NeedInput;
    }

    Status completeRecord() {
        const auto status = completeField();
        if (status != NeedInput) return status;
        if (expected && row.size() != expected) return ColumnCount;
        return Record;
    }

    Status consume(char byte) {
        if (recordBytes == maxRecord) return RecordLimit;
        ++recordBytes;
        if (mode == Mode::CarriageReturn) return byte == '\n' ? completeRecord() : Invalid;
        if (mode == Mode::Quoted) {
            if (byte == '"') { mode = Mode::Quote; return NeedInput; }
            return push(byte);
        }
        if (byte == '"') {
            if (mode == Mode::Bare) return Invalid;
            if (mode == Mode::Start) { mode = Mode::Quoted; return NeedInput; }
            mode = Mode::Quoted;
            return push(byte);
        }
        if (byte == separator) { mode = Mode::Start; return completeField(); }
        if (byte == '\n') return completeRecord();
        if (byte == '\r') { mode = Mode::CarriageReturn; return NeedInput; }
        if (mode == Mode::Quote) return Invalid;
        mode = Mode::Bare;
        return push(byte);
    }

    Status finish() {
        if (mode == Mode::Quoted || mode == Mode::CarriageReturn) return Invalid;
        return recordBytes ? completeRecord() : End;
    }

    Result* result(Status status, int64_t consumed, int64_t at) {
        const void** fields = nullptr;
        lyraRuntime::GcNativeRoots roots(fields);
        const auto count = status == Record ? row.size() : 0;
        if (status == Record) {
            fields = lyraGcAllocRefs<const void*>(count);
            for (std::size_t index = 0; index < count; ++index) {
                const auto* value = lyraStringFromBytes(row[index].data(), row[index].size());
                lyraRuntime::gcWrite(fields + index);
                fields[index] = value;
            }
            row.clear();
            mode = Mode::Start;
            recordBytes = 0;
        }
        const auto record = number;
        if (status == Record) ++number;
        return ::new (lyraGcAllocTyped<Result, offsetof(Result, fields)>()) Result{status, consumed, at, record, fields, count};
    }
};

}

extern "C" Decoder* lyraCsvCreate(uint8_t separator, int64_t field, int64_t record, int64_t columns, int64_t expected) {
    auto* decoder = ::new (lyraGcAllocAtomic(sizeof(Decoder))) Decoder{static_cast<char>(separator), static_cast<std::size_t>(field),
        static_cast<std::size_t>(record), static_cast<std::size_t>(columns), static_cast<std::size_t>(expected), Mode::Start, {}, {}};
    lyraRuntime::GcNativeRoots roots(decoder);
    lyraGcFinalizeUnordered(decoder, [](void* object, void*) { static_cast<Decoder*>(object)->~Decoder(); });
    return decoder;
}

extern "C" Result* lyraCsvRead(Decoder* decoder, const LyraByteSlice* source, uint8_t finish) {
    lyraRuntime::GcNativeRoots roots(decoder, source);
    lyraRuntime::BufferLease input(*source, false);
    if (!input) return decoder->result(Busy, 0, decoder->offset);
    for (std::size_t index = 0; index < source->size; ++index) {
        if (decoder->offset == INT64_MAX) return decoder->result(RecordLimit, index, decoder->offset);
        const auto at = decoder->offset++;
        const auto status = decoder->consume(input.data()[index]);
        if (status != NeedInput) return decoder->result(status, index + 1, at);
    }
    return decoder->result(finish ? decoder->finish() : NeedInput, source->size, decoder->offset);
}

extern "C" int64_t lyraCsvStatus(const Result* result) { return result->status; }
extern "C" int64_t lyraCsvConsumed(const Result* result) { return result->consumed; }
extern "C" int64_t lyraCsvOffset(const Result* result) { return result->offset; }
extern "C" int64_t lyraCsvNumber(const Result* result) { return result->number; }
extern "C" int64_t lyraCsvColumns(const Result* result) { return result->count; }
extern "C" const void* lyraCsvColumn(const Result* result, int64_t index) { return result->fields[index]; }
