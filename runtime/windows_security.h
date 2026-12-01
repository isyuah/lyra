#pragma once

#ifdef _WIN32
#include <climits>
#include <string>
#include <string_view>
#include <windows.h>
#include <sddl.h>

namespace lyraRuntime::windowsSecurity {

struct LocalMemory {
    void* value{};
    ~LocalMemory() { if (value) LocalFree(value); }
};

inline std::wstring wide(std::string_view text) {
    if (text.empty() || text.size() > INT_MAX) return {};
    auto length = static_cast<int>(text.size());
    auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, nullptr, 0);
    if (!count) return {};
    std::wstring result(count, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, result.data(), count)) return {};
    return result;
}

inline std::string utf8(std::wstring_view text) {
    if (text.empty() || text.size() > INT_MAX) return {};
    auto length = static_cast<int>(text.size());
    auto count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, nullptr, 0, nullptr, nullptr);
    if (!count) return {};
    std::string result(count, '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length, result.data(), count, nullptr, nullptr)) return {};
    return result;
}

inline DWORD sidText(PSID sid, std::string& text) {
    LPWSTR native{};
    if (!ConvertSidToStringSidW(sid, &native)) return GetLastError();
    LocalMemory memory{native};
    text = utf8(native);
    return text.empty() ? ERROR_NO_UNICODE_TRANSLATION : ERROR_SUCCESS;
}

}
#endif
