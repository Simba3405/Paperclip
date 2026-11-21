#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace pc {

struct HistoryRecord {
    int64_t id = 0;
    std::string role;
    std::string text;
};

struct RunCheckpoint {
    int64_t id = 0;
    std::string goal;
    std::string state;
    int step = 0;
    std::string tool;
};

// One database per session. Stores text only; never opens a session implicitly.
class HistoryArchive {
public:
    HistoryArchive();
    ~HistoryArchive();
    HistoryArchive(const HistoryArchive&) = delete;
    HistoryArchive& operator=(const HistoryArchive&) = delete;

    bool open(const std::filesystem::path& path);
    bool append(const std::vector<HistoryRecord>& records);
    bool read(int64_t id, HistoryRecord& record);
    int64_t beginRun(const std::string& goal);
    bool updateRun(int64_t id, const std::string& state, int step, const std::string& tool);
    // Opens the existing database read-only. Never starts a model or a run.
    static bool inspectRun(const std::filesystem::path& path, int64_t id,
                           RunCheckpoint& checkpoint, std::string& error);
    // Literal substring search (at least three Unicode characters for the index).
    // Results are bounded previews; read(id) retrieves the original record.
    std::vector<HistoryRecord> search(const std::string& literal, int limit = 5);
    const std::string& error() const { return error_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string error_;
};

}  // namespace pc
