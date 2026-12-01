module;

#include "json_metadata.hpp"
#include <lyra/registry_wire.hpp>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/SHA256.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <utility>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <wincred.h>
#else
#include <arpa/inet.h>
#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#endif

export module lyra.registry;
import lyra.platform;

export namespace lyra {

struct RegistryError { std::string code, message; std::filesystem::path resource{}; unsigned httpStatus{}; bool retryExhausted{}; };

std::filesystem::path dependencyCachePath();

std::string normalizeRegistry(std::string_view input, const std::filesystem::path& directory);
std::string normalizeRemoteRegistry(std::string_view url);
std::optional<std::string> defaultRegistry();
void setDefaultRegistry(std::optional<std::string_view> url);
bool isNetworkRegistry(std::string_view source);
std::filesystem::path localRegistryDirectory(std::string_view source);
std::string readRegistryToken();
bool verifyRegistrySignature(std::string_view key, std::string_view signature, std::string_view message);

inline constexpr std::array<std::string_view, 3> registrySearchFilters{"keyword", "license", "publisher"};
inline constexpr std::array<std::string_view, 3> registrySearchSorts{"relevance", "recent", "name"};

struct RegistryDiscovery {
    std::string packages, artifacts;
    std::optional<std::string> api;
    std::set<std::string, std::less<>> capabilities;
    bool restricted, signaturesRequired;
    std::size_t artifactBytes, readmeBytes, searchLimit;
    std::set<std::string, std::less<>> searchFilters{}, searchSorts{};
};

struct RegistryResource {
    std::string bytes, etag;
    std::filesystem::path cachePath, path;
    bool needsCache = false;
    std::string cacheControl{};
    std::shared_ptr<FileLock> writeLock{};
};

struct ContentPaths {
    std::filesystem::path artifact, sources, lease, writer;
};

struct RegistryPart { std::string name, contentType; std::string_view bytes; std::string filename; };

class RegistryClient {
public:
    explicit RegistryClient(bool offline = false, bool readOnly = false);
    const RegistryDiscovery& discover(const std::string& source);
    std::filesystem::path discoveryPath(const std::string& source) const;
    RegistryResource summary(const std::string& source, const std::string& name);
    RegistryResource version(const std::string& source, const std::string& name, const std::string& version, const std::string& hash);
    ContentPaths contentPaths(const std::string& source, const std::string& hash, bool create);
    std::string artifact(const std::string& source, const std::string& name, const std::string& version, const std::string& hash,
        const ContentPaths& paths, bool repair);
    RegistryResource readme(const std::string& source, const std::string& name, const std::string& version, const std::string& hash);
    void verified(const RegistryResource& resource) const;

    std::string apiRequest(const std::string& source, std::string_view capability, std::string_view method,
        std::string_view relativePath, std::string_view body = {}, std::span<const RegistryPart> parts = {}, bool anonymousSearch = false);
    std::string login(const std::string& source, const std::string& token);
    void logout(const std::string& source);

private:
    struct DiscoveryEntry { RegistryDiscovery document; std::filesystem::path path; };
    mutable std::filesystem::path cache;
    bool offline, readOnly;
    std::map<std::string, DiscoveryEntry> discoveries;
    std::map<std::string, std::string> tokens;

    const std::filesystem::path& cachePath() const;
    std::filesystem::path cacheRoot(const std::string& source, std::string_view token, bool create) const;
    std::filesystem::path scratch() const;
    const std::string& tokenFor(const std::string& source);
    RegistryResource readResource(const std::string& source, const std::string& relative, std::string_view kind, std::string_view key,
        const std::string& label, std::size_t limit, bool mutableResource, std::string_view missing, bool discovery = false);
};

}

namespace lyra {
namespace {

namespace fs = std::filesystem;
namespace json = llvm::json;
namespace wire = registry_wire;
using std::string;
using std::string_view;
using std::optional;
using std::size_t;

constexpr string_view discoveryFile = ".well-known/lyra-registry.json";
constexpr string_view localPrefix = "registry:";
constexpr string_view cacheMagic = "LYRA-REGISTRY-CACHE-2\n";
constexpr size_t maxTokenBytes = 2560;

[[noreturn]] void registryFailure(string code, string message) {
    throw RegistryError{std::move(code), std::move(message)};
}

[[noreturn]] void invalidRegistry(const string& message) { registryFailure("registry_invalid", message); }
[[noreturn]] void storageFailure(const string& message) { registryFailure("LYK0006", message); }

char asciiLower(char ch) { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + 'a' - 'A') : ch; }
string lowercase(string_view value) {
    string result(value);
    std::ranges::transform(result, result.begin(), asciiLower);
    return result;
}
bool digit(char ch) { return ch >= '0' && ch <= '9'; }
int hexDigit(char ch) {
    if (digit(ch)) return ch - '0';
    auto lower = asciiLower(ch);
    return lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : -1;
}
bool unreserved(char ch) {
    auto lower = asciiLower(ch);
    return (lower >= 'a' && lower <= 'z') || digit(ch) || string_view("-._~").contains(ch);
}
bool urlPathValid(string_view path) {
    if (path.empty()) return true;
    while (!path.empty()) {
        path.remove_prefix(1);
        auto end = path.find('/');
        auto part = path.substr(0, end);
        string decoded;
        for (size_t index = 0; index < part.size(); ++index) {
            auto ch = part[index];
            if (ch == '%') {
                if (index + 2 >= part.size()) return false;
                auto high = hexDigit(part[index + 1]), low = hexDigit(part[index + 2]);
                if (high < 0 || low < 0) return false;
                ch = static_cast<char>(high * 16 + low);
                if (ch == '/' || ch == '\\' || static_cast<unsigned char>(ch) < 32 || ch == 127) return false;
                index += 2;
            } else if (!unreserved(ch) && !string_view("!$&'()*+,;=:@").contains(ch)) return false;
            decoded.push_back(ch);
        }
        if (decoded == "." || decoded == "..") return false;
        if (end == path.npos) break;
        path.remove_prefix(end);
    }
    return true;
}

struct Address {
    string scheme, host, port, path;
    string origin() const { return scheme + "://" + host + (port.empty() ? "" : ":" + port); }
    string base() const { return origin() + path; }
    bool permitsCredentials() const {
        if (scheme == "https" || host == "localhost") return true;
        if (host.starts_with('[')) {
            in6_addr address{};
            return inet_pton(AF_INET6, host.substr(1, host.size() - 2).c_str(), &address) == 1 &&
                (IN6_IS_ADDR_LOOPBACK(&address) || (IN6_IS_ADDR_V4MAPPED(&address) && address.s6_addr[12] == 127));
        }
        in_addr address{};
        return inet_pton(AF_INET, host.c_str(), &address) == 1 && reinterpret_cast<const unsigned char*>(&address)[0] == 127;
    }
};

optional<Address> parseAddress(string_view input) {
    auto delimiter = input.find("://");
    if (delimiter == input.npos || input.size() > wire::maxFieldBytes) return {};
    auto scheme = lowercase(input.substr(0, delimiter));
    if (scheme != "https" && scheme != "http") return {};
    auto pathStart = input.find('/', delimiter + 3);
    auto authority = input.substr(delimiter + 3, pathStart - delimiter - 3);
    auto path = pathStart == input.npos ? string_view{} : input.substr(pathStart);
    if (authority.empty() || !urlPathValid(path)) return {};
    string_view host, port;
    if (authority.front() == '[') {
        auto bracket = authority.find(']');
        if (bracket == authority.npos) return {};
        host = authority.substr(0, bracket + 1);
        auto address = host.substr(1, host.size() - 2);
        in6_addr ipv6{};
        if (address.contains('\0') || inet_pton(AF_INET6, string(address).c_str(), &ipv6) != 1) return {};
        auto suffix = authority.substr(bracket + 1);
        if (suffix.empty()) return Address{std::move(scheme), lowercase(host), {}, string(path)};
        if (!suffix.starts_with(':')) return {};
        port = suffix.substr(1);
    } else {
        auto colon = authority.find(':');
        host = authority.substr(0, colon);
        if (host.empty() || !std::ranges::all_of(host, [](char ch) {
            auto lower = asciiLower(ch);
            return (lower >= 'a' && lower <= 'z') || digit(ch) || ch == '.' || ch == '-';
        })) return {};
        if (colon == authority.npos) return Address{std::move(scheme), lowercase(host), {}, string(path)};
        port = authority.substr(colon + 1);
    }
    unsigned number;
    auto end = port.data() + port.size();
    auto parsed = std::from_chars(port.data(), end, number);
    if (parsed.ec != std::errc{} || parsed.ptr != end || number == 0 || number > 65535) return {};
    auto defaultPort = (scheme == "https" && number == 443) || (scheme == "http" && number == 80);
    return Address{std::move(scheme), lowercase(host), defaultPort ? "" : std::to_string(number), string(path)};
}

string digest(string_view value) { return llvm::toHex(llvm::SHA256::hash(llvm::arrayRefFromStringRef(value)), true); }

string cacheKey(string_view source, string_view token, string_view resource) {
    constexpr string_view separator("\0", 1);
    llvm::SHA256 key;
    key.update(source);
    key.update(separator);
    key.update(token);
    key.update(separator);
    key.update(resource);
    return llvm::toHex(key.final(), true);
}

string readPrefix(const json::Object& read, string_view key) {
    auto value = read.getString(key);
    if (!value || !value->ends_with("/")) invalidRegistry("发现文档的 read." + string(key) + " 必须是以 / 结尾的相对路径");
    string_view path = *value;
    while (!path.empty()) {
        auto slash = path.find('/');
        auto part = path.substr(0, slash);
        if (part.empty() || part == "." || part == ".." || part.back() == '.' || !std::ranges::all_of(part, unreserved))
            invalidRegistry("发现文档的 read." + string(key) + " 不是有效的相对路径");
        path.remove_prefix(slash + 1);
    }
    return value->str();
}

RegistryDiscovery parseDiscovery(const string& source, string_view bytes) {
    auto document = parseJsonObject(bytes);
    if (!document) {
        llvm::consumeError(document.takeError());
        invalidRegistry("发现文档不是严格 JSON：" + source);
    }
    if (document->getInteger("schema") != 1) invalidRegistry("发现文档 schema 必须为 1：" + source);
    auto protocol = document->getInteger("protocol");
    if (!protocol) invalidRegistry("发现文档缺少 protocol：" + source);
    if (*protocol != 1) registryFailure("protocol_unsupported", "注册中心协议版本不受支持：" + std::to_string(*protocol));
    auto access = document->getString("access");
    auto registry = document->getObject("registry"), auth = document->getObject("auth"), read = document->getObject("read");
    auto trust = document->getObject("trust"), limits = document->getObject("limits");
    auto capabilities = document->getArray("capabilities");
    if (!access || (*access != "public" && *access != "restricted") || !registry ||
        registry->getString("name").value_or("").empty() || !auth || auth->getString("scheme") != "bearer" ||
        !read || !trust || !limits || !capabilities) invalidRegistry("发现文档缺少必需字段或字段无效：" + source);
    if (auto homepage = registry->get("homepage")) {
        auto link = homepage->getAsString();
        auto address = link ? parseAddress(link->substr(0, link->find_first_of("?#"))) : optional<Address>{};
        if (!address || address->scheme != "https") invalidRegistry("发现文档的 registry.homepage 必须为 HTTPS URL");
    }
    auto signatures = trust->getString("publisherSignatures");
    if (!signatures || (*signatures != "optional" && *signatures != "required")) invalidRegistry("发现文档的签名策略无效");
    auto artifactBytes = limits->getInteger("artifactBytes"), readmeBytes = limits->getInteger("readmeBytes");
    auto searchLimit = limits->getInteger("searchLimit");
    if (!artifactBytes || *artifactBytes <= 0 || !readmeBytes || *readmeBytes < 0 ||
        (limits->get("searchLimit") && (!searchLimit || *searchLimit <= 0))) invalidRegistry("发现文档的 limits 字段无效");
    RegistryDiscovery result{
        readPrefix(*read, "packages"), readPrefix(*read, "artifacts"), {}, {},
        *access == "restricted", *signatures == "required", static_cast<size_t>(*artifactBytes), static_cast<size_t>(*readmeBytes),
        static_cast<size_t>(searchLimit.value_or(100))};
    if (result.restricted && (!isNetworkRegistry(source) || !parseAddress(source)->permitsCredentials()))
        invalidRegistry("受限中心读取需要 HTTPS 或 loopback：" + source);
    if (auto write = document->get("write"); write && !write->getAsNull()) {
        auto object = write->getAsObject();
        if (!object) invalidRegistry("发现文档的 write 字段无效");
        if (auto field = object->get("api"); field && !field->getAsNull()) {
            auto api = field->getAsString();
            auto address = api ? parseAddress(*api) : optional<Address>{};
            if (!address || !address->permitsCredentials()) invalidRegistry("发现文档的 write.api 必须为 HTTPS 或 loopback");
            while (address->path.ends_with('/')) address->path.pop_back();
            result.api = address->base();
        }
    }
    for (const auto& item : *capabilities) {
        auto value = item.getAsString();
        if (!value || (*value != "publish" && *value != "yank" && *value != "search" && *value != "ban") ||
            !result.capabilities.emplace(value->str()).second) invalidRegistry("发现文档的 capabilities 字段无效");
    }
    if (!result.api && !result.capabilities.empty()) invalidRegistry("发现文档声明了 capability，但缺少 write.api");
    if (auto field = document->get("search")) {
        auto search = field->getAsObject();
        if (!search || !result.capabilities.contains("search")) invalidRegistry("发现文档的 search 字段无效");
        auto readOptions = [&](string_view key, const auto& allowed, auto& options) {
            auto values = search->getArray(key);
            if (!values) invalidRegistry("发现文档的 search." + string(key) + " 必须是数组");
            for (const auto& item : *values) {
                auto value = item.getAsString();
                if (!value || std::ranges::find(allowed, string_view(*value)) == allowed.end() ||
                    !options.emplace(value->str()).second)
                    invalidRegistry("发现文档的 search." + string(key) + " 包含无效或重复的值");
            }
        };
        readOptions("filters", registrySearchFilters, result.searchFilters);
        readOptions("sorts", registrySearchSorts, result.searchSorts);
    }
    if (auto keys = document->get("keys")) {
        auto array = keys->getAsArray();
        if (!array || !array->empty()) invalidRegistry("发现文档的 keys 必须为空数组");
    }
    return result;
}

#ifdef _WIN32
std::wstring envValue(const wchar_t* name) {
    auto length = GetEnvironmentVariableW(name, nullptr, 0);
    if (!length) return {};
    std::wstring value(length, L'\0');
    auto written = GetEnvironmentVariableW(name, value.data(), length);
    if (!written || written >= length) return {};
    value.resize(written);
    return value;
}

string environment(const wchar_t* name) { return pathText(fs::path(envValue(name))); }

PSID currentUserSid() {
    static auto info = [] {
        HANDLE token;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) storageFailure("无法读取当前用户身份");
        DWORD size = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &size);
        std::vector<unsigned char> buffer(size);
        auto ok = GetTokenInformation(token, TokenUser, buffer.data(), size, &size);
        CloseHandle(token);
        if (!ok) storageFailure("无法读取当前用户身份");
        return buffer;
    }();
    return reinterpret_cast<TOKEN_USER*>(info.data())->User.Sid;
}
#else
string environment(const char* name) {
    auto value = std::getenv(name);
    return value ? string(value) : string{};
}
#endif

fs::path userDirectory([[maybe_unused]] bool config) {
#ifdef _WIN32
    auto base = fs::path(envValue(L"LOCALAPPDATA"));
#else
    auto base = fromUtf8(environment(config ? "XDG_CONFIG_HOME" : "XDG_CACHE_HOME"));
    if (base.empty()) {
        auto home = fromUtf8(environment("HOME"));
        if (home.empty()) storageFailure("找不到当前用户的 Lyra 数据目录");
        base = home / (config ? ".config" : ".cache");
    }
#endif
    if (!base.is_absolute()) storageFailure("Lyra 用户数据目录必须为绝对路径");
    return base / "Lyra";
}

void privateDirectory(const fs::path& path, bool create) {
    if (create) fs::create_directories(path.parent_path());
#ifdef _WIN32
    auto directory = longWindowsPath(path);
    if (create && GetFileAttributesW(directory.c_str()) == INVALID_FILE_ATTRIBUTES) {
        wchar_t* user = nullptr;
        if (!ConvertSidToStringSidW(currentUserSid(), &user)) storageFailure("无法构造 Lyra 私有目录权限");
        std::unique_ptr<void, decltype(&LocalFree)> userMemory(user, LocalFree);
        auto access = std::wstring(L"D:P(A;OICI;FA;;;") + user + L")";
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(access.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
            storageFailure("无法构造 Lyra 私有目录权限");
        std::unique_ptr<void, decltype(&LocalFree)> descriptorMemory(descriptor, LocalFree);
        SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
        if (!CreateDirectoryW(directory.c_str(), &attributes) && GetLastError() != ERROR_ALREADY_EXISTS)
            storageFailure("无法创建 Lyra 私有目录：" + pathText(path));
    }
    auto attributes = GetFileAttributesW(directory.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES && !create &&
        (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND)) return;
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT))
        storageFailure("无效的 Lyra 私有目录：" + pathText(path));
    PACL acl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (GetNamedSecurityInfoW(directory.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &acl, nullptr, &descriptor) != ERROR_SUCCESS)
        storageFailure("无法读取 Lyra 私有目录权限：" + pathText(path));
    std::unique_ptr<void, decltype(&LocalFree)> descriptorMemory(descriptor, LocalFree);
    void* ace = nullptr;
    if (!acl || acl->AceCount != 1 || !GetAce(acl, 0, &ace) ||
        static_cast<ACE_HEADER*>(ace)->AceType != ACCESS_ALLOWED_ACE_TYPE ||
        !EqualSid(&static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart, currentUserSid()))
        storageFailure("Lyra 私有目录必须仅允许当前用户访问：" + pathText(path));
#else
    if (create && ::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) storageFailure("无法创建 Lyra 私有目录：" + pathText(path));
    struct stat details{};
    if (::lstat(path.c_str(), &details) != 0) {
        if (!create && errno == ENOENT) return;
        storageFailure("无法读取 Lyra 私有目录权限：" + pathText(path));
    }
    if (!S_ISDIR(details.st_mode) || details.st_uid != ::geteuid() || (details.st_mode & 077) != 0)
        storageFailure("Lyra 私有目录必须仅允许当前用户访问：" + pathText(path));
#endif
}

bool validToken(string_view token) {
    if (token.empty() || token.size() > maxTokenBytes) return false;
    bool padding = false;
    for (char ch : token) {
        if (ch == '=') padding = true;
        else if (padding || (!unreserved(ch) && ch != '+' && ch != '/')) return false;
    }
    return token.front() != '=';
}

void requireToken(string_view token) {
    if (!validToken(token)) registryFailure("authentication_required", "访问令牌为空或格式无效");
}

string readBounded(const fs::path& path, size_t limit, const string& label) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) storageFailure("无法读取 " + label);
    auto size = input.tellg();
    if (size < 0) storageFailure("无法确定 " + label + " 的大小");
    if (static_cast<std::uint64_t>(size) > limit) registryFailure("payload_too_large", label + " 超过大小限制");
    input.seekg(0);
    string bytes(static_cast<size_t>(size), '\0');
    if (!input.read(bytes.data(), bytes.size()) || input.peek() != std::char_traits<char>::eof() || input.bad())
        storageFailure("无法完整读取 " + label);
    return bytes;
}

fs::path userConfigPath() { return userDirectory(true) / "config.json"; }

json::Object userConfig(const fs::path& path) {
    if (!fs::exists(path)) return {};
    auto label = "Lyra 用户配置 " + pathText(path);
    if (!fs::is_regular_file(path)) storageFailure("无效的 " + label);
    auto document = parseJsonObject(readBounded(path, wire::maxBodyBytes, label));
    if (!document) registryFailure("LYK0001", label + "：" + llvm::toString(document.takeError()));
    return std::move(*document);
}

#ifdef _WIN32
std::wstring credentialName(const string& source) { return L"Lyra/registry/" + fromUtf8(digest(source)).native(); }

string readCredential(const string& source) {
    PCREDENTIALW entry = nullptr;
    if (!CredReadW(credentialName(source).c_str(), CRED_TYPE_GENERIC, 0, &entry)) {
        if (GetLastError() == ERROR_NOT_FOUND) return {};
        storageFailure("无法读取 Lyra 注册中心凭据");
    }
    std::unique_ptr<void, decltype(&CredFree)> memory(entry, CredFree);
    if (!entry->CredentialBlobSize) return {};
    return string(reinterpret_cast<const char*>(entry->CredentialBlob), entry->CredentialBlobSize);
}

void saveCredential(const string& source, const string& token) {
    auto name = credentialName(source);
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = name.data();
    credential.CredentialBlobSize = static_cast<DWORD>(token.size());
    credential.CredentialBlob = reinterpret_cast<BYTE*>(const_cast<char*>(token.data()));
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    if (!CredWriteW(&credential, 0)) storageFailure("无法保存 Lyra 注册中心凭据");
}

void deleteCredential(const string& source) {
    if (!CredDeleteW(credentialName(source).c_str(), CRED_TYPE_GENERIC, 0) && GetLastError() != ERROR_NOT_FOUND)
        storageFailure("无法删除 Lyra 注册中心凭据");
}
#else
fs::path credentialFile(const string& source, bool create) {
    auto directory = userDirectory(true) / "registry-credentials-v1";
    privateDirectory(directory, create);
    return directory / digest(source);
}

string readCredential(const string& source) {
    auto file = credentialFile(source, false);
    struct stat details{};
    if (::lstat(file.c_str(), &details) != 0) {
        if (errno == ENOENT) return {};
        storageFailure("无法读取 Lyra 注册中心凭据");
    }
    if (!S_ISREG(details.st_mode) || details.st_uid != ::geteuid() || (details.st_mode & 077) != 0)
        storageFailure("Lyra 注册中心凭据必须仅允许当前用户读取");
    return readBounded(file, maxTokenBytes, "Lyra 注册中心凭据");
}

void saveCredential(const string& source, const string& token) {
    auto target = credentialFile(source, true);
    StagingDirectory staging(target.parent_path());
    auto file = staging.path / "credential";
    std::ofstream output(file, std::ios::binary);
    if (!output || ::chmod(file.c_str(), 0600) != 0) storageFailure("无法创建 Lyra 注册中心凭据");
    output.write(token.data(), token.size());
    output.close();
    if (!output) storageFailure("无法保存 Lyra 注册中心凭据");
    fs::rename(file, target);
}

void deleteCredential(const string& source) { fs::remove(credentialFile(source, false)); }
#endif

string selectedToken(const string& source) {
#ifdef _WIN32
    auto environmentSource = environment(L"LYRA_REGISTRY_SOURCE");
    auto environmentToken = envValue(L"LYRA_REGISTRY_TOKEN");
#else
    auto environmentSource = environment("LYRA_REGISTRY_SOURCE");
    auto environmentToken = environment("LYRA_REGISTRY_TOKEN");
#endif
    if (!environmentSource.empty() && !environmentToken.empty()) {
        auto address = parseAddress(environmentSource);
        if (!address) invalidRegistry("LYRA_REGISTRY_SOURCE 必须是 HTTP(S) 注册中心的基地址");
        while (address->path.ends_with('/')) address->path.pop_back();
        if (address->base() == source) {
#ifdef _WIN32
            string token(environmentToken.begin(), environmentToken.end());
            auto isAscii = [](wchar_t ch) { return ch > 0 && ch < 128; };
            if (!std::ranges::all_of(environmentToken, isAscii)) requireToken("");
#else
            const auto& token = environmentToken;
#endif
            requireToken(token);
            return token;
        }
    }
    auto token = readCredential(source);
    if (!token.empty()) requireToken(token);
    return token;
}

void authenticationRequired(const string& source, const string& label) {
    registryFailure("authentication_required", label + " 需要访问令牌。请运行 lyra login " + source);
}

std::string registryHelper() {
    auto path = executablePath(sdkRoot() / "libexec" / "lyra" / "lyra-registry-download");
    if (!fs::is_regular_file(path)) storageFailure("Lyra SDK 缺少注册中心传输程序：" + pathText(path));
    return pathText(path);
}

struct Response {
    std::uint32_t status{};
    string bytes, etag, mediaType, retryAfter, cacheControl;
    bool exhausted{};
};

#ifdef _WIN32
struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~Handle() { close(); }
    void close() { if (value != INVALID_HANDLE_VALUE) CloseHandle(std::exchange(value, INVALID_HANDLE_VALUE)); }
};
#else
struct Descriptor {
    int value = -1;
    ~Descriptor() { close(); }
    void close() { if (value >= 0) ::close(std::exchange(value, -1)); }
};
#endif

bool runRequestHelper(const fs::path& output, const fs::path& body, string_view input) {
    auto program = fromUtf8(registryHelper());
#ifdef _WIN32
    SECURITY_ATTRIBUTES inherited{sizeof(inherited), nullptr, TRUE};
    Handle reader, writer;
    if (!CreatePipe(&reader.value, &writer.value, &inherited, 0) ||
        !SetHandleInformation(writer.value, HANDLE_FLAG_INHERIT, 0)) return false;
    Handle response{CreateFileW(longWindowsPath(output).c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherited, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
    Handle errors{CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherited, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
    if (response.value == INVALID_HANDLE_VALUE || errors.value == INVALID_HANDLE_VALUE) return false;
    STARTUPINFOW start{};
    start.cb = sizeof(start);
    start.dwFlags = STARTF_USESTDHANDLES;
    start.hStdInput = reader.value;
    start.hStdOutput = response.value;
    start.hStdError = errors.value;
    auto command = L"\"" + program.native() + L"\" request \"" + longWindowsPath(body) + L"\"";
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &start, &child)) return false;
    Handle process{child.hProcess}, thread{child.hThread};
    reader.close();
    response.close();
    auto write = std::jthread([&writer, input] {
        auto remaining = input;
        while (!remaining.empty()) {
            DWORD sent = 0;
            if (!WriteFile(writer.value, remaining.data(), static_cast<DWORD>(std::min<size_t>(remaining.size(), 65536)), &sent, nullptr) || !sent) break;
            remaining.remove_prefix(sent);
        }
        writer.close();
    });
    if (WaitForSingleObject(process.value, 35000) != WAIT_OBJECT_0) {
        TerminateProcess(process.value, 1);
        WaitForSingleObject(process.value, INFINITE);
        return false;
    }
    DWORD status = 1;
    return GetExitCodeProcess(process.value, &status) && status == 0;
#else
    int ends[2];
    if (::pipe2(ends, O_CLOEXEC) != 0) return false;
    Descriptor reader{ends[0]}, writer{ends[1]};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) return false;
    struct Actions {
        posix_spawn_file_actions_t& value;
        ~Actions() { posix_spawn_file_actions_destroy(&value); }
    } cleanup{actions};
    if (posix_spawn_file_actions_adddup2(&actions, reader.value, STDIN_FILENO) != 0 ||
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, output.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600) != 0) return false;
    auto name = program.native(), destination = body.native();
    char requestArgument[] = "request";
    char* args[]{name.data(), requestArgument, destination.data(), nullptr};
    pid_t child;
    if (posix_spawn(&child, name.c_str(), &actions, nullptr, args, environ) != 0) return false;
    reader.close();
    auto write = std::jthread([&writer, input] {
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &mask, nullptr);
        auto remaining = input;
        while (!remaining.empty()) {
            auto sent = ::write(writer.value, remaining.data(), std::min<size_t>(remaining.size(), 65536));
            if (sent < 0 && errno == EINTR) continue;
            if (sent <= 0) break;
            remaining.remove_prefix(static_cast<size_t>(sent));
        }
        writer.close();
    });
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(35);
    int status;
    for (;;) {
        auto result = waitpid(child, &status, WNOHANG);
        if (result == child) return WIFEXITED(status) && WEXITSTATUS(status) == 0;
        if (result < 0 && errno != EINTR) return false;
        if (std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    kill(child, SIGKILL);
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    return false;
#endif
}

Response exchange(const fs::path& scratchParent, string_view method, const string& url, string_view token,
    string_view etag, size_t limit, string_view body, std::span<const RegistryPart> parts, const string& label) {
    StagingDirectory staging(scratchParent);
    auto responsePath = staging.path / "response";
    auto bodyPath = staging.path / "body";
    std::ostringstream request;
    wire::writeField(request, method);
    wire::writeField(request, url);
    wire::writeField(request, token);
    wire::writeField(request, etag);
    wire::writeNumber(request, static_cast<std::uint32_t>(limit));
    wire::writeField(request, body);
    wire::writeNumber(request, static_cast<std::uint32_t>(parts.size()));
    for (const auto& part : parts) {
        wire::writeField(request, part.name);
        wire::writeField(request, part.contentType);
        wire::writeField(request, part.filename);
        wire::writeField(request, part.bytes);
    }
    if (!runRequestHelper(responsePath, bodyPath, request.view()))
        registryFailure("unavailable", "注册中心请求失败：" + label);
    std::ifstream metadata(responsePath, std::ios::binary);
    Response response;
    string error;
    std::uint32_t tooLarge;
    if (!wire::readNumber(metadata, response.status) || !wire::readNumber(metadata, tooLarge) ||
        !wire::readField(metadata, response.etag) || !wire::readField(metadata, response.mediaType) ||
        !wire::readField(metadata, response.retryAfter) || !wire::readField(metadata, response.cacheControl) || !wire::readField(metadata, error))
        storageFailure("注册中心传输响应无效：" + label);
    if (tooLarge) registryFailure("payload_too_large", label + " 超过大小限制");
    if (!response.status) registryFailure("unavailable", "注册中心请求失败：" + label + " (" + error + ")");
    response.bytes = readBounded(bodyPath, std::max<size_t>(limit, 1024 * 1024), label);
    return response;
}

bool retriable(std::uint32_t status) {
    return status == 408 || status == 425 || status == 429 || status == 500 || status == 502 || status == 503 || status == 504;
}

Response request(const fs::path& scratchParent, string_view method, const string& url, string_view token,
    string_view etag, size_t limit, string_view body, std::span<const RegistryPart> parts, const string& label) {
    if (url.size() > wire::maxFieldBytes) invalidRegistry("注册中心请求 URL 过长：" + label);
    for (unsigned attempt = 0;; ++attempt) {
        auto response = exchange(scratchParent, method, url, token, etag, limit, body, parts, label);
        if (!retriable(response.status)) return response;
        response.exhausted = true;
        if (attempt == 2) return response;
        if (!response.retryAfter.empty()) {
            unsigned seconds;
            auto end = response.retryAfter.data() + response.retryAfter.size();
            auto read = std::from_chars(response.retryAfter.data(), end, seconds);
            if (read.ec != std::errc{} || read.ptr != end || seconds > 30) return response;
            std::this_thread::sleep_for(std::chrono::seconds(seconds));
        } else std::this_thread::sleep_for(std::chrono::milliseconds(250 * (1u << attempt)));
    }
}

[[noreturn]] void responseError(const Response& response, const string& source, const string& label,
    string_view token, string_view missing) {
    if (response.status == 401) {
        try { authenticationRequired(source, label); }
        catch (RegistryError& error) { error.httpStatus = 401; throw; }
    }
    string code = response.status == 403 ? "forbidden" : response.status == 404 ? string(missing) :
        response.status == 409 ? "version_exists" : response.status == 413 ? "payload_too_large" :
        response.status == 415 ? "unsupported_media_type" : response.status == 422 ? "invalid_metadata" :
        response.status == 429 ? "rate_limited" : response.status >= 500 ? "unavailable" : "registry_invalid";
    string detail;
    auto media = lowercase(string_view(response.mediaType).substr(0, response.mediaType.find(';')));
    if (media == "application/problem+json") {
        if (auto parsed = parseJsonObject(response.bytes)) {
            auto problemCode = parsed->getString("code");
            if (problemCode && !problemCode->empty() && problemCode->size() <= 64 &&
                std::ranges::all_of(*problemCode, [](char ch) { return (ch >= 'a' && ch <= 'z') || digit(ch) || ch == '_'; }) &&
                (token.empty() || !string_view(*problemCode).contains(token))) code = problemCode->str();
            if (auto text = parsed->getString("detail"); text && text->size() <= 4096) {
                detail = text->str();
                for (char& ch : detail) if (static_cast<unsigned char>(ch) < 32 || ch == 127) ch = ' ';
                size_t position = 0;
                while (!token.empty() && (position = detail.find(token, position)) != string::npos) {
                    detail.replace(position, token.size(), "[已隐藏]");
                    position += string_view("[已隐藏]").size();
                }
            }
        } else llvm::consumeError(parsed.takeError());
    }
    auto reason = label + " (HTTP " + std::to_string(response.status) + ")";
    if (!detail.empty()) reason += "：" + detail;
    if (response.status == 429 && !response.retryAfter.empty()) reason += "，请在 " + response.retryAfter + " 秒后重试";
    throw RegistryError{std::move(code), std::move(reason), {}, response.status, response.exhausted};
}

bool validETag(string_view etag) {
    if (etag.starts_with("W/")) etag.remove_prefix(2);
    if (etag.size() < 2 || etag.front() != '"' || etag.back() != '"') return false;
    return std::ranges::all_of(etag.substr(1, etag.size() - 2), [](unsigned char ch) { return ch == 0x21 || (ch >= 0x23 && ch <= 0x7e); });
}

optional<RegistryResource> cachedResource(const fs::path& file, size_t limit, const string& label) {
    if (linkLike(file) || !fs::is_regular_file(file)) return {};
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    if (!input) storageFailure("无法读取注册中心缓存：" + label);
    auto total = input.tellg();
    input.seekg(0);
    RegistryResource result{{}, {}, file, file, false};
    std::array<char, cacheMagic.size()> magic;
    if (!input.read(magic.data(), magic.size()) || string_view(magic.data(), magic.size()) != cacheMagic ||
        !wire::readField(input, result.etag) || !wire::readField(input, result.cacheControl)) return {};
    string obtained;
    if (!wire::readField(input, obtained)) return {};
    auto remaining = total - input.tellg();
    if (remaining < 0 || static_cast<std::uint64_t>(remaining) > limit) return {};
    if (!validETag(result.etag)) result.etag.clear();
    result.bytes.resize(static_cast<size_t>(remaining));
    if (!input.read(result.bytes.data(), result.bytes.size()) || input.bad()) return {};
    return result;
}

string requireApi(const string& source, const RegistryDiscovery& discovery, string_view capability, bool authenticated) {
    if (!isNetworkRegistry(source) || !discovery.api) registryFailure("read_only", "注册中心没有 API：" + source);
    if (!capability.empty() && !discovery.capabilities.contains(capability))
        registryFailure("read_only", "注册中心未提供 " + string(capability) + "：" + source);
    if (authenticated) {
        auto from = parseAddress(source), to = parseAddress(*discovery.api);
        if (from->origin() != to->origin() || !to->permitsCredentials())
            invalidRegistry("带凭据的注册中心 API 需要与来源同源，并使用 HTTPS 或 loopback：" + source);
    }
    return *discovery.api;
}

}

bool isNetworkRegistry(string_view source) { return source.starts_with("http://") || source.starts_with("https://"); }

fs::path localRegistryDirectory(string_view source) { return fromUtf8(source.substr(localPrefix.size())); }

string normalizeRemoteRegistry(string_view url) {
    auto address = parseAddress(url);
    if (!address) invalidRegistry("注册中心地址必须是有效的 HTTP(S) 基地址，且禁止 userinfo、query 和 fragment");
    while (address->path.ends_with('/')) address->path.pop_back();
    return address->base();
}

string normalizeRegistry(string_view input, const fs::path& directory) {
    if (input.contains("://")) return normalizeRemoteRegistry(input);
    if (input.empty() || input.contains('\0') || input.contains('|') || !json::isUTF8(input))
        invalidRegistry("注册中心来源必须是 HTTP(S) URL 或有效的本地目录");
    return string(localPrefix) + pathText(fs::weakly_canonical(fs::absolute(directory / fromUtf8(input))));
}

optional<string> defaultRegistry() {
    auto path = userConfigPath();
    auto config = userConfig(path);
    auto value = config.get("registry");
    if (!value) return {};
    auto url = value->getAsString();
    if (!url) registryFailure("LYK0001", "Lyra 用户配置的 registry 应为 URL 字符串：" + pathText(path));
    return normalizeRemoteRegistry(*url);
}

void setDefaultRegistry(optional<string_view> url) {
    auto path = userConfigPath();
    auto config = userConfig(path);
    if (url) {
        normalizeRemoteRegistry(*url);
        config["registry"] = string(*url);
    } else if (!config.erase("registry")) return;
    auto bytes = llvm::formatv("{0:2}\n", json::Value(std::move(config))).str();
    StagingDirectory staging(path.parent_path());
    auto file = staging.path / "config.json";
    std::ofstream output(file, std::ios::binary);
    output.write(bytes.data(), bytes.size());
    output.close();
    if (!output) storageFailure("无法写入 Lyra 用户配置：" + pathText(path));
    fs::rename(file, path);
}

string readRegistryToken() {
#ifdef _WIN32
    struct Echo {
        HANDLE handle = GetStdHandle(STD_INPUT_HANDLE);
        DWORD mode;
        bool interactive = GetConsoleMode(handle, &mode) != 0;
        ~Echo() { if (interactive) SetConsoleMode(handle, mode); }
    } input;
    if (input.interactive && !SetConsoleMode(input.handle, input.mode & ~ENABLE_ECHO_INPUT))
        storageFailure("无法关闭令牌输入回显");
#else
    struct Echo {
        bool interactive = ::isatty(STDIN_FILENO) != 0;
        termios mode{};
        ~Echo() { if (interactive) ::tcsetattr(STDIN_FILENO, TCSANOW, &mode); }
    } input;
    if (input.interactive) {
        if (::tcgetattr(STDIN_FILENO, &input.mode) != 0) {
            input.interactive = false;
            storageFailure("无法读取终端输入设置");
        }
        auto hidden = input.mode;
        hidden.c_lflag &= ~ECHO;
        if (::tcsetattr(STDIN_FILENO, TCSANOW, &hidden) != 0) storageFailure("无法关闭令牌输入回显");
    }
#endif
    if (input.interactive) std::cerr << "访问令牌：" << std::flush;
    string token;
    while (token.size() <= maxTokenBytes) {
        auto ch = std::cin.get();
        if (ch == '\n' || ch == std::char_traits<char>::eof()) break;
        token.push_back(static_cast<char>(ch));
    }
    if (input.interactive) std::cerr << '\n';
    if (std::cin.bad()) storageFailure("无法读取注册中心访问令牌");
    if (token.ends_with('\r')) token.pop_back();
    requireToken(token);
    return token;
}

bool verifyRegistrySignature(string_view key, string_view signature, string_view message) {
    auto program = registryHelper();
    auto keyHex = llvm::toHex(llvm::arrayRefFromStringRef(key), true);
    auto signatureHex = llvm::toHex(llvm::arrayRefFromStringRef(signature), true);
    auto messageHex = llvm::toHex(llvm::arrayRefFromStringRef(message), true);
    llvm::StringRef args[] = {program, "verify-ed25519", keyHex, signatureHex, messageHex};
    auto code = llvm::sys::ExecuteAndWait(program, args, std::nullopt, {}, 10);
    if (code < 0) storageFailure("无法运行注册中心签名验证程序");
    return code == 0;
}

fs::path dependencyCachePath() {
    if (auto override = cacheOverride(); !override.empty()) return fs::absolute(override).lexically_normal();
#ifdef _WIN32
    return userDirectory(false) / "cache";
#else
    const auto home = fromUtf8(environment("HOME"));
#ifdef __APPLE__
    if (home.is_absolute()) return home / "Library/Caches/Lyra";
#else
    auto xdg = fromUtf8(environment("XDG_CACHE_HOME"));
    if (xdg.is_absolute()) return xdg / "lyra";
    if (home.is_absolute()) return home / ".cache/lyra";
#endif
    storageFailure("找不到当前用户的 Lyra 缓存目录");
#endif
}

RegistryClient::RegistryClient(bool offline, bool readOnly)
    : offline(offline || readOnly), readOnly(readOnly) {}

const fs::path& RegistryClient::cachePath() const {
    if (cache.empty()) cache = dependencyCachePath();
    return cache;
}

fs::path RegistryClient::cacheRoot(const string& source, string_view token, bool create) const {
    if (token.empty()) return cachePath();
    auto base = cachePath() / "restricted";
    privateDirectory(base, create);
    auto scope = base / cacheKey(source, token, {});
    privateDirectory(scope, create);
    return scope;
}

fs::path RegistryClient::scratch() const {
    auto path = cachePath() / "tmp";
    privateDirectory(path, true);
    return path;
}

const string& RegistryClient::tokenFor(const string& source) {
    if (auto found = tokens.find(source); found != tokens.end()) return found->second;
    return tokens.emplace(source, selectedToken(source)).first->second;
}

RegistryResource RegistryClient::readResource(const string& source, const string& relative, string_view kind, string_view key,
    const string& label, size_t limit, bool mutableResource, std::string_view missing, bool discovery) {
    const bool network = isNetworkRegistry(source);
    string_view token;
    if (!discovery && discover(source).restricted) {
        token = tokenFor(source);
        if (token.empty()) authenticationRequired(source, label);
    }
    limit = std::min(limit, wire::maxBodyBytes);
    auto local = network ? fs::path{} : localRegistryDirectory(source) / fromUtf8(relative);
    if (readOnly && !network && fs::is_regular_file(local)) return {readBounded(local, limit, label), {}, {}, std::move(local)};
    auto metadata = cacheRoot(source, token, !readOnly) / "metadata";
    privateDirectory(metadata, !readOnly);
    auto partition = token.empty() ? metadata / digest(source) : metadata;
    auto cached = partition / kind / (digest(key) + ".cache");
    auto lockPath = cached; lockPath += ".lock";
    // Writers serialize revalidation with publication so an older reply cannot overwrite a newer state.
    std::shared_ptr<FileLock> access;
    if (!readOnly) access = std::make_shared<FileLock>(lockPath, FileLockMode::Exclusive);
    std::optional<FileLock> reader;
    if (readOnly && fs::exists(lockPath)) {
        reader.emplace(lockPath, FileLockMode::Shared, false, false);
        if (!reader->acquired()) throw RegistryError{"offline_missing", "缓存正在更新：" + label, cached};
    }
    if (!network) {
        if (fs::is_regular_file(local)) return {readBounded(local, limit, label), {}, cached, local, true, {}, std::move(access)};
        if (!offline) registryFailure(string(missing), "缺少注册中心资源：" + label);
    }
    auto previous = cachedResource(cached, limit, label);
    if (previous && (offline || !mutableResource)) {
        if (!readOnly) fs::last_write_time(cached, fs::file_time_type::clock::now());
        return std::move(*previous);
    }
    if (offline) throw RegistryError{"offline_missing", "离线缺少 " + label, network ? cached : local};
    auto response = request(scratch(), "GET", source + '/' + relative, token,
        previous ? string_view(previous->etag) : string_view{}, limit, {}, {}, label);
    if (response.status == 304) {
        if (!previous || previous->etag.empty()) invalidRegistry("未发送缓存摘要时收到 304：" + label);
        if (!response.etag.empty() && validETag(response.etag)) previous->etag = std::move(response.etag);
        if (!response.cacheControl.empty()) previous->cacheControl = std::move(response.cacheControl);
        previous->needsCache = true;
        previous->writeLock = std::move(access);
        return std::move(*previous);
    }
    if (discovery && response.status != 200 && !retriable(response.status))
        throw RegistryError{"registry_invalid", "发现文档必须可匿名读取：" + source, {}, response.status};
    if (response.status != 200) responseError(response, source, label, token, missing);
    if (!validETag(response.etag)) response.etag.clear();
    return {std::move(response.bytes), std::move(response.etag), cached, cached, true, std::move(response.cacheControl), std::move(access)};
}

const RegistryDiscovery& RegistryClient::discover(const string& source) {
    if (auto found = discoveries.find(source); found != discoveries.end()) return found->second.document;
    auto resource = readResource(source, string(discoveryFile), "discovery", {}, "发现文档 " + source,
        wire::maxBodyBytes, true, "registry_invalid", true);
    auto document = parseDiscovery(source, resource.bytes);
    verified(resource);
    return discoveries.emplace(source, DiscoveryEntry{std::move(document), std::move(resource.path)}).first->second.document;
}

fs::path RegistryClient::discoveryPath(const string& source) const {
    if (auto found = discoveries.find(source); found != discoveries.end()) return found->second.path;
    if (!isNetworkRegistry(source)) return localRegistryDirectory(source) / fromUtf8(discoveryFile);
    return cachePath() / "metadata" / digest(source) / "discovery" / (digest({}) + ".cache");
}

RegistryResource RegistryClient::summary(const string& source, const string& name) {
    const auto& discovery = discover(source);
    return readResource(source, discovery.packages + name + ".json", "summaries", name,
        "包摘要 " + name + " (" + source + ")", wire::maxBodyBytes, true, "package_not_found");
}

RegistryResource RegistryClient::version(const string& source, const string& name, const string& version, const string& hash) {
    const auto& discovery = discover(source);
    auto release = name + '/' + version;
    return readResource(source, discovery.packages + release + ".json", "versions", release + '/' + hash,
        "版本文档 " + name + '@' + version + " sha256=" + hash + " (" + source + ")", wire::maxBodyBytes, false, "version_not_found");
}

ContentPaths RegistryClient::contentPaths(const string& source, const string& hash, bool create) {
    const auto& discovery = discover(source);
    auto token = discovery.restricted ? string_view(tokenFor(source)) : string_view{};
    if (discovery.restricted && token.empty()) authenticationRequired(source, "制品 sha256=" + hash);
    auto root = cacheRoot(source, token, create);
    auto artifacts = root / "artifacts", sources = root / "sources", locks = root / "locks";
    for (const auto& directory : {artifacts, sources, locks}) privateDirectory(directory, create);
    return {artifacts / (hash + ".lypkg"), sources / hash, locks / (hash + ".lease"), locks / (hash + ".write")};
}

string RegistryClient::artifact(const string& source, const string& name, const string& version, const string& hash,
    const ContentPaths& paths, bool repair) {
    const auto& discovery = discover(source);
    auto label = "制品 " + name + '@' + version + " sha256=" + hash + " (" + source + ")";
    auto limit = std::min(discovery.artifactBytes, wire::maxBodyBytes);
    auto linked = linkLike(paths.artifact);
    if (linked || fs::exists(paths.artifact)) {
        if (!linked && fs::is_regular_file(paths.artifact) && fs::file_size(paths.artifact) <= limit) {
            auto bytes = readBounded(paths.artifact, limit, label);
            if (digest(bytes) == hash) return bytes;
        }
        if (!repair || (offline && isNetworkRegistry(source)))
            registryFailure("cache_corrupt", "制品缓存损坏，请运行 lyra fetch：" + label);
    }
    const auto relative = discovery.artifacts + hash + ".lypkg";
    if (!isNetworkRegistry(source) && !readOnly) {
        auto local = localRegistryDirectory(source) / fromUtf8(relative);
        if (fs::is_regular_file(local)) return readBounded(local, limit, label);
        if (!offline) registryFailure("artifact_not_found", "缺少注册中心资源：" + label);
    }
    if (offline) throw RegistryError{"offline_missing", "离线缺少 " + label, paths.artifact};
    auto token = discovery.restricted ? string_view(tokenFor(source)) : string_view{};
    auto response = request(scratch(), "GET", source + '/' + relative, token, {}, limit, {}, {}, label);
    if (response.status != 200) responseError(response, source, label, token, "artifact_not_found");
    return std::move(response.bytes);
}

RegistryResource RegistryClient::readme(const string& source, const string& name, const string& version, const string& hash) {
    const auto& discovery = discover(source);
    auto release = name + '/' + version;
    return readResource(source, discovery.packages + release + "/readme.md", "readmes", release + '/' + hash,
        "README " + name + '@' + version + " sha256=" + hash + " (" + source + ")", discovery.readmeBytes, false, "version_not_found");
}

void RegistryClient::verified(const RegistryResource& resource) const {
    if (readOnly || !resource.needsCache) return;
    auto policy = lowercase(resource.cacheControl);
    llvm::SmallVector<llvm::StringRef, 8> directives;
    llvm::StringRef(policy).split(directives, ',');
    if (std::ranges::any_of(directives, [](llvm::StringRef directive) { return directive.trim() == "no-store"; })) {
        fs::remove(resource.cachePath);
        return;
    }
    StagingDirectory staging(resource.cachePath.parent_path());
    auto file = staging.path / "cache";
    std::ofstream output(file, std::ios::binary);
    output.write(cacheMagic.data(), cacheMagic.size());
    wire::writeField(output, resource.etag);
    wire::writeField(output, resource.cacheControl);
    wire::writeField(output, std::to_string(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now())));
    output.write(resource.bytes.data(), resource.bytes.size());
    output.close();
    if (!output) storageFailure("无法写入注册中心缓存：" + pathText(resource.cachePath));
    if constexpr (!windows) fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write);
    publishExecutable(file, resource.cachePath);
}

string RegistryClient::apiRequest(const string& source, string_view capability, string_view method,
    string_view relativePath, string_view body, std::span<const RegistryPart> parts, bool anonymousSearch) {
    if (offline) registryFailure("offline_missing", "离线时无法调用注册中心 API：" + source);
    const auto& discovery = discover(source);
    bool authenticated = !anonymousSearch || discovery.restricted;
    auto api = requireApi(source, discovery, capability, authenticated);
    auto path = relativePath.substr(0, relativePath.find('?'));
    if (!path.starts_with('/') || path.starts_with("//") || !urlPathValid(path) || relativePath.contains('#') ||
        api.size() + relativePath.size() > wire::maxFieldBytes) invalidRegistry("注册中心 API 请求路径无效");
    string_view token;
    if (authenticated) {
        token = tokenFor(source);
        if (token.empty()) authenticationRequired(source, "注册中心 API");
    }
    for (const auto& part : parts) {
        if (part.name == "artifact" && part.bytes.size() > std::min(wire::maxBodyBytes, discovery.artifactBytes))
            registryFailure("payload_too_large", "制品超过注册中心大小限制");
        if (part.name == "readme" && part.bytes.size() > std::min(wire::maxBodyBytes, discovery.readmeBytes))
            registryFailure("readme_too_large", "README 超过注册中心大小限制");
    }
    auto response = request(scratch(), method, api + string(relativePath), token,
        {}, wire::maxBodyBytes, body, parts, "注册中心 API " + string(capability) + " (" + source + ")");
    if (response.status < 200 || response.status >= 300) responseError(response, source, "注册中心 API " + string(capability), token, "version_not_found");
    return std::move(response.bytes);
}

string RegistryClient::login(const string& source, const string& token) {
    if (offline) registryFailure("offline_missing", "离线时无法验证注册中心凭据：" + source);
    requireToken(token);
    const auto& discovery = discover(source);
    if (!isNetworkRegistry(source) || (!discovery.api && !discovery.restricted))
        registryFailure("read_only", "注册中心的静态读取面无需登录：" + source);
    string identity;
    if (discovery.api) {
        auto api = requireApi(source, discovery, {}, true);
        auto response = request(scratch(), "GET", api + "/me", token, {}, wire::maxBodyBytes,
            {}, {}, "验证注册中心凭据 " + source);
        if (response.status != 200) responseError(response, source, "验证注册中心凭据", token, "registry_invalid");
        auto document = parseJsonObject(response.bytes);
        if (!document) {
            llvm::consumeError(document.takeError());
            invalidRegistry("注册中心 /me 返回了无效的 JSON");
        }
        auto account = document->getObject("account");
        if (!account || account->getString("handle").value_or("").empty() || !document->getBoolean("admin").has_value() ||
            !document->getArray("capabilities") || !document->getArray("scopes")) invalidRegistry("注册中心 /me 返回了无效的账户数据");
        identity = std::move(response.bytes);
    }
    saveCredential(source, token);
    tokens.insert_or_assign(source, token);
    return identity;
}

void RegistryClient::logout(const string& source) {
    if (!isNetworkRegistry(source)) registryFailure("read_only", "本地注册中心无需登录：" + source);
    deleteCredential(source);
    tokens.erase(source);
}

}
