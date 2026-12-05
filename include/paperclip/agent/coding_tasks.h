#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pc {

enum class CodingTaskKind { build, test };

struct CodingTaskPreset {
    std::filesystem::path exe;
    std::vector<std::string> argv;
    std::chrono::milliseconds timeout;
};

struct CodingTasks {
    std::filesystem::path workspace;
    std::optional<CodingTaskPreset> build;
    std::optional<CodingTaskPreset> test;
};

struct CodingTaskResult {
    bool started = false;
    bool cancelled = false;
    bool timed_out = false;
    bool output_truncated = false;
    bool approval_denied = false;
    int exit_code = -1;
    std::string output;  // Untrusted merged stdout/stderr, converted to UTF-8.
    std::string error;
};

inline constexpr std::size_t kCodingTaskOutputLimit = 64 * 1024;

// Validate an operator-owned JSON file outside the pinned, canonical workspace.
// Schema: {"workspace":"...", "build":{"exe":"...", "argv":[], "timeout_ms":60000},
//                             "test":{"exe":"...", "argv":[], "timeout_ms":60000}}
// At least one task is required. Timeout: 1..300000 ms. Paths must be local and
// absolute; task executables must be .exe files outside the workspace.
std::optional<CodingTasks> read_coding_tasks(const std::filesystem::path& preset_file,
                                            const std::filesystem::path& workspace,
                                            std::string& error);

// Read the path from PAPERCLIP_CODING_TASKS; never discover a project preset.
std::optional<CodingTasks> load_coding_tasks(const std::filesystem::path& workspace,
                                            std::string& error);

// Ask for approval of the exact in-memory preset before launching it. The runner
// and project code have the host user's privileges; this is not a sandbox.
using CodingTaskApproval = std::function<bool(const std::filesystem::path&, const CodingTaskPreset&)>;
CodingTaskResult run_coding_task(const std::filesystem::path& workspace, CodingTaskKind task,
                                 const CodingTaskApproval& approve,
                                 const std::function<bool()>& cancelled = {});

}  // namespace pc
