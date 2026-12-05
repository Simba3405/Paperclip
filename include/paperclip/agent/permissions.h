// paperclip/include/paperclip/agent/permissions.h
// One permission model for every run mode.
//
// Before 0.6 there were two unrelated gates: a whitelist keyed on the run mode
// (coding mode could never touch the screen or the shell, desktop mode could not
// touch a file) and a pile of independent booleans (allow_ui / allow_shell /
// allow_file_write / require_approval_*). Whichever workflow the operator picked
// first silently disabled everything the other workflow needed, which is what
// "确定了命令行就用不了 UI 点击" was: the whitelist, not a permission refusal.
//
// There is now exactly one axis — how much the agent may do — and four levels:
//
//   read-only       observe the desktop and read files; no writes, no shell, no UI actions
//   workspace       + write only inside the workspace; no shell; UI actions ask first
//   full            everything, no questions
//   auto-review     asks before anything that changes the machine (writes outside the
//                   workspace, shell, UI actions); inside-workspace writes are free
//
// The level never removes a tool from the registry. A tool stays callable and the
// decision is taken per call, so a run can start read-only and escalate with a
// single approval instead of being stuck on the branch it chose at launch time.
#pragma once

#include <string>

namespace pc {

// Where a tool sits on the machine-impact axis. Declared per tool (ToolSpec::kind)
// so the gate never has to hardcode tool names again.
enum class ToolPermission {
    Read,    // no side effects: inspect the screen, read files, query metadata
    Write,   // changes files (inside or outside the workspace depending on the path)
    Shell,   // starts a process
    Ui,      // moves the pointer / types / clicks: acts on the user's live desktop
    Net,     // reaches the network (read-only toward this machine, but not free)
};

enum class PermissionMode {
    ReadOnly,
    Workspace,
    Full,
    AutoReview,
};

// Canonical ids used by config files, the CLI and the Studio: "read-only",
// "workspace", "full", "auto". Also accepts a few spellings people type/write in
// Chinese or hyphenate differently; empty/invalid input maps to the fallback.
std::string permissionModeName(PermissionMode mode);
bool parsePermissionMode(const std::string& text, PermissionMode* out);
// Default when nothing is configured: keep the historical behaviour (allow everything).
PermissionMode defaultPermissionMode();

enum class PermissionDecision {
    Allow,
    Ask,
    Deny,
};

// A single call's fate, plus the sentence shown to the operator and to the model.
struct PermissionVerdict {
    PermissionDecision decision = PermissionDecision::Allow;
    std::string reason;   // Chinese one-liner for the model / refusal text
    std::string askText;  // question shown in the approval dialog (Ask only)
};

// Everything the approval dialog needs, so the front-end can render a real
// "允许一次 / 一直允许 / 拒绝" prompt instead of parsing a question string.
struct PermissionRequest {
    std::string tool;    // tool name, e.g. "click" or "run"
    ToolPermission kind = ToolPermission::Read;
    std::string target;  // path / window title / command the tool would act on
    std::string reason;  // why the current level asks (Chinese one-liner)
    PermissionMode mode = PermissionMode::AutoReview;
};

// Human-readable label for a tool's impact class ("写入文件", "命令行", ...).
const char* permissionKindName(ToolPermission kind);
// Canonical short id for a kind, used in events and logs ("read"/"write"/"shell"/"ui"/"net").
const char* permissionKindId(ToolPermission kind);

// Decides one call. `workspace` is the workspace root the run is confined to (may
// be empty: then a "workspace" run only covers the process working directory).
// `target` is whatever the tool operates on — a path, a window title, a command —
// used for the reason text and for the inside/outside-workspace split.
PermissionVerdict permissionVerdict(PermissionMode mode, ToolPermission kind,
                                    const std::string& toolName,
                                    const std::string& target,
                                    const std::string& workspace);

// True when `path` (absolute or relative to the process cwd) lies inside `root`.
// Both sides are normalised; a reparse point is NOT resolved here (the caller's
// handle-based open is what actually blocks traversal).
bool pathInsideWorkspace(const std::string& path, const std::string& root);

// Impact class a tool name implies. One authoritative table, used to seed ToolSpecs
// and to fail safe when a plugin or MCP server installs a tool under a familiar
// built-in name. Unknown names are Read: callers that know better say so explicitly.
ToolPermission defaultToolPermission(const std::string& toolName);

}  // namespace pc
