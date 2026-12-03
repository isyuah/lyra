module;
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <llvm/ADT/StringExtras.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Support/SHA256.h>
#include <lyra/utf8.hpp>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

export module lyra.resources;
import lyra.platform;
import lyra.syntax;

export namespace lyra {

// A null value identifies a directory. A zero-byte file still owns a string.
using ResourceTree = std::map<std::string, std::shared_ptr<const std::string>, std::less<>>;
using ResourceExclusion = std::function<std::optional<std::string>(std::string_view)>;

struct EmbedInput {
    std::string package;
    EmbedExpression request;
    std::string digest;
};

bool resourcePath(std::string_view path);
std::filesystem::path resourceLocation(const std::filesystem::path& root, const Source& source, const EmbedExpression& request);
ResourceTree selectResources(const std::filesystem::path& root, const ResourceTree* archive,
    const Source& source, const EmbedExpression& request, const ResourceExclusion& exclude = {});
std::string resourceDigest(const ResourceTree& tree);
std::shared_ptr<const EmbedData> embeddedData(const ResourceTree& tree, const Source& source, const EmbedExpression& request);

}

namespace lyra {
namespace fs = std::filesystem;
namespace {

using Parts = std::vector<std::string_view>;

Parts components(std::string_view path) {
    Parts result;
    for (;;) {
        auto separator = path.find('/');
        result.push_back(path.substr(0, separator));
        if (separator == path.npos) return result;
        path.remove_prefix(separator + 1);
    }
}

std::string_view parentPath(std::string_view path) {
    auto separator = path.rfind('/');
    return separator == path.npos ? std::string_view{} : path.substr(0, separator);
}

std::size_t nextPoint(std::string_view bytes, std::size_t index) {
    return index + utf8::sequenceWidth(static_cast<unsigned char>(bytes[index]));
}

bool matchSegment(std::string_view pattern, std::string_view value) {
    auto i = std::size_t{}, j = std::size_t{};
    auto star = pattern.npos, afterStar = std::size_t{};
    while (j < value.size()) {
        if (i < pattern.size() && pattern[i] == '*') { star = i++; afterStar = j; }
        else if (i < pattern.size() && pattern[i] == '?') { ++i; j = nextPoint(value, j); }
        else if (i < pattern.size() && pattern.substr(i, nextPoint(pattern, i) - i) == value.substr(j, nextPoint(value, j) - j)) {
            i = nextPoint(pattern, i);
            j = nextPoint(value, j);
        } else if (star != pattern.npos) { i = star + 1; j = afterStar = nextPoint(value, afterStar); }
        else return false;
    }
    return std::ranges::all_of(pattern.substr(i), [](char ch) { return ch == '*'; });
}

bool matches(const Parts& pattern, const Parts& path) {
    auto i = std::size_t{}, j = std::size_t{};
    auto star = std::string_view::npos, afterStar = std::size_t{};
    while (j < path.size()) {
        if (i < pattern.size() && pattern[i] == "**") { star = i++; afterStar = j; }
        else if (i < pattern.size() && matchSegment(pattern[i], path[j])) { ++i; ++j; }
        else if (star != std::string_view::npos) { i = star + 1; j = ++afterStar; }
        else return false;
    }
    for (; i < pattern.size(); ++i) if (pattern[i] != "**") return false;
    return true;
}

struct Filters {
    bool all;
    std::vector<Parts> include, exclude;

    static std::vector<Parts> parse(const Source& source, const std::optional<std::vector<Identifier>>& filters) {
        std::vector<Parts> result;
        if (filters) for (const auto& pattern : *filters) {
            if (!resourcePath(pattern.text)) throw at(source, pattern.span, "LYEM0001", "嵌入过滤模式需要相对目录的有效路径");
            result.push_back(components(pattern.text));
        }
        return result;
    }

    static bool match(const std::vector<Parts>& patterns, const Parts& path) {
        return std::ranges::any_of(patterns, [&](const auto& pattern) { return matches(pattern, path); });
    }
};

bool linked(const fs::path& path, fs::file_status status) {
    if (fs::is_symlink(status)) return true;
#ifdef _WIN32
    auto attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    (void)path;
    return false;
#endif
}

bool nestedPackage(const fs::path& directory) {
    auto manifest = fs::symlink_status(directory / "lyra.json");
    return fs::is_regular_file(manifest) || fs::is_symlink(manifest);
}

struct Selection {
    const Source& source;
    const EmbedExpression& request;
    Filters filters;
    ResourceTree tree;
    const ResourceExclusion& exclude;

    [[noreturn]] void error(std::string message) const { throw at(source, request.path.span, "LYEM0002", std::move(message)); }

    fs::path locate(const fs::path& root) const {
        auto current = root;
        for (auto part : components(request.path.text)) {
            auto entries = fs::directory_iterator(current);
            auto entry = std::ranges::find_if(entries, [&](const auto& item) { return pathText(item.path().filename()) == part; });
            if (entry == fs::directory_iterator{}) error("找不到嵌入资源：" + request.path.text);
            current = entry->path();
            auto status = entry->symlink_status();
            auto relative = pathText(current.lexically_relative(root));
            if (linked(current, status)) error("嵌入资源包含符号链接：" + relative);
            if (fs::is_directory(status) && nestedPackage(current)) error("嵌入资源位于另一个包中：" + relative);
        }
        return current;
    }

    std::shared_ptr<const std::string> read(const fs::path& file) const {
        auto size = fs::file_size(file);
        if (size > std::numeric_limits<std::uint32_t>::max()) error("嵌入文件超过大小上限：" + pathText(file));
        std::ifstream input(file, std::ios::binary);
        auto bytes = std::make_shared<std::string>(size, '\0');
        if (!input || !input.read(bytes->data(), bytes->size()) || input.peek() != std::char_traits<char>::eof() || input.bad())
            error("无法完整读取嵌入文件：" + pathText(file));
        return bytes;
    }

    void add(std::string_view path, std::shared_ptr<const std::string> bytes = {}) {
        tree.emplace(path, std::move(bytes));
        for (auto parent = parentPath(path); !parent.empty() && parent != request.path.text; parent = parentPath(parent))
            if (!tree.try_emplace(std::string(parent)).second) break;
    }

    void checkFileOptions() const {
        if (request.include || request.exclude) error("只有目录嵌入接受 include 和 exclude");
    }

    void disk(const fs::path& root) {
        auto base = locate(root);
        auto status = fs::symlink_status(base);
        if (fs::is_regular_file(status)) {
            checkFileOptions();
            tree.emplace(request.path.text, read(base));
            return;
        }
        if (!fs::is_directory(status)) error("嵌入目标必须是普通文件或目录：" + request.path.text);
        tree.try_emplace(request.path.text);
        for (auto it = fs::recursive_directory_iterator(base); it != fs::recursive_directory_iterator{}; ++it) {
            checkAnalysisCancellation();
            const auto& path = it->path();
            auto relative = pathText(path.lexically_relative(base));
            if (!resourcePath(relative)) error("嵌入目录中有无效的资源路径：" + relative);
            auto parts = components(relative);
            auto name = request.path.text + '/' + relative;
            if (Filters::match(filters.exclude, parts) || (exclude && exclude(name))) { it.disable_recursion_pending(); continue; }
            auto kind = it->symlink_status();
            auto selected = filters.all || Filters::match(filters.include, parts);
            if (linked(path, kind)) {
                it.disable_recursion_pending();
                if (selected) error("嵌入资源包含符号链接：" + name);
                continue;
            }
            if (fs::is_directory(kind) && nestedPackage(path)) { it.disable_recursion_pending(); continue; }
            if (!selected) continue;
            if (fs::is_directory(kind)) add(name);
            else if (fs::is_regular_file(kind)) add(name, read(path));
            else error("嵌入目标必须是普通文件或目录：" + name);
        }
    }

    void packed(const ResourceTree& archive) {
        auto entry = archive.find(request.path.text);
        if (entry == archive.end()) error("源码包缺少嵌入资源：" + request.path.text);
        tree.insert(*entry);
        if (entry->second) { checkFileOptions(); return; }
        auto prefix = request.path.text + '/';
        for (auto it = archive.lower_bound(prefix); it != archive.end() && it->first.starts_with(prefix); ++it) {
            checkAnalysisCancellation();
            if (exclude && exclude(it->first)) continue;
            auto relative = std::string_view(it->first).substr(prefix.size());
            bool excluded = false;
            for (auto ancestor = relative; !ancestor.empty(); ancestor = parentPath(ancestor)) {
                if (Filters::match(filters.exclude, components(ancestor))) { excluded = true; break; }
            }
            if (excluded || (!filters.all && !Filters::match(filters.include, components(relative)))) continue;
            add(it->first, it->second);
        }
    }
};

}

bool resourcePath(std::string_view path) {
    if (path.find_first_of("\\:\0", 0, 3) != path.npos || !utf8::valid(path.data(), path.size())) return false;
    return std::ranges::all_of(components(path), [](auto part) { return !part.empty() && part != "." && part != ".."; });
}

fs::path resourceLocation(const fs::path& root, const Source& source, const EmbedExpression& request) {
    if (!resourcePath(request.path.text))
        throw at(source, request.path.span, "LYEM0001", "#embed 需要以 / 分隔的包内相对路径");
    return Selection{source, request, {}, {}, {}}.locate(root);
}

ResourceTree selectResources(const fs::path& root, const ResourceTree* archive, const Source& source, const EmbedExpression& request,
    const ResourceExclusion& exclude) {
    if (!resourcePath(request.path.text))
        throw at(source, request.path.span, "LYEM0001", "#embed 需要以 / 分隔的包内相对路径");
    if (exclude) if (auto reason = exclude(request.path.text)) throw at(source, request.path.span, "LYGEN0001", std::move(*reason));
    Selection selected{source, request, { !request.include, Filters::parse(source, request.include), Filters::parse(source, request.exclude) }, {}, exclude};
    try {
        if (archive) selected.packed(*archive);
        else selected.disk(root);
    } catch (const fs::filesystem_error& failure) {
        selected.error("无法读取嵌入资源 " + request.path.text + " （" + failure.code().message() + "）");
    }
    return std::move(selected.tree);
}

std::string resourceDigest(const ResourceTree& tree) {
    llvm::SHA256 digest;
    auto append = [&](std::string_view text) { digest.update(std::to_string(text.size()) + ':'); digest.update(text); };
    for (const auto& [path, bytes] : tree) {
        append(path);
        digest.update(bytes ? "f" : "d");
        if (bytes) append(*bytes);
    }
    const auto hash = digest.final();
    return llvm::toHex(hash, true);
}

std::shared_ptr<const EmbedData> embeddedData(const ResourceTree& tree, const Source& source, const EmbedExpression& request) {
    auto base = tree.find(request.path.text);
    if (base->second) return std::make_shared<EmbedData>(EmbedData{base->second});
    using Entry = const ResourceTree::value_type*;
    std::map<std::string_view, std::vector<Entry>> children;
    for (const auto& entry : tree) if (&entry != &*base) children[parentPath(entry.first)].push_back(&entry);
    std::vector<Entry> entries{&*base};
    auto index = std::make_shared<std::string>();
    auto bytes = std::make_shared<std::string>();
    index->reserve(tree.size() * 20);
    auto word = [&](std::size_t value) {
        if (value > std::numeric_limits<std::uint32_t>::max())
            throw at(source, request.path.span, "LYEM0002", "嵌入目录超过索引大小上限");
        for (auto shift : {0, 8, 16, 24}) *index += static_cast<char>((value >> shift) & 255);
    };
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& [path, file] = *entries[i];
        auto name = i == 0 ? std::string_view{} : std::string_view(path).substr(parentPath(path).size() + 1);
        // Each row contains the name offset and length, payload offset or first child, length or child count, and kind.
        word(bytes->size()); word(name.size());
        bytes->append(name);
        if (file) {
            word(bytes->size()); word(file->size()); word(0);
            bytes->append(*file);
        } else {
            auto found = children.find(path);
            word(entries.size()); word(found == children.end() ? 0 : found->second.size()); word(1);
            if (found != children.end()) entries.insert(entries.end(), found->second.begin(), found->second.end());
        }
    }
    return std::make_shared<EmbedData>(EmbedData{std::move(bytes), std::move(index)});
}

}
