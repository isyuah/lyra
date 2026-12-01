#include <bit>
#include <cstdint>

extern "C" int64_t lyraMathPopulationCount(uint64_t value) { return std::popcount(value); }
extern "C" int64_t lyraMathLeadingZeros(uint64_t value) { return std::countl_zero(value); }
extern "C" int64_t lyraMathTrailingZeros(uint64_t value) { return std::countr_zero(value); }
extern "C" uint64_t lyraMathRotateLeft(uint64_t value, int64_t count) { return std::rotl(value, static_cast<int>(count % 64)); }
extern "C" uint64_t lyraMathRotateRight(uint64_t value, int64_t count) { return std::rotr(value, static_cast<int>(count % 64)); }
extern "C" uint64_t lyraMathReverseBytes(uint64_t value) { return __builtin_bswap64(value); }
