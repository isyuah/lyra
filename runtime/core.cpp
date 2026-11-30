#include "managed.h"

#include <cinttypes>
#include <cstdio>
#include <cstdlib>

#if defined(_WIN32) && !defined(_MSC_VER)
extern "C" {
int _fltused = 0x9875;
}
#endif

extern "C" void lyraPrintInt(std::int64_t value) {
    lyraRuntime::GcBlocking blocked;
    std::printf("%" PRId64 "\n", value);
    std::fflush(stdout);
}

extern "C" void lyraPrintUInt(std::uint64_t value) {
    lyraRuntime::GcBlocking blocked;
    std::printf("%" PRIu64 "\n", value);
    std::fflush(stdout);
}

extern "C" void lyraPrintFloat32(float value) {
    lyraRuntime::GcBlocking blocked;
    std::printf("%.9g\n", static_cast<double>(value));
    std::fflush(stdout);
}

extern "C" void lyraPrintFloat64(double value) {
    lyraRuntime::GcBlocking blocked;
    std::printf("%.17g\n", value);
    std::fflush(stdout);
}

extern "C" int lyraExitCode(std::int64_t result) {
    if (result >= 0 && result <= 255) return static_cast<int>(result);
    std::fprintf(stderr, "Lyra: main returned %" PRId64 "; expected an exit code in 0..255\n", result);
    return EXIT_FAILURE;
}
