#include "paperclip/agent/coding_tasks.h"

#include <windows.h>

#include <fstream>

#include "json.hpp"
#include "paperclip/core/util.h"
#include "paperclip/platform/process.h"

namespace pc {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

bool same(const std::wstring& left, const std::wstring& right) {
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool inside(const fs::path& path, const fs::path& root) {
    auto it = path.begin();
    for (const auto& part : root) {
        if (it == path.end() || !same(it->native(), part.native())) return false;
        ++it;
    }
    return true;
}

bool plainLocal(const fs::path& path, bool directory) {
    const auto drive = path.root_path().native();
    if (!path.is_absolute() || drive.size() != 3 || drive[1] != L':' ||
        GetDriveTypeW(drive.c_str()) != DRIVE_FIXED) return false;
    auto current = path.root_path();
    const auto relative = path.relative_path();
    for (const auto& part : relative) {
        const auto& text = part.native();
        if (text.empty() || text == L"." || text == L".." || text.back() == L'.' ||
            text.back() == L' ' || text.find_first_of(L":\"*?<>|") != std::wstring::npos ||
            text.find(L'\0') != std::wstring::npos) return false;
        current /= part;
        const auto flags = GetFileAttributesW(current.c_str());
        if (flags == INVALID_FILE_ATTRIBUTES || (flags & FILE_ATTRIBUTE_REPARSE_POINT) ||
            (!(flags & FILE_ATTRIBUTE_DIRECTORY) && current != path)) return false;
    }
    const auto flags = GetFileAttributesW(path.c_str());
    return flags != INVALID_FILE_ATTRIBUTES && !(flags & FILE_ATTRIBUTE_REPARSE_POINT) &&
           !!(flags & FILE_ATTRIBUTE_DIRECTORY) == directory;
}

bool readCommand(const Json& entry, const fs::path& workspace, CodingTaskPreset& preset) {
    if (!entry.is_object() || entry.size() != 3 || !entry.contains("exe") || !entry["exe"].is_string() ||
        !entry.contains("argv") || !entry["argv"].is_array() || entry["argv"].size() > 48 ||
        !entry.contains("timeout_ms") || !entry["timeout_ms"].is_number_integer()) return false;
    const auto limit = entry["timeout_ms"].get<int64_t>();
    if (limit < 1 || limit > 300000) return false;
    preset.timeout = std::chrono::milliseconds(limit);
    const auto& executable = entry["exe"].get_ref<const std::string&>();
    if (executable.empty() || executable.size() > 2048 || executable.find('\0') != std::string::npos) return false;
    preset.exe = fs::u8path(executable).make_preferred();
    if (!plainLocal(preset.exe, false) || inside(preset.exe, workspace) || !same(preset.exe.extension().native(), L".exe"))
        return false;
    const auto name = toLower(preset.exe.filename().u8string());
    if (name == "cmd.exe" || name == "powershell.exe" || name == "pwsh.exe" || name == "bash.exe" ||
        name == "sh.exe" || name == "wsl.exe" || name == "mshta.exe" || name == "wscript.exe" || name == "cscript.exe")
        return false;
    size_t bytes = 0;
    for (const auto& value : entry["argv"]) {
        if (!value.is_string()) return false;
        const auto& arg = value.get_ref<const std::string&>();
        bytes += arg.size();
        if (bytes > 4096 || arg.find_first_of("\r\n") != std::string::npos || arg.find('\0') != std::string::npos)
            return false;
        preset.argv.push_back(arg);
    }
    return true;
}
}  // namespace

std::optional<CodingTasks> read_coding_tasks(const fs::path& file, const fs::path& workspace, std::string& error) {
    const auto refuse = [&](const char* why) -> std::optional<CodingTasks> { error = why; return std::nullopt; };
    try {
        const auto root = workspace.lexically_normal();
        if (!plainLocal(root, true) || !plainLocal(file, false) || inside(file, root))
            return refuse("Preset file must be a local file outside the workspace, without reparse points.");
        constexpr size_t cap = 16384;
        std::ifstream input(file, std::ios::binary);
        if (!input) return refuse("Cannot open the build/test preset.");
        std::string bytes(cap + 1, '\0');
        input.read(bytes.data(), bytes.size());
        bytes.resize(static_cast<size_t>(input.gcount()));
        if (input.bad() || bytes.size() > cap) return refuse("Preset exceeds the 16 KiB limit or could not be read.");
        const auto doc = Json::parse(bytes, nullptr, false);
        if (!doc.is_object() || !doc.contains("workspace") || !doc["workspace"].is_string())
            return refuse("Preset requires a workspace and a build or test command.");
        const auto configuredRoot = fs::u8path(doc["workspace"].get<std::string>()).make_preferred().lexically_normal();
        if (!same(configuredRoot.native(), root.native())) return refuse("Preset workspace does not match the active project.");
        CodingTasks tasks;
        tasks.workspace = root;
        for (auto it = doc.begin(); it != doc.end(); ++it) {
            if (it.key() == "workspace") continue;
            if (it.key() != "build" && it.key() != "test") return refuse("Unknown field in build/test preset.");
            CodingTaskPreset preset;
            if (!readCommand(it.value(), root, preset)) return refuse("Invalid executable, arguments or timeout in build/test preset.");
            (it.key() == "build" ? tasks.build : tasks.test) = std::move(preset);
        }
        if (!tasks.build && !tasks.test) return refuse("Preset contains no build or test command.");
        error.clear();
        return tasks;
    } catch (const std::exception&) {
        return refuse("Invalid build/test preset path or encoding.");
    }
}

std::optional<CodingTasks> load_coding_tasks(const fs::path& workspace, std::string& error) {
    wchar_t path[4096]{};
    const DWORD count = GetEnvironmentVariableW(L"PAPERCLIP_CODING_TASKS", path, std::size(path));
    if (!count || count >= std::size(path)) {
        error = "Build/test is disabled. Configure PAPERCLIP_CODING_TASKS before starting Paperclip.";
        return std::nullopt;
    }
    return read_coding_tasks(fs::path(path).make_preferred(), workspace, error);
}

CodingTaskResult run_coding_task(const fs::path& workspace, CodingTaskKind task, const CodingTaskApproval& approve,
                                 const std::function<bool()>& cancelled) {
    CodingTaskResult result;
    const auto tasks = load_coding_tasks(workspace, result.error);
    if (!tasks) return result;
    const auto& selected = task == CodingTaskKind::build ? tasks->build : tasks->test;
    if (!selected) { result.error = "No preset for this operation."; return result; }
    if (!approve || !approve(tasks->workspace, *selected)) {
        result.approval_denied = true;
        result.error = "Build/test was not approved.";
        return result;
    }
    if (!plainLocal(tasks->workspace, true) || !plainLocal(selected->exe, false)) {
        result.error = "Executable or workspace is no longer available.";
        return result;
    }
    std::vector<std::wstring> argv;
    for (const auto& arg : selected->argv) argv.push_back(utf8ToWide(arg));
    const auto ran = platform::runExecutable(selected->exe.native(), argv, tasks->workspace.native(),
        static_cast<int>(selected->timeout.count()), kCodingTaskOutputLimit / 2, cancelled);
    result.started = ran.launched;
    result.cancelled = ran.cancelled;
    result.timed_out = ran.timedOut;
    result.exit_code = ran.exitCode;
    result.error = ran.error;
    result.output = ran.stdoutText;
    if (!ran.stderrText.empty()) result.output += "\nSTDERR:\n" + ran.stderrText;
    result.output_truncated = ran.stdoutText.size() >= kCodingTaskOutputLimit / 2 ||
        ran.stderrText.size() >= kCodingTaskOutputLimit / 2 || result.output.size() > kCodingTaskOutputLimit;
    result.output = utf8Truncate(result.output, kCodingTaskOutputLimit);
    return result;
}
}  // namespace pc
