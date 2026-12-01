#include "managed.h"
#include "strings.h"

#include <array>
#include <cstdint>
#include <new>
#include <string>
#include <string_view>
#include <uv.h>

namespace {

enum Field { scheme, authority, path, query, fragment, user, host, port, fields };
using Parts = std::array<std::string_view, fields>;

struct Url {
    const void* source;
    Parts parts;
    bool valid;
};

std::string_view view(const void* text) { return {lyraStringBytes(text), lyraStringLength(text)}; }
const void* copy(std::string_view text) { return lyraStringFromBytes(text.data(), text.size()); }

bool alpha(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); }
bool decimal(char c) { return c >= '0' && c <= '9'; }
int hex(char c) {
    if (decimal(c)) return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
bool unreserved(char c) { return alpha(c) || decimal(c) || std::string_view{"-._~"}.find(c) != std::string_view::npos; }
bool subDelimiter(char c) { return std::string_view{"!$&'()*+,;="}.find(c) != std::string_view::npos; }
bool present(std::string_view part) { return part.data() != nullptr; }

bool valid(std::string_view text, std::string_view extra) {
    for (std::size_t index = 0; index < text.size(); ++index) {
        auto c = text[index];
        if (c == '%') {
            if (index + 2 >= text.size() || hex(text[index + 1]) < 0 || hex(text[index + 2]) < 0) return false;
            index += 2;
        } else if (!unreserved(c) && !subDelimiter(c) && extra.find(c) == extra.npos) return false;
    }
    return true;
}

bool validLiteral(std::string_view literal) {
    if (!literal.empty() && (literal.front() == 'v' || literal.front() == 'V')) {
        auto dot = literal.find('.');
        if (dot < 2 || dot == literal.npos || dot + 1 == literal.size()) return false;
        for (auto c : literal.substr(1, dot - 1)) if (hex(c) < 0) return false;
        for (auto c : literal.substr(dot + 1)) if (!(unreserved(c) || subDelimiter(c) || c == ':')) return false;
        return true;
    }
    for (auto c : literal) if (hex(c) < 0 && c != ':' && c != '.') return false;
    std::string ip(literal);
    in6_addr address;
    return uv_inet_pton(AF_INET6, ip.c_str(), &address) == 0;
}

bool readAuthority(std::string_view input, Parts& parts) {
    if (auto at = input.find('@'); at != input.npos) {
        parts[user] = input.substr(0, at);
        if (!valid(parts[user], ":")) return false;
        input.remove_prefix(at + 1);
    }
    if (input.starts_with('[')) {
        auto closing = input.find(']');
        if (closing == input.npos || !validLiteral(input.substr(1, closing - 1))) return false;
        parts[host] = input.substr(1, closing - 1);
        input.remove_prefix(closing + 1);
        if (input.empty()) return true;
        if (!input.starts_with(':')) return false;
        parts[port] = input.substr(1);
    } else {
        auto colon = input.find(':');
        parts[host] = input.substr(0, colon);
        if (!valid(parts[host], {})) return false;
        if (colon == input.npos) return true;
        parts[port] = input.substr(colon + 1);
    }
    for (auto c : parts[port]) if (!decimal(c)) return false;
    return true;
}

bool parse(std::string_view input, Parts& parts, bool originForm = false) {
    if (auto hash = input.find('#'); hash != input.npos) {
        if (originForm) return false;
        parts[fragment] = input.substr(hash + 1);
        if (!valid(parts[fragment], ":@/?")) return false;
        input = input.substr(0, hash);
    }
    if (auto mark = input.find('?'); mark != input.npos) {
        parts[query] = input.substr(mark + 1);
        if (!valid(parts[query], ":@/?")) return false;
        input = input.substr(0, mark);
    }
    if (originForm) {
        parts[path] = input;
        return input.starts_with('/') && valid(input, ":@/");
    }
    auto colon = input.find(':');
    if (colon != input.npos && colon < input.find('/')) {
        if (!colon || !alpha(input.front())) return false;
        parts[scheme] = input.substr(0, colon);
        for (auto c : parts[scheme]) if (!(alpha(c) || decimal(c) || c == '+' || c == '-' || c == '.')) return false;
        input.remove_prefix(colon + 1);
    }
    if (input.starts_with("//")) {
        input.remove_prefix(2);
        parts[authority] = input.substr(0, input.find('/'));
        if (!readAuthority(parts[authority], parts)) return false;
        input.remove_prefix(parts[authority].size());
    }
    parts[path] = input;
    return valid(input, ":@/");
}

void removeLast(std::string& output) {
    auto boundary = output.rfind('/');
    output.resize(boundary == output.npos ? 0 : boundary);
}

std::string removeDots(std::string_view input) {
    std::string output;
    output.reserve(input.size());
    while (!input.empty()) {
        if (input.starts_with("../")) input.remove_prefix(3);
        else if (input.starts_with("./")) input.remove_prefix(2);
        else if (input.starts_with("/./")) input.remove_prefix(2);
        else if (input == "/.") input = "/";
        else if (input.starts_with("/../")) { input.remove_prefix(3); removeLast(output); }
        else if (input == "/..") { input = "/"; removeLast(output); }
        else if (input == "." || input == "..") break;
        else {
            auto segment = input.substr(0, input.find('/', input.starts_with('/') ? 1 : 0));
            output.append(segment);
            input.remove_prefix(segment.size());
        }
    }
    return output;
}

std::string joinPath(const Parts& base, std::string_view relative) {
    if (present(base[authority]) && base[path].empty()) return "/" + std::string(relative);
    auto slash = base[path].rfind('/');
    auto merged = std::string(base[path].substr(0, slash == std::string_view::npos ? 0 : slash + 1));
    merged.append(relative);
    return merged;
}

char asciiLower(char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }

std::string normalizePart(std::string_view input, bool lower = false) {
    constexpr char digits[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(input.size());
    for (std::size_t index = 0; index < input.size(); ++index) {
        char c = input[index];
        if (c == '%') {
            auto value = hex(input[index + 1]) * 16 + hex(input[index + 2]);
            index += 2;
            c = static_cast<char>(value);
            if (!unreserved(c)) {
                output.push_back('%');
                output.push_back(digits[value >> 4]);
                output.push_back(digits[value & 15]);
                continue;
            }
        }
        output.push_back(lower ? asciiLower(c) : c);
    }
    return output;
}

void appendEscaped(std::string& output, char c) {
    constexpr char digits[] = "0123456789ABCDEF";
    const auto byte = static_cast<unsigned char>(c);
    output.push_back('%');
    output.push_back(digits[byte >> 4]);
    output.push_back(digits[byte & 15]);
}

#ifdef _WIN32
constexpr char nativeSeparator = '\\';
constexpr std::string_view nativeSeparators = "\\/";

bool absoluteDrive(std::string_view input) {
    return input.size() >= 3 && alpha(input[0]) && input[1] == ':' && nativeSeparators.find(input[2]) != input.npos;
}

bool uncPrefix(std::string_view input) {
    return input.size() >= 4 && asciiLower(input[0]) == 'u' && asciiLower(input[1]) == 'n' && asciiLower(input[2]) == 'c' &&
        nativeSeparators.find(input[3]) != input.npos;
}

bool uncComponent(std::string_view input) {
    if (input.empty() || input == "." || input == "..") return false;
    for (auto c : input) {
        if (static_cast<unsigned char>(c) < 0x20 || std::string_view{"\\/:*?\"<>|"}.find(c) != input.npos) return false;
    }
    return true;
}
#else
constexpr char nativeSeparator = '/';
constexpr std::string_view nativeSeparators = "/";
#endif

// Parse has already checked the escape digits. Only raw URI slashes may introduce native components.
bool decodeFilePart(std::string_view input, std::string& output, bool pathPart) {
    for (std::size_t index = 0; index < input.size(); ++index) {
        auto c = input[index];
        if (c == '%') {
            c = static_cast<char>(hex(input[index + 1]) * 16 + hex(input[index + 2]));
            index += 2;
            if (nativeSeparators.find(c) != input.npos || c == '\0') return false;
        } else if (pathPart && c == '/') c = nativeSeparator;
        output.push_back(c);
    }
    return true;
}

std::string filePath(std::string_view input) {
    Parts parts{};
    if (!parse(input, parts) || normalizePart(parts[scheme], true) != "file" || !parts[path].starts_with('/') ||
        present(parts[user]) || present(parts[port]) || present(parts[query]) || present(parts[fragment])) return {};
    std::string decoded;
    if (!decodeFilePart(parts[path], decoded, true)) return {};
    const auto local = parts[host].empty() || normalizePart(parts[host], true) == "localhost";
#ifdef _WIN32
    const auto body = std::string_view(decoded).substr(1);
    if (local && absoluteDrive(body)) return std::string(body);
    std::string server;
    if (parts[host].empty() || !decodeFilePart(parts[host], server, false) || !uncComponent(server) ||
        !uncComponent(body.substr(0, body.find(nativeSeparator)))) return {};
    return "\\\\" + server + decoded;
#else
    return local ? decoded : std::string{};
#endif
}

std::string fileUri(std::string_view input) {
    if (input.empty() || input.find('\0') != input.npos) return {};
    std::string output = "file://";
#ifdef _WIN32
    auto serverStart = std::size_t{2};
    if (input.starts_with(R"(\\?\)")) {
        if (uncPrefix(input.substr(4))) serverStart = 8;
        else {
            input.remove_prefix(4);
            if (!absoluteDrive(input)) return {};
        }
    }
    if (absoluteDrive(input)) {
        output.push_back('/');
        output.append(input.substr(0, 2));
        input.remove_prefix(2);
    } else {
        if (input.size() <= serverStart || nativeSeparators.find(input[0]) == input.npos ||
            nativeSeparators.find(input[1]) == input.npos) return {};
        const auto serverEnd = input.find_first_of(nativeSeparators, serverStart);
        if (serverEnd == input.npos) return {};
        const auto server = input.substr(serverStart, serverEnd - serverStart);
        const auto shareStart = input.find_first_not_of(nativeSeparators, serverEnd);
        if (shareStart == input.npos || !uncComponent(server)) return {};
        const auto body = input.substr(shareStart);
        if (!uncComponent(body.substr(0, body.find_first_of(nativeSeparators)))) return {};
        for (auto c : server) {
            if (unreserved(c)) output.push_back(c);
            else appendEscaped(output, c);
        }
        output.push_back('/');
        input = body;
    }
#else
    if (!input.starts_with('/')) return {};
    while (input.starts_with("//")) input.remove_prefix(1);
#endif
    for (auto c : input) {
        if (nativeSeparators.find(c) != input.npos) output.push_back('/');
        else if (unreserved(c)) output.push_back(c);
        else appendEscaped(output, c);
    }
    return output;
}

struct Decoded { const void* value; bool valid; };

}

extern "C" Url* lyraUrlParse(const void* source, uint8_t originForm) {
    lyraRuntime::GcNativeRoots roots(source);
    auto* url = ::new (lyraGcAllocTyped<Url, offsetof(Url, source)>()) Url{source, {}, false};
    url->valid = parse(view(source), url->parts, originForm);
    return url;
}

extern "C" uint8_t lyraUrlValid(const Url* url) { return url->valid; }
extern "C" uint8_t lyraUrlHas(const Url* url, int64_t field) { return present(url->parts[field]); }
extern "C" const void* lyraUrlPart(const Url* url, int64_t field) { return copy(url->parts[field]); }
extern "C" const void* lyraUrlText(const Url* url) { return url->source; }

extern "C" const void* lyraUrlResolve(const Url* base, const Url* reference) {
    const auto& b = base->parts;
    const auto& r = reference->parts;
    const auto absolute = present(r[scheme]);
    const auto newAuthority = absolute || present(r[authority]);
    auto selectedScheme = absolute ? r[scheme] : b[scheme];
    auto selectedAuthority = newAuthority ? r[authority] : b[authority];
    auto selectedQuery = r[query];
    std::string selectedPath;
    if (newAuthority || r[path].starts_with('/')) selectedPath = removeDots(r[path]);
    else if (!r[path].empty()) selectedPath = removeDots(joinPath(b, r[path]));
    else {
        selectedPath = b[path];
        if (!present(selectedQuery)) selectedQuery = b[query];
    }
    std::string output;
    output.append(selectedScheme).push_back(':');
    if (present(selectedAuthority)) output.append("//").append(selectedAuthority);
    output.append(selectedPath);
    if (present(selectedQuery)) output.append("?").append(selectedQuery);
    if (present(r[fragment])) output.append("#").append(r[fragment]);
    return copy(output);
}

extern "C" const void* lyraUrlNormalize(const Url* url) {
    const auto& p = url->parts;
    std::string output;
    if (present(p[scheme])) output.append(normalizePart(p[scheme], true)).push_back(':');
    if (present(p[authority])) {
        output.append("//");
        if (present(p[user])) output.append(normalizePart(p[user])).push_back('@');
        auto bracketed = p[host].data() > p[authority].data() && p[host].data()[-1] == '[';
        if (bracketed) output.push_back('[');
        output.append(normalizePart(p[host], true));
        if (bracketed) output.push_back(']');
        if (present(p[port])) output.append(":").append(p[port]);
    }
    auto normalizedPath = normalizePart(p[path]);
    if (present(p[scheme]) || present(p[authority]) || normalizedPath.starts_with('/')) {
        auto withoutDots = removeDots(normalizedPath);
        // A path cannot acquire an authority delimiter through normalization.
        if (!withoutDots.starts_with("//") || present(p[authority])) normalizedPath = std::move(withoutDots);
    }
    output.append(normalizedPath);
    if (present(p[query])) output.append("?").append(normalizePart(p[query]));
    if (present(p[fragment])) output.append("#").append(normalizePart(p[fragment]));
    return copy(output);
}

extern "C" Decoded* lyraUrlDecode(const void* source, uint8_t form) {
    auto input = view(source);
    std::string output;
    output.reserve(input.size());
    auto* decoded = ::new (lyraGcAllocTyped<Decoded, offsetof(Decoded, value)>()) Decoded{};
    lyraRuntime::GcNativeRoots roots(decoded, source);
    for (std::size_t index = 0; index < input.size(); ++index) {
        auto c = input[index];
        if (c == '%') {
            if (index + 2 >= input.size() || hex(input[index + 1]) < 0 || hex(input[index + 2]) < 0) return decoded;
            c = static_cast<char>(hex(input[index + 1]) * 16 + hex(input[index + 2]));
            index += 2;
        } else if (form && c == '+') c = ' ';
        output.push_back(c);
    }
    const auto* bytes = copy(output);
    lyraRuntime::gcWrite(decoded);
    decoded->value = bytes;
    decoded->valid = true;
    return decoded;
}

extern "C" uint8_t lyraUrlDecodeValid(const Decoded* value) { return value->valid; }
extern "C" const void* lyraUrlDecodeBytes(const Decoded* value) { return value->value; }

extern "C" const void* lyraUrlEncode(const void* bytes, uint8_t form) {
    std::string output;
    auto input = view(bytes);
    output.reserve(input.size());
    for (auto c : input) {
        if (form ? (unreserved(c) && c != '~') || c == '*' : unreserved(c)) output.push_back(c);
        else if (form && c == ' ') output.push_back('+');
        else appendEscaped(output, c);
    }
    return copy(output);
}

extern "C" const void* lyraUrlFilePath(const void* source) { return copy(filePath(view(source))); }
extern "C" const void* lyraUrlFromFilePath(const void* source) { return copy(fileUri(view(source))); }

extern "C" const void* lyraUrlReplace(const Url* value, const void* replacementPath, const void* replacementQuery, uint8_t hasQuery) {
    const auto& p = value->parts;
    std::string output;
    if (present(p[scheme])) output.append(p[scheme]).push_back(':');
    if (present(p[authority])) output.append("//").append(p[authority]);
    output.append(view(replacementPath));
    if (hasQuery) output.append("?").append(view(replacementQuery));
    if (present(p[fragment])) output.append("#").append(p[fragment]);
    return copy(output);
}
