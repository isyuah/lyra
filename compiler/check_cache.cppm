module;
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/BLAKE3.h>
#include <llvm/Support/Endian.h>
#include <llvm/Support/FileSystem.h>

export module lyra.check_cache;
import lyra.build;
import lyra.check;
import lyra.modules;
import lyra.packages;
import lyra.platform;
import lyra.resources;

namespace lyra {
namespace fs = std::filesystem;
namespace {

using Digest = llvm::BLAKE3Result<32>;
constexpr std::size_t recordLimit = 8 * 1024 * 1024;
constexpr std::size_t callSize = 4 * sizeof(std::uint64_t);

Digest contentDigest(std::string_view text) {
    llvm::BLAKE3 hash;
    hash.update(text);
    return hash.final();
}

std::string_view digestBytes(const Digest& digest) {
    return {reinterpret_cast<const char*>(digest.data()), digest.size()};
}

void appendNumber(std::string& bytes, std::uint64_t number) {
    char data[sizeof(number)];
    llvm::support::endian::write64le(data, number);
    bytes.append(data, sizeof(data));
}

const std::optional<std::string>& compilerIdentity() {
    static const auto identity = [] {
        auto executable = windows ? fromUtf8(llvm::sys::fs::getMainExecutable(nullptr, nullptr)) : fs::path("/proc/self/exe");
        auto stamp = fileChangeStamp(executable);
        return stamp ? stamp : fileContentKey(executable);
    }();
    return identity;
}

class CheckCache {
public:
    CheckCache(const fs::path& directory, const PackageGraph* graph, std::string_view entry, const Compilation& program, bool requireEntry) {
        auto root = fs::absolute(directory).lexically_normal();
        auto cache = cacheOverride();
        if (cache.empty()) cache = root / ".lyra" / "cache";

        llvm::BLAKE3 digest;
        auto field = [&](std::string_view text) {
            char size[sizeof(std::uint64_t)];
            llvm::support::endian::write64le(size, text.size());
            digest.update(std::string_view(size, sizeof(size)));
            digest.update(text);
        };
        field("lyra-check-v2");
        field(pathText(root));
        field(requireEntry ? "app" : "library");
        field(entry);
        field(program.configurationKey);
        record = fs::absolute(cache) / "compiler" / "checks" / (llvm::toHex(digest.final(), true) + ".bin");

        field(*compilerIdentity());
        field(std::to_string(graph ? graph->packages.size() : 0));
        if (graph) for (const auto& package : graph->packages) {
            field(package.id);
            field(std::to_string(package.dependencies.size()));
            for (const auto& [alias, target] : package.dependencies) { field(alias); field(target); }
        }
        field(std::to_string(program.embeddedInputs.size()));
        for (const auto& input : program.embeddedInputs) {
            field(input.package);
            field(input.request.path.text);
            field(input.digest);
        }

        auto ranges = checkBodyRanges(program.syntax, program.sources);
        files.resize(ranges.size());
        field(std::to_string(files.size()));
        for (std::size_t file = 0; file < files.size(); ++file) {
            const auto& source = program.sources[file];
            std::string_view text = source.text;
            auto& layout = files[file];
            field(pathText(source.path));
            field(source.moduleId);
            field(source.importParent ? std::to_string(*source.importParent) : "");
            field(std::to_string(ranges[file].size()));
            std::size_t end = 0;
            for (const auto& range : ranges[file]) {
                field(text.substr(end, range.body.begin - end));
                layout.gaps.push_back({end, range.body.begin});
                layout.bodies.push_back({range.name, contentDigest(text.substr(range.body.begin, range.body.end - range.body.begin))});
                end = range.body.end;
            }
            field(text.substr(end));
            layout.gaps.push_back({end, text.size()});
        }
        context = digest.final();
    }

    CheckedBodyCalls load() {
        std::error_code error;
        if (!fs::is_regular_file(record, error)) return {};
        const auto size = fs::file_size(record, error);
        if (error || size < 2 * context.size() || size > recordLimit) return {};
        std::ifstream stream(record, std::ios::binary);
        std::string bytes(static_cast<std::size_t>(size), '\0');
        if (!stream.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) || stream.peek() != std::char_traits<char>::eof()) return {};
        const auto payload = std::string_view(bytes).substr(context.size());
        auto checksum = contentDigest(payload);
        if (!bytes.starts_with(digestBytes(checksum)) || !payload.starts_with(digestBytes(context))) return {};
        auto records = payload.substr(context.size());
        CheckedBodyCalls hits;
        for (const auto& file : files) {
            for (const auto& body : file.bodies) {
                if (records.empty()) return {};
                const auto present = records.front();
                records.remove_prefix(1);
                if (present == 0) continue;
                if (present != 1 || records.size() < body.digest.size() + sizeof(std::uint64_t)) return {};
                const auto matches = records.starts_with(digestBytes(body.digest));
                records.remove_prefix(body.digest.size());
                const auto count = llvm::support::endian::read64le(records.data());
                records.remove_prefix(sizeof(count));
                if (count > records.size() / callSize) return {};
                const auto calls = records.substr(0, static_cast<std::size_t>(count) * callSize);
                records.remove_prefix(calls.size());
                if (!matches) continue;
                std::vector<SourceAnchor> targets;
                targets.reserve(static_cast<std::size_t>(count));
                for (std::size_t offset = 0; offset < calls.size(); offset += callSize) {
                    auto target = decode(calls.data() + offset);
                    if (!target) return {};
                    targets.push_back(*target);
                }
                hits.emplace(body.name, std::move(targets));
            }
        }
        if (!records.empty()) return {};
        priorChecksum = checksum;
        return hits;
    }

    void store(const CheckedBodyCalls& checked) const {
        if (checked.empty()) return;
        // The context fixes the file and body order. Each body stores a presence byte followed by its digest and calls.
        std::string payload(digestBytes(context));
        for (const auto& file : files) {
            for (const auto& body : file.bodies) {
                auto found = checked.find(body.name);
                if (found == checked.end()) { payload.push_back(0); continue; }
                const auto start = payload.size();
                payload.push_back(1);
                payload.append(digestBytes(body.digest));
                appendNumber(payload, found->second.size());
                for (auto target : found->second) {
                    if (encode(payload, target)) continue;
                    payload.resize(start);
                    payload.push_back(0);
                    break;
                }
                if (payload.size() > recordLimit - context.size()) return;
            }
        }
        auto checksum = contentDigest(payload);
        if (checksum == priorChecksum) return;
        try {
            StagingDirectory staging(record.parent_path());
            auto temporary = staging.path / "check";
            std::ofstream stream(temporary, std::ios::binary);
            stream << digestBytes(checksum) << payload;
            stream.close();
            if (stream) publishExecutable(temporary, record);
        } catch (const fs::filesystem_error&) { return; }
    }

private:
    struct Body { SourceAnchor name; Digest digest; };
    struct File { std::vector<Span> gaps; std::vector<Body> bodies; };
    fs::path record;
    Digest context;
    std::optional<Digest> priorChecksum;
    std::vector<File> files;

    // Declarations in unchanged regions keep their offsets relative to the preceding body.
    bool encode(std::string& payload, SourceAnchor target) const {
        const auto& gaps = files[target.file].gaps;
        auto gap = std::ranges::upper_bound(gaps, target.span.begin, {}, &Span::begin) - 1;
        if (target.span.end > gap->end) return false;
        appendNumber(payload, target.file);
        appendNumber(payload, gap - gaps.begin());
        appendNumber(payload, target.span.begin - gap->begin);
        appendNumber(payload, target.span.end - gap->begin);
        return true;
    }

    std::optional<SourceAnchor> decode(const char* bytes) const {
        const auto file = llvm::support::endian::read64le(bytes);
        const auto gap = llvm::support::endian::read64le(bytes + sizeof(std::uint64_t));
        const auto begin = llvm::support::endian::read64le(bytes + 2 * sizeof(std::uint64_t));
        const auto end = llvm::support::endian::read64le(bytes + 3 * sizeof(std::uint64_t));
        if (file >= files.size() || gap >= files[file].gaps.size()) return {};
        const auto range = files[file].gaps[gap];
        if (begin > end || end > range.end - range.begin) return {};
        return SourceAnchor{static_cast<std::size_t>(file), {range.begin + static_cast<std::size_t>(begin), range.begin + static_cast<std::size_t>(end)}};
    }
};

}

export enum class CheckCacheMode { Incremental, Refresh, Full };

export BodyCheckStats checkCompilation(Compilation program, bool requireEntry, AnalysisDiagnostics& diagnostics, const fs::path& directory,
    const PackageGraph* graph, std::string_view entry, CheckCacheMode mode) {
    if (program.incompleteDeclaration) return {};
    if (mode == CheckCacheMode::Full || program.expandedMacros || !diagnostics.errors.empty() || !compilerIdentity())
        return checkIncrementally(std::move(program.syntax), program.sources, requireEntry, diagnostics);
    CheckCache cache{directory, graph, entry, program, requireEntry};
    auto previous = mode == CheckCacheMode::Incremental ? cache.load() : CheckedBodyCalls{};
    CheckedBodyCalls checked;
    auto stats = checkIncrementally(std::move(program.syntax), program.sources, requireEntry, diagnostics, &previous, &checked);
    if (diagnostics.errors.empty()) cache.store(checked);
    return stats;
}

}
