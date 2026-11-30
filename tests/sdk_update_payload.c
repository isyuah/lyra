#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <wchar.h>
#else
#include <unistd.h>
#endif

int main(int argc, char** argv) {
    if (argc != 2 || strcmp(argv[1], "--version") != 0) return 2;
#ifdef _WIN32
    if (GetEnvironmentVariableW(L"LYRA_TEST_UPDATE_FAIL_AFTER_MOVE", NULL, 0)) {
        wchar_t path[32768];
        DWORD length = GetModuleFileNameW(NULL, path, sizeof(path) / sizeof(*path));
        if (!length || length == sizeof(path) / sizeof(*path) || !wcsstr(path, L".lyra-stage-")) return 3;
    }
    char version[193];
    DWORD length = GetEnvironmentVariableA("LYRA_TEST_UPDATE_VERSION", version, sizeof(version));
    if (!length || length >= sizeof(version)) return 2;
#else
    if (getenv("LYRA_TEST_UPDATE_FAIL_AFTER_MOVE")) {
        char path[4096];
        ssize_t length = readlink("/proc/self/exe", path, sizeof(path) - 1);
        if (length < 0) return 3;
        path[length] = '\0';
        if (!strstr(path, ".lyra-install.")) return 3;
    }
    const char* version = getenv("LYRA_TEST_UPDATE_VERSION");
    if (!version) return 2;
#endif
    printf("lyra %s\n", version);
    return 0;
}
