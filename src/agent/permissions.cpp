// paperclip/src/agent/permissions.cpp
// Four-level permission model; see include/paperclip/agent/permissions.h.
#include "paperclip/agent/permissions.h"

#include <windows.h>

#include <algorithm>
#include <filesystem>
#include <set>
#include <string>

#include "paperclip/core/util.h"

namespace pc {
namespace {

std::wstring dosPath(std::wstring path) {
    if (path.compare(0, 8, L"\\\\?\\UNC\\") == 0) path.replace(0, 8, L"\\\\");
    else if (path.compare(0, 4, L"\\\\?\\") == 0) path.erase(0, 4);
    std::replace(path.begin(), path.end(), L'/', L'\\');
    while (path.size() > 3 && path.back() == L'\\') path.pop_back();
    return path;
}

std::wstring absoluteWidePath(const std::string& p, const std::wstring& base = {}) {
    std::wstring wide = dosPath(utf8ToWide(trim(p)));
    if (wide.empty()) return {};
    const bool driveAbsolute = wide.size() >= 3 && wide[1] == L':' && wide[2] == L'\\';
    const bool uncAbsolute = wide.size() >= 2 && wide[0] == L'\\' && wide[1] == L'\\';
    // A relative path is resolved against `base` when one is given, because that is the
    // directory the caller means; only the fallback below uses the process cwd.
    if (!driveAbsolute && !uncAbsolute && !base.empty())
        wide = base.back() == L'\\' ? base + wide : base + L'\\' + wide;
    // Normalise before any prefix comparison: "ws\..\elsewhere" is textually under "ws"
    // but structurally outside it, so a raw string test would let the run escape.
    wchar_t full[32768];
    const DWORD n = GetFullPathNameW(wide.c_str(), 32768, full, nullptr);
    if (n > 0 && n < 32768) wide = dosPath(std::wstring(full, n));
    const bool driveFull = wide.size() >= 3 && wide[1] == L':' && wide[2] == L'\\';
    const bool uncFull = wide.size() >= 2 && wide[0] == L'\\' && wide[1] == L'\\';
    if (driveFull || uncFull) return wide;
    wchar_t cwd[32768];
    const DWORD len = GetCurrentDirectoryW(32768, cwd);
    if (len == 0 || len >= 32768) return wide;
    std::wstring cwdBase = dosPath(std::wstring(cwd, len));
    if (cwdBase.empty()) return wide;
    if (cwdBase.back() != L'\\') cwdBase += L'\\';
    return cwdBase + wide;
}

bool sameOrParentPrefix(const std::wstring& candidate, const std::wstring& root) {
    if (root.empty()) return false;
    if (CompareStringOrdinal(candidate.c_str(), static_cast<int>(candidate.size()),
                             root.c_str(), static_cast<int>(root.size()), TRUE) == CSTR_EQUAL)
        return true;
    if (candidate.size() <= root.size()) return false;
    // A root that already ends in a separator (a drive root such as "D:\") contains every
    // longer path on that drive; otherwise the next character must be a separator, because
    // "D:\ws" is a prefix of "D:\ws2" textually but not structurally.
    if (root.back() != L'\\' && candidate[root.size()] != L'\\') return false;
    return CompareStringOrdinal(candidate.c_str(), static_cast<int>(root.size()),
                                root.c_str(), static_cast<int>(root.size()), TRUE) == CSTR_EQUAL;
}

std::string shellWord(const std::string& target) {
    const std::string t = trim(target);
    return t.empty() ? std::string() : utf8Truncate(t, 120);
}

}  // namespace

std::string permissionModeName(PermissionMode mode) {
    switch (mode) {
        case PermissionMode::ReadOnly: return "read-only";
        case PermissionMode::Workspace: return "workspace";
        case PermissionMode::Full: return "full";
        case PermissionMode::AutoReview: return "auto";
    }
    return "auto";
}

bool parsePermissionMode(const std::string& text, PermissionMode* out) {
    const std::string t = toLower(trim(text));
    PermissionMode mode = PermissionMode::AutoReview;
    if (t == "read-only" || t == "readonly" || t == "read" || t == "ro" ||
        t == "只读" || t == "仅只读" || t == "侦察")
        mode = PermissionMode::ReadOnly;
    else if (t == "workspace" || t == "workspace-write" || t == "workspace_write" ||
             t == "工作区" || t == "工作区内" || t == "仅工作区")
        mode = PermissionMode::Workspace;
    else if (t == "full" || t == "danger-full-access" || t == "danger_full_access" ||
             t == "完全" || t == "完全权限" || t == "全部")
        mode = PermissionMode::Full;
    else if (t == "auto" || t == "auto-review" || t == "auto_review" || t == "review" ||
             t == "自动审查" || t == "自动" || t == "审查")
        mode = PermissionMode::AutoReview;
    else
        return false;
    if (out) *out = mode;
    return true;
}

PermissionMode defaultPermissionMode() { return PermissionMode::AutoReview; }

const char* permissionKindName(ToolPermission kind) {
    switch (kind) {
        case ToolPermission::Read: return "读取信息";
        case ToolPermission::Write: return "写入文件";
        case ToolPermission::Shell: return "命令行";
        case ToolPermission::Ui: return "操作桌面";
        case ToolPermission::Net: return "访问网络";
    }
    return "读取信息";
}

const char* permissionKindId(ToolPermission kind) {
    switch (kind) {
        case ToolPermission::Read: return "read";
        case ToolPermission::Write: return "write";
        case ToolPermission::Shell: return "shell";
        case ToolPermission::Ui: return "ui";
        case ToolPermission::Net: return "net";
    }
    return "read";
}

ToolPermission defaultToolPermission(const std::string& toolName) {
    static const std::set<std::string> writeTools{
        "write", "edit", "patch", "delete", "rm", "move", "rename", "mkdir", "copy_file",
        "template_save", "learn", "record", "rule"};
    static const std::set<std::string> shellTools{
        "run", "build", "test", "plugin_integration"};
    // `check` is deliberately NOT a shell tool: it validates JSON in-process and runs only
    // the tool's own fixed CPython syntax script, never project code, so a syntax gate must
    // not turn into an approval dialog on every check.
    static const std::set<std::string> uiTools{
        "click", "dclick", "rclick", "type", "key", "scroll", "hover", "drag", "chat_send",
        "activate", "replay", "play", "set_clipboard", "paste"};
    static const std::set<std::string> netTools{
        "web_search", "http_fetch", "download", "vlm", "ask_vision"};
    const std::string tool = toLower(trim(toolName));
    if (shellTools.count(tool)) return ToolPermission::Shell;
    if (uiTools.count(tool)) return ToolPermission::Ui;
    if (writeTools.count(tool)) return ToolPermission::Write;
    if (netTools.count(tool)) return ToolPermission::Net;
    return ToolPermission::Read;
}

bool pathInsideWorkspace(const std::string& path, const std::string& root) {
    // An empty root means "the directory this process was launched in", which is what a
    // plain `paperclip` run has been treating as its workspace all along.
    const std::wstring workspace = absoluteWidePath(root.empty() ? std::string(".") : root);
    // A relative target is relative to the workspace, because that is the directory the
    // file tools actually open it in. Resolving it against the process cwd instead made
    // every relative write look like an escape whenever the launcher ran from elsewhere.
    const std::wstring target = absoluteWidePath(path, workspace);
    if (target.empty() || workspace.empty()) return false;
    return sameOrParentPrefix(target, workspace);
}

PermissionVerdict permissionVerdict(PermissionMode mode, ToolPermission kind,
                                    const std::string& toolName,
                                    const std::string& target,
                                    const std::string& workspace) {
    PermissionVerdict v;
    const std::string tool = toolName.empty() ? std::string("工具") : toolName;

    const auto allow = [&v] {
        v.decision = PermissionDecision::Allow;
        v.reason.clear();
        v.askText.clear();
        return v;
    };
    // Everything restrictive is *offered*, never silently dropped: the operator gets a
    // dialog and the model gets a usable refusal only when the dialog is declined.
    const auto ask = [&v, &tool](const std::string& what, const std::string& detail) {
        v.decision = PermissionDecision::Ask;
        v.reason = "「" + tool + "」需要先获得授权：" + what + "。";
        v.askText = "允许 Paperclip 使用「" + tool + "」" + what +
                    (detail.empty() ? std::string() : "（" + detail + "）") + "？";
        return v;
    };

    if (mode == PermissionMode::Full) return allow();

    switch (kind) {
        case ToolPermission::Read:
        case ToolPermission::Net:
            return allow();
        case ToolPermission::Write: {
            const bool inside = pathInsideWorkspace(target, workspace);
            if (mode == PermissionMode::ReadOnly)
                return ask("写入文件", shellWord(target));
            if (mode == PermissionMode::Workspace) {
                if (inside) return allow();
                return ask("写入工作区之外的文件", shellWord(target));
            }
            // AutoReview: writing inside the workspace is ordinary work.
            if (inside) return allow();
            return ask("写入工作区之外的文件", shellWord(target));
        }
        case ToolPermission::Shell:
            return ask("执行命令行程序", shellWord(target));
        case ToolPermission::Ui:
            // Acting on the live desktop is this product's core work, so AutoReview lets
            // a click through: review exists for "changes the machine invisibly" (shell,
            // writes outside the workspace), not for every cursor move. ReadOnly and
            // Workspace confine the run away from the desktop, so there it asks.
            if (mode == PermissionMode::AutoReview || mode == PermissionMode::Full) return allow();
            return ask("操作你的桌面（点击 / 输入 / 滚动）", shellWord(target));
    }
    return ask("执行本次操作", std::string());
}

}  // namespace pc
