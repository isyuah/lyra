#pragma once

#include "tasks.h"
#include <vector>

namespace lyraRuntime {

struct TaskSnapshotEntry {
    size_t id, owner, target;
    const char *state, *reason;
    LyraTaskSite created, suspended;
    bool cancelled;
};

struct TaskSnapshot {
    std::vector<TaskSnapshotEntry> entries;
    bool busy{}, truncated{};
};

TaskSnapshot captureTasks(const LyraTask *root);

}
