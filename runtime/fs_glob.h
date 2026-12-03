#pragma once

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <vector>

#include <lyra/utf8.hpp>

namespace lyraRuntime::fs {

inline uint32_t globSymbol(std::string_view& text) {
    const auto first = static_cast<unsigned char>(text.front());
    const auto width = lyra::utf8::sequenceWidth(first);
    if (first < 0x80 || (text.size() >= width && lyra::utf8::valid(text.data(), width))) {
        const auto symbol = lyra::utf8::decode(text.data(), width);
        text.remove_prefix(width);
        return symbol;
    }
    text.remove_prefix(1);
    return 0x110000 + first;
}

class GlobPattern {
    struct Range { uint32_t first, last; };
    struct Atom {
        enum Kind { Literal, Any, Star, Set } kind;
        uint32_t literal{};
        bool negated{};
        std::vector<Range> members;

        bool matches(uint32_t symbol) const {
            if (kind == Any) return true;
            if (kind == Literal) return symbol == literal;
            return negated != std::ranges::any_of(members, [&](const Range& range) {
                return range.first <= symbol && symbol <= range.last;
            });
        }
    };

    static bool take(std::string_view& text, char expected) {
        if (!text.starts_with(expected)) return false;
        text.remove_prefix(1);
        return true;
    }

    static bool literal(std::string_view& text, uint32_t& symbol) {
        take(text, '\\');
        if (text.empty()) return false;
        symbol = globSymbol(text);
        return true;
    }

    static bool parseSet(std::string_view& text, Atom& atom) {
        atom.negated = take(text, '!');
        while (!text.empty() && !text.starts_with(']')) {
            uint32_t first, last;
            if (!literal(text, first)) return false;
            last = first;
            if (text.starts_with('-') && text.size() > 1 && text[1] != ']') {
                text.remove_prefix(1);
                if (!literal(text, last) || first > last) return false;
            }
            atom.members.push_back({first, last});
        }
        return !atom.members.empty() && take(text, ']');
    }

    struct Segment {
        bool recursive{};
        std::vector<Atom> atoms;

        bool matches(std::string_view name, bool includeHidden) const {
            if (!includeHidden && name.starts_with('.') &&
                (atoms.front().kind != Atom::Literal || atoms.front().literal != '.')) return false;
            const auto none = std::string_view::npos;
            auto index = size_t{}, star = none;
            std::string_view afterStar;
            while (!name.empty()) {
                if (index < atoms.size() && atoms[index].kind == Atom::Star) {
                    star = index++;
                    afterStar = name;
                    continue;
                }
                auto tail = name;
                const auto symbol = globSymbol(tail);
                if (index < atoms.size() && atoms[index].matches(symbol)) {
                    ++index;
                    name = tail;
                } else if (star != none && !afterStar.empty()) {
                    globSymbol(afterStar);
                    name = afterStar;
                    index = star + 1;
                } else return false;
            }
            return std::ranges::all_of(atoms.begin() + index, atoms.end(), [](const Atom& atom) { return atom.kind == Atom::Star; });
        }
    };

    std::vector<Segment> segments;
    bool includeHidden;

    void append(std::vector<size_t>& states, size_t index) const {
        while (true) {
            if (states.empty() || index > states.back()) states.push_back(index);
            if (index == segments.size() || !segments[index].recursive) return;
            ++index;
        }
    }

public:
    explicit GlobPattern(bool includeHidden) : includeHidden(includeHidden) {}

    bool parse(std::string_view pattern) {
        if (pattern.find('\0') != pattern.npos) return false;
        while (true) {
            const auto separator = pattern.find('/');
            auto part = pattern.substr(0, separator);
            if (part.empty() || part == "." || part == "..") return false;
            if (part == "**") {
                if (segments.empty() || !segments.back().recursive) segments.push_back({.recursive = true});
            } else {
                auto& segment = segments.emplace_back();
                while (!part.empty()) {
                    if (take(part, '*')) {
                        if (segment.atoms.empty() || segment.atoms.back().kind != Atom::Star)
                            segment.atoms.push_back({Atom::Star});
                    } else if (take(part, '?')) segment.atoms.push_back({Atom::Any});
                    else if (take(part, '[')) {
                        if (!parseSet(part, segment.atoms.emplace_back(Atom::Set))) return false;
                    } else if (!literal(part, segment.atoms.emplace_back(Atom::Literal).literal)) return false;
                }
            }
            if (separator == pattern.npos) return true;
            pattern.remove_prefix(separator + 1);
        }
    }

    std::vector<size_t> start() const {
        std::vector<size_t> states;
        append(states, 0);
        return states;
    }

    // Keep the sorted set of reachable pattern positions for each path prefix.
    bool advance(const std::vector<size_t>& states, std::string_view name, std::vector<size_t>& next) const {
        next.clear();
        for (const auto index : states) {
            if (index == segments.size()) break;
            const auto& segment = segments[index];
            if (segment.recursive) {
                if (includeHidden || !name.starts_with('.')) append(next, index);
            } else if (segment.matches(name, includeHidden)) append(next, index + 1);
        }
        const bool matched = !next.empty() && next.back() == segments.size();
        if (matched) next.pop_back();
        return matched;
    }
};

}
