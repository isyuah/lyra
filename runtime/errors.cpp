#include "lists.h"
#include "managed.h"
#include "strings.h"

#include <cstdio>
#include <cstdlib>
#include <new>
#include <vector>

namespace {

struct Error {
    const void* type;
    const void* value;
    const void* message;
    const Error* cause;
    const LyraList* suppressed;
};

Error* allocateError() {
    return lyraGcAllocTyped<Error, offsetof(Error, value), offsetof(Error, message), offsetof(Error, cause), offsetof(Error, suppressed)>();
}

LyraList* copySuppressed(const Error* error) {
    auto* copy = lyraListCreate();
    if (error->suppressed) lyraListExtend(copy, error->suppressed);
    return copy;
}

}

extern "C" const Error* lyraErrorCreate(const void* type, const void* value, const void* message, const Error* cause) {
    return ::new (allocateError()) Error{type, value, message, cause, nullptr};
}

extern "C" const void* lyraErrorType(const Error* error) { return error->type; }
extern "C" const void* lyraErrorValue(const Error* error) { return error->value; }
extern "C" const void* lyraErrorMessage(const Error* error) { return error->message; }
extern "C" const Error* lyraErrorCause(const Error* error) { return error->cause; }
extern "C" LyraList* lyraErrorSuppressed(const Error* error) { return copySuppressed(error); }

extern "C" const Error* lyraErrorSuppress(const Error* error, const Error* additional) {
    auto* list = copySuppressed(error);
    lyraListAdd(list, ::new (lyraGcAllocRefs<const Error*>()) const Error*(additional));
    auto* result = ::new (allocateError()) Error(*error);
    result->suppressed = list;
    return result;
}

extern "C" const Error* lyraErrorAttachCause(const Error* error, const Error* cause) {
    if (!cause) return error;
    for (auto* current = error; current; current = current->cause) if (current == cause) return error;
    if (error->cause) return lyraErrorSuppress(error, cause);
    auto* result = ::new (allocateError()) Error(*error);
    result->cause = cause;
    return result;
}

extern "C" int lyraErrorReport(const Error* error) {
    struct Line { const Error* error; const char* label; };
    lyraRuntime::GcNativeRoots roots(error);
    std::vector<Line> pending{{error, "Error: "}};
    while (!pending.empty()) {
        auto [record, label] = pending.back();
        pending.pop_back();
        { lyraRuntime::GcBlocking blocked; std::fputs(label, stderr); }
        lyraReportStringError(record->message);
        if (auto* suppressed = record->suppressed) {
            for (auto count = lyraListSize(suppressed); count > 0; --count) {
                auto* boxed = lyraFrozenListItem(suppressed, count - 1);
                pending.push_back({*static_cast<const Error* const*>(boxed), "suppressed: "});
            }
        }
        if (record->cause) pending.push_back({record->cause, "caused by: "});
    }
    lyraGcKeepAlive(error);
    return EXIT_FAILURE;
}
