#pragma once

#include <algorithm>
#include <array>
#include <string_view>

namespace lyraRuntime::http {

inline bool trailerAllowed(std::string_view field) {
    constexpr std::array forbidden{
        "authorization", "cache-control", "connection", "content-encoding", "content-length", "content-location", "content-range",
        "content-type", "cookie", "expect", "expires", "host", "if-match", "if-modified-since", "if-none-match", "if-range",
        "if-unmodified-since", "keep-alive", "location", "proxy-authenticate", "proxy-authorization", "proxy-connection", "range",
        "set-cookie", "te", "trailer", "transfer-encoding", "upgrade", "www-authenticate",
    };
    const auto equal = [](char left, char right) { return (left >= 'A' && left <= 'Z' ? left + ('a' - 'A') : left) == right; };
    return std::ranges::none_of(forbidden, [&](std::string_view name) { return std::ranges::equal(field, name, equal); });
}

}
