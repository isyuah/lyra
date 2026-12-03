#include "task_snapshot.h"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <jansson.h>
#include <memory>
#include <mutex>
#include <thread>

namespace {

namespace fs = std::filesystem;

void addSite(json_t *entry, const char *key, LyraTaskSite site) {
    if (!site.file) return;
    auto *where = json_object();
    json_object_set_new(where, "file", json_string(site.file));
    json_object_set_new(where, "line", json_integer(site.line));
    json_object_set_new(where, "column", json_integer(site.column));
    json_object_set_new(entry, key, where);
}

void publish(const fs::path& directory, const lyraRuntime::TaskSnapshot& snapshot) {
    std::unique_ptr<json_t, decltype(&json_decref)> report(json_object(), json_decref);
    json_object_set_new(report.get(), "status", json_string(snapshot.busy ? "scheduler-busy" : "captured"));
    json_object_set_new(report.get(), "truncated", json_boolean(snapshot.truncated));
    auto *tasks = json_array();
    json_object_set_new(report.get(), "tasks", tasks);
    for (const auto& task : snapshot.entries) {
        auto *entry = json_object();
        json_array_append_new(tasks, entry);
        json_object_set_new(entry, "id", json_integer(task.id));
        json_object_set_new(entry, "state", json_string(task.state));
        json_object_set_new(entry, "cancellationRequested", json_boolean(task.cancelled));
        if (task.reason) json_object_set_new(entry, "wait", json_string(task.reason));
        if (task.owner) json_object_set_new(entry, "owner", json_integer(task.owner));
        if (task.target) json_object_set_new(entry, "target", json_integer(task.target));
        addSite(entry, "created", task.created);
        addSite(entry, "suspended", task.suspended);
    }
    auto temporary = directory / "task-snapshot.pending";
    std::ofstream stream(temporary, std::ios::binary);
    if (!stream) return;
    auto write = [](const char *bytes, size_t size, void *state) {
        auto& stream = *static_cast<std::ofstream *>(state);
        return stream.write(bytes, size) ? 0 : -1;
    };
    auto status = json_dump_callback(report.get(), write, &stream, JSON_COMPACT);
    stream.close();
    std::error_code error;
    if (!status && stream) fs::rename(temporary, directory / "task-snapshot.json", error);
}

}

int lyraTaskRunRootWithSnapshot(LyraTask *task, const void *cycleErrorType, const void *directory) {
    if (!directory) return lyraTaskRunRoot(task, cycleErrorType);
    const fs::path path(static_cast<const fs::path::value_type *>(directory));
    const auto request = path / "task-snapshot.request";
    lyraRuntime::GcNativeRoots roots(task);
    std::mutex mutex;
    std::condition_variable changed;
    bool stopped = false;
    std::thread watcher([&] {
        const auto interval = std::chrono::milliseconds(20);
        const auto wait = [&] {
            std::unique_lock lock(mutex);
            return changed.wait_for(lock, interval, [&] { return stopped; });
        };
        while (!wait()) {
            std::error_code error;
            if (!fs::exists(request, error)) continue;
            auto snapshot = lyraRuntime::captureTasks(task);
            for (unsigned attempt = 0; snapshot.busy && attempt < 4 && !wait(); ++attempt)
                snapshot = lyraRuntime::captureTasks(task);
            publish(path, snapshot);
            return;
        }
    });
    auto status = lyraTaskRunRoot(task, cycleErrorType);
    {
        std::lock_guard lock(mutex);
        stopped = true;
    }
    changed.notify_one();
    lyraRuntime::GcBlocking gc;
    watcher.join();
    return status;
}
