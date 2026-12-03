#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace lyraRuntime::decimal {

struct Literal { std::string_view mantissa; std::int64_t scale; };

std::optional<Literal> splitLiteral(std::string_view input);
std::string coefficient(std::string_view mantissa, bool allowPoint);

}
