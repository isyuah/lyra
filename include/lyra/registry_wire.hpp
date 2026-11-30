#pragma once

#include <array>
#include <cstdint>
#include <istream>
#include <ostream>
#include <string>
#include <string_view>

namespace lyra::registry_wire {

inline constexpr std::size_t maxBodyBytes = 64 * 1024 * 1024;
inline constexpr std::size_t maxFieldBytes = 16 * 1024;

inline bool readNumber(std::istream& input, std::uint32_t& value) {
    std::array<unsigned char, 4> bytes;
    if (!input.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) return false;
    value = 0;
    for (auto byte : bytes) value = (value << 8) | byte;
    return true;
}

inline void writeNumber(std::ostream& output, std::uint32_t value) {
    std::array<char, 4> bytes;
    for (auto& byte : bytes) {
        byte = static_cast<char>((value >> 24) & 255);
        value <<= 8;
    }
    output.write(bytes.data(), bytes.size());
}

inline bool readField(std::istream& input, std::string& field, std::size_t maximum = maxFieldBytes) {
    std::uint32_t size;
    if (!readNumber(input, size) || size > maximum) return false;
    field.resize(size);
    return static_cast<bool>(input.read(field.data(), size));
}

inline void writeField(std::ostream& output, std::string_view field) {
    writeNumber(output, static_cast<std::uint32_t>(field.size()));
    output.write(field.data(), field.size());
}

}
