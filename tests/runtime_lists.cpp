#include "lists.h"
#include "managed.h"

#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {

void check(bool value, const char* message) {
    if (!value) { std::fprintf(stderr, "lists: %s\n", message); std::exit(EXIT_FAILURE); }
}

int load(const LyraList* list, int index) {
    int item;
    const LyraException* error;
    lyraListGet(list, index, &item, nullptr, &error);
    check(!error, "valid list index failed");
    return item;
}

}

int main() {
    auto* first = lyraListCreate(lyraGcTypeLayout<int>(), 0);
    auto* second = lyraListCreate(lyraGcTypeLayout<int>(), 0);
    lyraRuntime::GcNativeRoots roots(first, second);
    const int original = 5, replaced = 9;
    lyraListAdd(first, &original);
    lyraListExtend(second, first);
    const LyraException* error;
    lyraListSet(first, 0, 0, sizeof(replaced), &replaced, nullptr, &error);
    check(!error, "valid list assignment failed");
    check(load(second, 0) == 5, "spreading aliased a replaceable source slot");
    lyraListExtend(second, second);
    check(lyraListSize(second) == 2 && load(second, 1) == 5, "self append failed");
    std::thread workers[4];
    for (auto& worker : workers) worker = std::thread([first] {
        auto registration = lyraGcEnterWorker();
        for (int index = 0; index < 64; ++index) lyraListAdd(first, &index);
        lyraGcLeaveWorker(registration);
    });
    for (auto& worker : workers) worker.join();
    lyraGcCollect();
    check(lyraListSize(first) == 257, "concurrent additions lost slots");
    int total = 0;
    for (int index = 0; index < 257; ++index) total += load(first, index);
    check(total == 9 + 4 * 63 * 64 / 2, "GC lost a list element");
}
