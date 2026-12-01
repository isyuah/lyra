#include "managed.h"
#include "strings.h"
#include <lyra/utf8.hpp>

#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <re2/re2.h>
#include <string>
#include <vector>

namespace {

re2::StringPiece text(const void* value) { return {lyraStringBytes(value), lyraStringLength(value)}; }

struct Regex { re2::RE2* compiled; };

struct Capture {
    int64_t start, end;
    std::size_t byte, size;
};

struct Matches {
    const void* input;
    Capture* storage;
    std::size_t matches, groups;
    std::size_t nextByte, nextScalar;
};

std::size_t scalarCount(re2::StringPiece input, std::size_t from, std::size_t to) {
    std::size_t result = 0;
    for (auto index = from; index < to; ++result)
        index += lyra::utf8::sequenceWidth(static_cast<unsigned char>(input[index]));
    return result;
}

}

extern "C" Regex* lyraRegexCompile(const void* pattern, uint8_t caseSensitive) {
    auto* result = ::new (lyraGcAllocAtomic(sizeof(Regex))) Regex{};
    lyraRuntime::GcNativeRoots roots(result);
    re2::RE2::Options options;
    options.set_log_errors(false);
    options.set_case_sensitive(caseSensitive);
    result->compiled = new re2::RE2(text(pattern), options);
    lyraGcFinalizeUnordered(result, [](void* object, void*) { delete static_cast<Regex*>(object)->compiled; });
    return result;
}

extern "C" uint8_t lyraRegexValid(const Regex* regex) { return regex->compiled->ok(); }

extern "C" const void* lyraRegexError(const Regex* regex) {
    const auto& message = regex->compiled->error();
    return lyraStringFromBytes(message.data(), message.size());
}

extern "C" uint8_t lyraRegexMatch(const Regex* regex, const void* input, uint8_t full) {
    auto value = text(input);
    return regex->compiled->Match(value, 0, value.size(), full ? re2::RE2::ANCHOR_BOTH : re2::RE2::UNANCHORED, nullptr, 0);
}

static Matches* find(const Regex* regex, const void* source, std::size_t startByte, std::size_t startScalar, std::size_t limit) {
    lyraRuntime::GcNativeRoots roots(regex, source);
    auto input = text(source);
    auto groups = regex->compiled->NumberOfCapturingGroups() + 1;
    std::vector<re2::StringPiece> found(groups);
    std::vector<Capture> captures;
    std::size_t byte = startByte, scalar = startScalar, matches = 0;
    while (matches < limit && byte <= input.size() &&
           regex->compiled->Match(input, byte, input.size(), re2::RE2::UNANCHORED, found.data(), groups)) {
        const auto first = static_cast<std::size_t>(found[0].data() - input.data());
        const auto last = first + found[0].size();
        scalar += scalarCount(input, byte, first);
        const auto whole = scalarCount(input, first, last);
        for (auto group : found) {
            if (!group.data()) { captures.push_back({-1, -1, 0, 0}); continue; }
            auto start = static_cast<std::size_t>(group.data() - input.data());
            auto at = scalar + scalarCount(input, first, start);
            // Byte-level \C may end inside a character. Exclude it at compilation
            // so all published ranges are valid Lyra String slices.
            captures.push_back({static_cast<int64_t>(at), static_cast<int64_t>(at + scalarCount(input, start, start + group.size())),
                start, group.size()});
        }
        ++matches;
        byte = last;
        scalar += whole;
        if (last == first) {
            if (byte == input.size()) { ++byte; break; }
            byte += lyra::utf8::sequenceWidth(static_cast<unsigned char>(input[byte]));
            ++scalar;
        }
    }
    auto* storage = static_cast<Capture*>(lyraGcAllocAtomic(captures.size() * sizeof(Capture)));
    lyraRuntime::GcNativeRoots keep(storage);
    if (!captures.empty()) std::memcpy(storage, captures.data(), captures.size() * sizeof(Capture));
    return ::new (lyraGcAllocTyped<Matches, offsetof(Matches, input), offsetof(Matches, storage)>())
        Matches{source, storage, matches, static_cast<std::size_t>(groups), byte, scalar};
}

extern "C" Matches* lyraRegexFind(const Regex* regex, const void* source, int64_t limit) {
    return find(regex, source, 0, 0, limit < 0 ? std::numeric_limits<std::size_t>::max() : static_cast<std::size_t>(limit));
}

extern "C" Matches* lyraRegexFindFrom(const Regex* regex, const void* source, int64_t startByte, int64_t startScalar) {
    return find(regex, source, static_cast<std::size_t>(startByte), static_cast<std::size_t>(startScalar), 1);
}

extern "C" int64_t lyraRegexNextByte(const Matches* matches) { return matches->nextByte; }
extern "C" int64_t lyraRegexNextScalar(const Matches* matches) { return matches->nextScalar; }
extern "C" int64_t lyraRegexByteStart(const Matches* matches) { return matches->storage[0].byte; }
extern "C" int64_t lyraRegexByteEnd(const Matches* matches) {
    const auto& whole = matches->storage[0];
    return whole.byte + whole.size;
}

extern "C" int64_t lyraRegexCount(const Matches* matches) { return matches->matches; }
extern "C" int64_t lyraRegexGroups(const Matches* matches) { return matches->groups; }
extern "C" int64_t lyraRegexStart(const Matches* matches, int64_t match, int64_t group) {
    return matches->storage[match * matches->groups + group].start;
}
extern "C" int64_t lyraRegexEnd(const Matches* matches, int64_t match, int64_t group) {
    return matches->storage[match * matches->groups + group].end;
}
extern "C" const void* lyraRegexCapture(const Matches* matches, int64_t match, int64_t group) {
    const auto capture = matches->storage[match * matches->groups + group];
    return lyraStringFromBytes(lyraStringBytes(matches->input) + capture.byte, capture.size);
}

extern "C" uint8_t lyraRegexRewriteValid(const Regex* regex, const void* rewrite) {
    std::string error;
    return regex->compiled->CheckRewriteString(text(rewrite), &error);
}

extern "C" const void* lyraRegexReplace(const Regex* regex, const void* input, const void* rewrite, uint8_t firstOnly) {
    auto piece = text(input);
    std::string output(piece.data(), piece.size());
    if (firstOnly) re2::RE2::Replace(&output, *regex->compiled, text(rewrite));
    else re2::RE2::GlobalReplace(&output, *regex->compiled, text(rewrite));
    return lyraStringFromBytes(output.data(), output.size());
}

extern "C" const void* lyraRegexQuote(const void* input) {
    const auto escaped = re2::RE2::QuoteMeta(text(input));
    return lyraStringFromBytes(escaped.data(), escaped.size());
}

extern "C" int64_t lyraRegexNamedGroup(const Regex* regex, const void* name) {
    const auto& groups = regex->compiled->NamedCapturingGroups();
    auto value = text(name);
    auto found = groups.find(std::string(value.data(), value.size()));
    return found == groups.end() ? -1 : found->second;
}
