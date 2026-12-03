#include "text_io.h"
#include "managed.h"
#include "strings.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <uv.h>
#include <vector>

#ifdef _WIN32
#include <cstdlib>
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#endif

LyraIoText* lyraIoDecode(const char* data, std::size_t size, int status);

namespace {
#ifdef _WIN32
using ArgumentChar = wchar_t;
#else
using ArgumentChar = char;
#endif
int argumentCount;
ArgumentChar** arguments;

struct Environment {
    uv_env_item_t* items;
    int count;
    int status;
};

struct SystemName {
    const void* bytes;
    int64_t status;
};

const SystemName* named(const void* bytes, int64_t status) {
    lyraRuntime::GcNativeRoots roots(bytes);
    auto* result = lyraGcAllocTyped<SystemName, offsetof(SystemName, bytes)>();
    *result = {bytes, status};
    return result;
}

struct CoverageLine {
    const char* path;
    uint64_t pathSize;
    uint64_t line;
    uint8_t* hit;
};
}

void lyraIoSetArgs(int argc, ArgumentChar** argv) {
    argumentCount = argc;
    arguments = argv;
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
#endif
}

int64_t lyraIoArgCount() {
    return argumentCount - 1;
}

LyraIoText* lyraIoArgument(int64_t index) {
    if (index < 0 || index >= lyraIoArgCount()) return lyraIoDecode(nullptr, 0, ERANGE);
    auto value = arguments[index + 1];
#ifdef _WIN32
    auto length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, nullptr, 0, nullptr, nullptr);
    if (!length) return lyraIoDecode(nullptr, 0, EILSEQ);
    auto bytes = static_cast<char*>(std::malloc(length));
    if (!bytes) std::abort();
    auto converted = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, bytes, length, nullptr, nullptr);
    auto result = lyraIoDecode(bytes, converted ? converted - 1 : 0, converted ? 0 : EILSEQ);
    std::free(bytes);
    return result;
#else
    return lyraIoDecode(value, std::strlen(value), 0);
#endif
}

extern "C" const ArgumentChar* lyraCoverageOutput(int argc, const ArgumentChar* const* argv) {
#ifdef _WIN32
    constexpr auto option = L"--lyra-test-coverage-output";
#else
    constexpr auto option = "--lyra-test-coverage-output";
#endif
    return argc >= 3 && std::basic_string_view<ArgumentChar>(argv[argc - 2]) == option ? argv[argc - 1] : nullptr;
}

extern "C" const ArgumentChar* lyraTestSnapshotDirectory(int argc, const ArgumentChar* const* argv) {
#ifdef _WIN32
    constexpr auto option = L"--lyra-test-task-snapshot";
#else
    constexpr auto option = "--lyra-test-task-snapshot";
#endif
    return argc >= 3 && std::basic_string_view<ArgumentChar>(argv[argc - 2]) == option ? argv[argc - 1] : nullptr;
}

extern "C" int lyraCoverageWrite(const ArgumentChar* path, const CoverageLine* lines, uint64_t count) {
    if (!path) return 0;
#ifdef _WIN32
    auto* output = _wfopen(path, L"wb");
#else
    auto* output = std::fopen(path, "wb");
#endif
    if (!output) return 1;
    auto write = [&](const void* data, size_t size) { return std::fwrite(data, 1, size, output) == size; };
    bool written = write(&count, sizeof(count));
    for (uint64_t index = 0; written && index < count; ++index) {
        const auto& line = lines[index];
        auto bit = std::atomic_ref(*line.hit).load(std::memory_order_relaxed);
        written = write(&line.pathSize, sizeof(line.pathSize)) && write(line.path, line.pathSize) &&
            write(&line.line, sizeof(line.line)) && write(&bit, sizeof(bit));
    }
    return std::fclose(output) != 0 || !written;
}

extern "C" LyraIoText* lyraOsEnv(const void* key) {
    std::string name(lyraStringBytes(key), lyraStringLength(key));
    if (name.empty() || name.find_first_of("=\0", 0, 2) != name.npos) return lyraIoDecode(nullptr, 0, -4);
    char initial[256];
    std::size_t size = sizeof(initial);
    auto status = uv_os_getenv(name.c_str(), initial, &size);
    if (!status) return lyraIoDecode(initial, size, 0);
    std::vector<char> buffer;
    while (status == UV_ENOBUFS) {
        buffer.resize(size);
        status = uv_os_getenv(name.c_str(), buffer.data(), &size);
    }
    if (!status) return lyraIoDecode(buffer.data(), size, 0);
    return lyraIoDecode(nullptr, 0, status == UV_ENOENT ? -1 : status == UV_EINVAL ? -4 : -status);
}

extern "C" Environment* lyraOsEnvironment() {
    auto* snapshot = static_cast<Environment*>(lyraGcAllocAtomic(sizeof(Environment)));
    *snapshot = {nullptr, 0, 0};
    snapshot->status = -uv_os_environ(&snapshot->items, &snapshot->count);
    return snapshot;
}

extern "C" std::int64_t lyraOsEnvironmentStatus(const Environment* snapshot) { return snapshot->status; }
extern "C" std::int64_t lyraOsEnvironmentCount(const Environment* snapshot) { return snapshot->count; }

extern "C" LyraIoText* lyraOsEnvironmentItem(const Environment* snapshot, std::int64_t index, std::uint8_t name) {
    const auto* value = name ? snapshot->items[index].name : snapshot->items[index].value;
    return lyraIoDecode(value, std::strlen(value), 0);
}

extern "C" void lyraOsEnvironmentClose(Environment* snapshot) {
    if (snapshot->items) uv_os_free_environ(snapshot->items, snapshot->count);
    snapshot->items = nullptr;
}

extern "C" const SystemName* lyraOsSystemName(int64_t kind) {
    using Query = int (*)(char*, std::size_t*);
    constexpr Query queries[] = {uv_exepath, uv_os_homedir, uv_os_tmpdir, uv_os_gethostname};
    auto query = queries[kind];
    std::vector<char> buffer(256);
    while (true) {
        auto size = buffer.size();
        const auto status = query(buffer.data(), &size);
        if (status != UV_ENOBUFS && status != 0) return named(nullptr, -status);
        // Some platforms report a full buffer as a successful, truncated exepath.
        if (status == 0 && size < buffer.size() - 1) return named(lyraStringFromBytes(buffer.data(), size), 0);
        buffer.resize(std::max(size, buffer.size() * 2));
    }
}

extern "C" int64_t lyraOsSystemNameStatus(const SystemName* name) { return name->status; }
extern "C" const void* lyraOsSystemNameBytes(const SystemName* name) { return name->bytes; }
extern "C" int64_t lyraOsProcessId(uint8_t parent) { return parent ? uv_os_getppid() : uv_os_getpid(); }

extern "C" uint8_t lyraIoIsTerminal(int64_t stream) {
    auto* file = stream == 0 ? stdin : stream == 1 ? stdout : stderr;
#ifdef _WIN32
    return uv_guess_handle(_fileno(file)) == UV_TTY;
#else
    return uv_guess_handle(fileno(file)) == UV_TTY;
#endif
}

extern "C" uint8_t lyraOsWindows() {
#ifdef _WIN32
    return 1;
#else
    return 0;
#endif
}
