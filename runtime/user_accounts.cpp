#include "managed.h"
#include "strings.h"
#include "windows_security.h"

#include <cerrno>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#ifndef _WIN32
#include <grp.h>
#include <pwd.h>
#include <unistd.h>
#endif

namespace {

enum AccountStatus { invalid = -1, missing = -2, unsupported = -3, invalidEncoding = -4 };

struct AccountResult {
    std::int64_t status;
    std::uint64_t number;
    const void* name;
    const void* sid;
};

const AccountResult* result(std::int64_t status, std::uint64_t number = 0, std::string_view name = {}, std::string_view sid = {}) {
    if (!name.empty() && !lyraUtf8Valid(name.data(), name.size())) {
        status = invalidEncoding;
        name = {};
    }
    const void* nameValue = nullptr;
    const void* sidValue = nullptr;
    lyraRuntime::GcNativeRoots roots(nameValue, sidValue);
    if (!name.empty()) nameValue = lyraStringFromBytes(name.data(), name.size());
    if (!sid.empty()) sidValue = lyraStringFromBytes(sid.data(), sid.size());
    auto* stored = lyraGcAllocTyped<AccountResult, offsetof(AccountResult, name), offsetof(AccountResult, sid)>();
    *stored = {status, number, nameValue, sidValue};
    return stored;
}

std::string_view managedText(const void* value) { return {lyraStringBytes(value), lyraStringLength(value)}; }
bool validKey(std::string_view key) { return !key.empty() && key.find('\0') == key.npos; }

#ifdef _WIN32
using namespace lyraRuntime::windowsSecurity;

std::int64_t accountStatus(DWORD error) {
    if (error == ERROR_NONE_MAPPED) return missing;
    if (error == ERROR_NO_UNICODE_TRANSLATION) return invalidEncoding;
    return error;
}

bool matchesAccount(SID_NAME_USE use, PSID sid, bool group) {
    // These well-known service identities are also issued as process token users.
    const bool service = use == SidTypeWellKnownGroup &&
        (IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinLocalServiceSid) || IsWellKnownSid(sid, WinNetworkServiceSid));
    if (group) return use == SidTypeGroup || use == SidTypeAlias || (use == SidTypeWellKnownGroup && !service);
    return use == SidTypeUser || use == SidTypeComputer || service;
}

const AccountResult* lookupSid(PSID sid, bool group) {
    DWORD nameSize{}, domainSize{};
    std::vector<wchar_t> name, domain;
    SID_NAME_USE use{};
    DWORD error{};
    {
        lyraRuntime::GcBlocking gc;
        while (!LookupAccountSidW(nullptr, sid, name.data(), &nameSize, domain.data(), &domainSize, &use)) {
            error = GetLastError();
            if (error != ERROR_INSUFFICIENT_BUFFER) break;
            name.resize(nameSize);
            domain.resize(domainSize);
            error = ERROR_SUCCESS;
        }
    }
    if (error != ERROR_SUCCESS) return result(accountStatus(error));
    if (!matchesAccount(use, sid, group)) return result(missing);
    auto accountName = utf8(std::wstring_view(name.data(), nameSize));
    if (accountName.empty()) return result(invalidEncoding);
    if (domainSize) {
        auto prefix = utf8(std::wstring_view(domain.data(), domainSize));
        if (prefix.empty()) return result(invalidEncoding);
        accountName = std::move(prefix) + '\\' + accountName;
    }
    std::string text;
    if (auto error = sidText(sid, text)) return result(accountStatus(error));
    return result(0, 0, accountName, text);
}

const AccountResult* lookupName(const wchar_t* key, bool group) {
    DWORD sidSize{}, domainSize{};
    std::vector<std::byte> sid;
    std::vector<wchar_t> domain;
    SID_NAME_USE use{};
    DWORD error{};
    {
        lyraRuntime::GcBlocking gc;
        while (!LookupAccountNameW(nullptr, key, sid.data(), &sidSize, domain.data(), &domainSize, &use)) {
            error = GetLastError();
            if (error != ERROR_INSUFFICIENT_BUFFER) break;
            sid.resize(sidSize);
            domain.resize(domainSize);
            error = ERROR_SUCCESS;
        }
    }
    if (error != ERROR_SUCCESS) return result(accountStatus(error));
    return lookupSid(sid.data(), group);
}

const AccountResult* currentSid(bool group) {
    HANDLE token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return result(GetLastError());
    struct Token { HANDLE value; ~Token() { CloseHandle(value); } } owner{token};
    auto kind = group ? TokenPrimaryGroup : TokenUser;
    DWORD size{};
    if (GetTokenInformation(token, kind, nullptr, 0, &size) || GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        return result(GetLastError());
    std::vector<std::byte> bytes(size);
    if (!GetTokenInformation(token, kind, bytes.data(), size, &size)) return result(GetLastError());
    auto sid = group ? reinterpret_cast<TOKEN_PRIMARY_GROUP*>(bytes.data())->PrimaryGroup
                     : reinterpret_cast<TOKEN_USER*>(bytes.data())->User.Sid;
    std::string text;
    if (auto error = sidText(sid, text)) return result(accountStatus(error));
    return result(0, 0, {}, text);
}
#else

template<class Entry, class Query, class Id, class Name>
const AccountResult* lookup(int bufferSize, Query query, Id id, Name name) {
    auto initial = sysconf(bufferSize);
    std::vector<char> buffer(initial > 0 ? static_cast<std::size_t>(initial) : 1024);
    Entry entry{};
    for (;;) {
        Entry* found = nullptr;
        int status;
        {
            lyraRuntime::GcBlocking gc;
            status = query(&entry, buffer.data(), buffer.size(), &found);
        }
        if (!status) return found ? result(0, entry.*id, entry.*name) : result(missing);
        if (status == ENOENT || status == ESRCH) return result(missing);
        if (status != ERANGE || buffer.size() > buffer.max_size() / 2) return result(status);
        buffer.resize(buffer.size() * 2);
    }
}

template<class Query>
const AccountResult* users(Query query) { return lookup<passwd>(_SC_GETPW_R_SIZE_MAX, query, &passwd::pw_uid, &passwd::pw_name); }

template<class Query>
const AccountResult* groups(Query query) { return lookup<struct group>(_SC_GETGR_R_SIZE_MAX, query, &group::gr_gid, &group::gr_name); }
#endif

}

extern "C" const AccountResult* lyraOsAccountByName(const void* value, std::uint8_t group) {
    auto key = managedText(value);
    if (!validKey(key)) return result(invalid);
#ifdef _WIN32
    auto name = wide(key);
    return name.empty() ? result(invalidEncoding) : lookupName(name.c_str(), group);
#else
    std::string name(key);
    if (group) return groups([&](auto... args) { return getgrnam_r(name.c_str(), args...); });
    return users([&](auto... args) { return getpwnam_r(name.c_str(), args...); });
#endif
}

extern "C" const AccountResult* lyraOsAccountById(std::uint64_t numeric, const void* value, std::uint8_t sid, std::uint8_t group) {
#ifdef _WIN32
    if (!sid) return result(unsupported);
    auto key = managedText(value);
    if (!validKey(key)) return result(invalid);
    auto text = wide(key);
    if (text.empty()) return result(invalidEncoding);
    LocalMemory identifier;
    if (!ConvertStringSidToSidW(text.c_str(), &identifier.value)) {
        auto error = GetLastError();
        return result(error == ERROR_INVALID_SID ? std::int64_t{invalid} : accountStatus(error));
    }
    return lookupSid(identifier.value, group);
#else
    if (sid) return result(unsupported);
    if (group) {
        if (numeric > std::numeric_limits<gid_t>::max()) return result(invalid);
        return groups([&](auto... args) { return getgrgid_r(static_cast<gid_t>(numeric), args...); });
    }
    if (numeric > std::numeric_limits<uid_t>::max()) return result(invalid);
    return users([&](auto... args) { return getpwuid_r(static_cast<uid_t>(numeric), args...); });
#endif
}

extern "C" const AccountResult* lyraOsAccountCurrent(std::uint8_t group) {
#ifdef _WIN32
    return currentSid(group);
#else
    return result(0, group ? getegid() : geteuid());
#endif
}

extern "C" std::int64_t lyraOsAccountStatus(const AccountResult* account) { return account->status; }
extern "C" std::uint64_t lyraOsAccountNumber(const AccountResult* account) { return account->number; }
extern "C" const void* lyraOsAccountName(const AccountResult* account) { return account->name; }
extern "C" const void* lyraOsAccountSid(const AccountResult* account) { return account->sid; }
