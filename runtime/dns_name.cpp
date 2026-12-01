#include "strings.h"

#include <algorithm>
#include <idna.h>
#include <string>
#include <string_view>

namespace {

template<class Visit>
bool forLabels(std::string_view domain, Visit visit) {
    if (domain.ends_with('.')) domain.remove_suffix(1);
    for (;;) {
        const auto dot = domain.find('.');
        if (!visit(domain.substr(0, dot))) return false;
        if (dot == domain.npos) return true;
        domain.remove_prefix(dot + 1);
    }
}

bool validAscii(std::string_view name, bool service) {
    if (service && name == ".") return true;
    if (name.size() > 253 + static_cast<std::size_t>(name.ends_with('.'))) return false;
    return forLabels(name, [=](std::string_view label) {
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
        if (label.size() >= 4 && label[2] == '-' && label[3] == '-' && !label.starts_with("xn--")) return false;
        return std::ranges::all_of(label, [=](char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || (service && ch == '_');
        });
    });
}

bool canonical(std::string_view input, std::string& ascii, std::string& unicode, bool service) {
    if (input.empty() || input.size() > ada::idna::max_domain_input_bytes ||
        !ada::idna::to_ascii(input, ascii) || !validAscii(ascii, service)) return false;
    if (forLabels(ascii, [](std::string_view label) { return !label.starts_with("xn--"); })) {
        unicode = ascii;
        return true;
    }
    if (!ada::idna::to_unicode(ascii, unicode)) return false;
    // Ada's URL-oriented ASCII fast path leaves invalid ACE labels untouched.
    if (!forLabels(unicode, [](std::string_view label) { return !label.starts_with("xn--"); })) return false;
    std::string roundTrip;
    return ada::idna::to_ascii(unicode, roundTrip) && roundTrip == ascii;
}

const void* convert(const void* source, bool service, bool display) {
    const std::string_view input{lyraStringBytes(source), lyraStringLength(source)};
    std::string ascii, unicode;
    if (!canonical(input, ascii, unicode, service)) return lyraStringFromBytes(nullptr, 0);
    const auto& converted = display ? unicode : ascii;
    return lyraStringFromBytes(converted.data(), converted.size());
}

}

extern "C" const void* lyraDomainToAscii(const void* source, uint8_t service) { return convert(source, service, false); }
extern "C" const void* lyraDomainToUnicode(const void* source) { return convert(source, false, true); }
