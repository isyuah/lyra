#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lyra {

struct SemVer {
    std::uint64_t major{}, minor{}, patch{};
    std::vector<std::string> pre;
    std::string text;

    static bool digit(char ch) { return ch >= '0' && ch <= '9'; }

    std::strong_ordering compare(const SemVer& other) const {
        if (auto order = major <=> other.major; order != 0) return order;
        if (auto order = minor <=> other.minor; order != 0) return order;
        if (auto order = patch <=> other.patch; order != 0) return order;
        if (pre.empty() != other.pre.empty()) return pre.empty() <=> other.pre.empty();
        for (std::size_t index = 0; index < std::min(pre.size(), other.pre.size()); ++index) {
            const auto& left = pre[index];
            const auto& right = other.pre[index];
            bool leftNumeric = std::ranges::all_of(left, digit), rightNumeric = std::ranges::all_of(right, digit);
            if (leftNumeric != rightNumeric) return rightNumeric <=> leftNumeric;
            if (leftNumeric && left.size() != right.size()) return left.size() <=> right.size();
            if (left != right) return left <=> right;
        }
        return pre.size() <=> other.pre.size();
    }
};

inline std::optional<SemVer> parseSemVer(std::string_view text) {
    if (text.empty() || text.size() > 192) return {};
    auto dash = text.find('-');
    auto core = text.substr(0, dash);
    SemVer version;
    std::array numbers{&version.major, &version.minor, &version.patch};
    for (std::size_t index = 0; index < numbers.size(); ++index) {
        auto dot = core.find('.');
        if ((dot == core.npos) != (index == numbers.size() - 1)) return {};
        auto number = core.substr(0, dot);
        if (number.empty() || (number.size() > 1 && number.front() == '0')) return {};
        auto end = number.data() + number.size();
        auto parsed = std::from_chars(number.data(), end, *numbers[index]);
        if (parsed.ec != std::errc{} || parsed.ptr != end) return {};
        if (dot != core.npos) core.remove_prefix(dot + 1);
    }
    if (dash != text.npos) {
        auto prerelease = text.substr(dash + 1);
        for (;;) {
            auto dot = prerelease.find('.');
            auto identifier = prerelease.substr(0, dot);
            if (identifier.empty() || !std::ranges::all_of(identifier, [](char ch) {
                return SemVer::digit(ch) || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '-';
            })) return {};
            if (identifier.size() > 1 && identifier.front() == '0' && std::ranges::all_of(identifier, SemVer::digit)) return {};
            version.pre.emplace_back(identifier);
            if (dot == prerelease.npos) break;
            prerelease.remove_prefix(dot + 1);
        }
    }
    version.text = text;
    return version;
}

}
