#include "managed.h"
#include "strings.h"
#include "windows_security.h"

#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <aclapi.h>
#endif

namespace {

enum AclStatus { invalid = -1, unsupported = -2 };

struct AceResult {
    const void* value;
    std::int64_t status;
};

const AceResult* aceResult(std::int64_t status, const void* value = nullptr) {
    lyraRuntime::GcNativeRoots keep(value);
    auto* stored = lyraGcAllocTyped<AceResult, offsetof(AceResult, value)>();
    *stored = {value, status};
    return stored;
}

struct AclResult {
    const void* const* entries{};
    std::int64_t status{}, kind{}, revision{}, count{};
    std::uint8_t protectedAcl{};
};

const AclResult* aclResult(AclResult value) {
    lyraRuntime::GcNativeRoots keep(value.entries);
    auto* stored = lyraGcAllocTyped<AclResult, offsetof(AclResult, entries)>();
    *stored = value;
    return stored;
}

#ifdef _WIN32
using namespace lyraRuntime::windowsSecurity;

std::string_view managedText(const void* value) { return {lyraStringBytes(value), lyraStringLength(value)}; }

std::wstring nativeText(const void* value) {
    auto text = managedText(value);
    return text.find('\0') == text.npos ? wide(text) : std::wstring{};
}

std::int64_t fileAclStatus(DWORD status) {
    if (status == ERROR_NOT_SUPPORTED || status == ERROR_INVALID_FUNCTION || status == ERROR_NO_SECURITY_ON_OBJECT) return unsupported;
    return status;
}

struct FileHandle {
    HANDLE value;
    ~FileHandle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};

HANDLE openFile(const std::wstring& path, DWORD access) {
    return CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
}

static_assert(offsetof(ACCESS_ALLOWED_ACE, SidStart) == offsetof(ACCESS_DENIED_ACE, SidStart));
constexpr auto sidOffset = offsetof(ACCESS_ALLOWED_ACE, SidStart);

PSID accessSid(std::string_view entry) {
    constexpr auto firstSubAuthority = offsetof(SID, SubAuthority);
    if (entry.size() < sidOffset + firstSubAuthority) return nullptr;
    auto* sid = const_cast<char*>(entry.data() + sidOffset);
    auto subAuthorities = static_cast<unsigned char>(sid[offsetof(SID, SubAuthorityCount)]);
    if (entry.size() - sidOffset != GetSidLengthRequired(subAuthorities) || !IsValidSid(sid)) return nullptr;
    return sid;
}

bool compatibleAce(std::string_view entry) {
    ACE_HEADER header{};
    if (entry.size() < sizeof(header) || entry.size() % sizeof(DWORD) != 0) return false;
    std::memcpy(&header, entry.data(), sizeof(header));
    if (header.AceSize != entry.size()) return false;
    if (header.AceType == ACCESS_ALLOWED_ACE_TYPE || header.AceType == ACCESS_DENIED_ACE_TYPE) return accessSid(entry) != nullptr;
    return true;
}

bool makeAcl(std::int64_t revision, std::span<const void* const> entries, std::vector<std::byte>& storage) {
    constexpr auto maxSize = std::numeric_limits<WORD>::max();
    if (revision < ACL_REVISION || revision > ACL_REVISION_DS || entries.size() > maxSize) return false;
    ACL header{};
    storage.resize(sizeof(header));
    for (auto* value : entries) {
        auto bytes = managedText(value);
        if (!compatibleAce(bytes) || bytes.size() > maxSize - storage.size()) return false;
        auto* begin = reinterpret_cast<const std::byte*>(bytes.data());
        storage.insert(storage.end(), begin, begin + bytes.size());
    }
    header.AclSize = static_cast<WORD>(storage.size());
    header.AclRevision = static_cast<BYTE>(revision);
    header.AceCount = static_cast<WORD>(entries.size());
    std::memcpy(storage.data(), &header, sizeof(header));
    return IsValidAcl(reinterpret_cast<PACL>(storage.data()));
}

const AclResult* snapshot(PACL acl, BOOL present, SECURITY_DESCRIPTOR_CONTROL control) {
    AclResult result{.kind = present ? (acl ? 2 : 1) : 0, .protectedAcl = (control & SE_DACL_PROTECTED) != 0};
    if (!acl) return aclResult(result);
    if (!IsValidAcl(acl)) return aclResult({.status = ERROR_INVALID_ACL});
    auto** entries = lyraGcAllocRefs<const void*>(acl->AceCount);
    lyraRuntime::GcNativeRoots keep(entries);
    // Walk the checked native array once. GetAce would rescan from the first entry each time.
    auto* current = reinterpret_cast<const char*>(acl) + sizeof(ACL);
    for (std::size_t index = 0; index < acl->AceCount; ++index) {
        ACE_HEADER header{};
        std::memcpy(&header, current, sizeof(header));
        auto* value = lyraStringFromBytes(current, header.AceSize);
        lyraRuntime::gcWrite(entries + index);
        entries[index] = value;
        current += header.AceSize;
    }
    result.entries = entries;
    result.revision = acl->AclRevision;
    result.count = acl->AceCount;
    return aclResult(result);
}
#endif

}

extern "C" const AceResult* lyraOsWindowsAceBuild(const void* sid, std::uint32_t mask, std::uint8_t flags, std::uint8_t deny) {
#ifdef _WIN32
    auto text = nativeText(sid);
    if (text.empty()) return aceResult(invalid);
    LocalMemory trustee;
    if (!ConvertStringSidToSidW(text.c_str(), &trustee.value)) {
        auto error = GetLastError();
        return aceResult(error == ERROR_INVALID_SID ? std::int64_t{invalid} : error);
    }
    auto sidLength = GetLengthSid(trustee.value);
    ACE_HEADER header{static_cast<BYTE>(deny ? ACCESS_DENIED_ACE_TYPE : ACCESS_ALLOWED_ACE_TYPE), flags,
        static_cast<WORD>(sidOffset + sidLength)};
    std::vector<char> bytes(header.AceSize);
    std::memcpy(bytes.data(), &header, sizeof(header));
    std::memcpy(bytes.data() + offsetof(ACCESS_ALLOWED_ACE, Mask), &mask, sizeof(mask));
    std::memcpy(bytes.data() + sidOffset, trustee.value, sidLength);
    return aceResult(0, lyraStringFromBytes(bytes.data(), bytes.size()));
#else
    return aceResult(unsupported);
#endif
}

extern "C" std::int64_t lyraOsWindowsAceValidate(const void* bytes) {
#ifdef _WIN32
    std::vector<std::byte> acl;
    return makeAcl(ACL_REVISION_DS, {&bytes, 1}, acl) ? 0 : invalid;
#else
    return unsupported;
#endif
}

extern "C" std::uint32_t lyraOsWindowsAceMask(const void* value) {
    std::uint32_t mask;
    std::memcpy(&mask, lyraStringBytes(value) + 4, sizeof(mask));
    return mask;
}

extern "C" const AceResult* lyraOsWindowsAceTrustee(const void* value) {
#ifdef _WIN32
    auto sid = accessSid(managedText(value));
    if (!sid) return aceResult(invalid);
    std::string text;
    if (auto status = sidText(sid, text)) return aceResult(status);
    return aceResult(0, lyraStringFromBytes(text.data(), text.size()));
#else
    return aceResult(unsupported);
#endif
}

extern "C" std::int64_t lyraOsWindowsAceStatus(const AceResult* result) { return result->status; }
extern "C" const void* lyraOsWindowsAceBytes(const AceResult* result) { return result->value; }
extern "C" const void* lyraOsWindowsAceText(const AceResult* result) { return result->value; }

extern "C" const AclResult* lyraOsWindowsReadDacl(const void* value) {
#ifdef _WIN32
    auto path = nativeText(value);
    if (path.empty()) return aclResult({.status = invalid});
    PSECURITY_DESCRIPTOR descriptor{};
    DWORD status;
    {
        lyraRuntime::GcBlocking gc;
        FileHandle file{openFile(path, READ_CONTROL)};
        status = file.value == INVALID_HANDLE_VALUE ? GetLastError() :
            GetSecurityInfo(file.value, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, nullptr, nullptr, &descriptor);
    }
    LocalMemory memory{descriptor};
    if (status != ERROR_SUCCESS) return aclResult({.status = fileAclStatus(status)});
    PACL acl{};
    BOOL present{}, defaulted{};
    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision{};
    if (!GetSecurityDescriptorDacl(descriptor, &present, &acl, &defaulted) ||
        !GetSecurityDescriptorControl(descriptor, &control, &revision)) return aclResult({.status = GetLastError()});
    return snapshot(acl, present, control);
#else
    return aclResult({.status = unsupported});
#endif
}

extern "C" std::int64_t lyraOsWindowsDaclStatus(const AclResult* result) { return result->status; }
extern "C" std::int64_t lyraOsWindowsDaclKind(const AclResult* result) { return result->kind; }
extern "C" std::int64_t lyraOsWindowsDaclRevision(const AclResult* result) { return result->revision; }
extern "C" std::int64_t lyraOsWindowsDaclCount(const AclResult* result) { return result->count; }
extern "C" std::uint8_t lyraOsWindowsDaclProtected(const AclResult* result) { return result->protectedAcl; }
extern "C" const void* lyraOsWindowsDaclEntry(const AclResult* result, std::int64_t index) { return result->entries[index]; }

extern "C" const void** lyraOsWindowsAclEntries(std::int64_t count) { return lyraGcAllocRefs<const void*>(count); }

extern "C" void lyraOsWindowsAclEntryAt(const void** entries, std::int64_t index, const void* entry) {
    lyraRuntime::gcWrite(entries + index);
    entries[index] = entry;
}

extern "C" std::int64_t lyraOsWindowsApplyDacl(const void* value, const void* const* entries, std::int64_t count,
        std::int64_t revision, std::int64_t inheritance) {
#ifdef _WIN32
    auto path = nativeText(value);
    if (path.empty()) return invalid;
    std::vector<std::byte> storage;
    PACL acl{};
    if (revision != 0) {
        if (!makeAcl(revision, {entries, static_cast<std::size_t>(count)}, storage)) return invalid;
        acl = reinterpret_cast<PACL>(storage.data());
    }
    SECURITY_INFORMATION flags = DACL_SECURITY_INFORMATION;
    if (inheritance == 1) flags |= PROTECTED_DACL_SECURITY_INFORMATION;
    if (inheritance == 2) flags |= UNPROTECTED_DACL_SECURITY_INFORMATION;
    lyraRuntime::GcBlocking gc;
    // SE_FILE_OBJECT uses the existing descriptor when applying a DACL.
    FileHandle file{openFile(path, READ_CONTROL | WRITE_DAC)};
    if (file.value == INVALID_HANDLE_VALUE) return fileAclStatus(GetLastError());
    return fileAclStatus(SetSecurityInfo(file.value, SE_FILE_OBJECT, flags, nullptr, nullptr, acl, nullptr));
#else
    return unsupported;
#endif
}
