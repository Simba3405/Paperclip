// paperclip/include/paperclip/agent/tools.h
// Tool protocol + registry.
//
// The model emits tool calls in a forgiving XML dialect (kept from v1 so existing
// prompts/behaviour stay valid) or in JSON form; both are parsed here. Every tool
// is registered with a spec that is also rendered into the system prompt, so the
// catalogue and the executor can never drift apart.
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "paperclip/agent/permissions.h"

namespace pc {

class VisionEngine;
class AgentRuntime;
class AudioEngine;
class AgentBus;       // team messaging / blackboard (agent/bus.h)
class Config;         // model routing (core/config.h)
class ToolRegistry;   // the manual pages are rendered from the registry itself
struct GameState;   // templates + rules for the fast local loop (game_loop.h)
struct WindowEvidence;
struct WindowPointerScope;

struct ToolCall {
    std::string name;
    std::map<std::string, std::string> args;
    std::string body;      // inner text for paired tags
    std::string raw;       // original matched text
    size_t offset = 0;     // position in the model output
};

struct ToolResult {
    bool ok = true;
    std::string observation;      // text fed back to the model
    bool needScreenshot = false;  // observation is followed by a fresh screenshot
    bool done = false;            // task finished
    bool fatal = false;           // stop the loop (unrecoverable)
    std::string error;
    // Optional structured payload for the Studio/benchmarks.
    std::string dataJson;
    // Local-only fingerprint of a freshly observed desktop state; never from model arguments.
    std::string desktopObservationKey;
};

// Permission / safety policy for tool execution. The Studio exposes this in its
// Permissions panel; the CLI fills it from config; the agent loop copies it into
// every ToolContext.
//
// `mode` is the single answer to "how much may this run do" (see permissions.h).
// The booleans below are the pre-0.6 switches, kept because config files, the
// legacy Studio panels and the tests still speak in them: a `false` there is an
// explicit extra restriction on top of the mode, never a licence to do more.
struct ToolPolicy {
    PermissionMode mode = defaultPermissionMode();
    // Workspace the run is confined to; empty means the process working directory.
    std::string workspace;
    std::set<std::string> denied;     // tool names blocked outright
    // Kinds the operator approved for the rest of this run ("一直允许"). Runtime-only:
    // never loaded from config, never persisted across sessions.
    std::set<ToolPermission> alwaysAllow;
    bool allowUi = true;              // click / type / key / scroll / hover / replay
    bool allowShell = true;           // run (shell commands)
    bool allowFileWrite = true;       // write / edit / delete
    bool requireApprovalForUi = false;   // ask before UI actions (Studio: dialog)
    bool requireApprovalForShell = false;
};

struct ToolContext {
    VisionEngine* vision = nullptr;
    AudioEngine* audio = nullptr;     // hearing (WASAPI + local speech recognition)
    AgentRuntime* runtime = nullptr;
    AgentBus* bus = nullptr;          // team communication (null for single-agent runs)
    const Config* config = nullptr;   // model routing for <vlm>/vision queries
    std::string agentName;
    std::string agentRole;
    bool dryRun = false;
    bool backgroundMode = true;   // P2: prefer UIA invoke/PostMessage (no cursor move)
    int step = 0;
    ToolPolicy policy;                // permission gate (checked by the registry)
    // Fast local loop state (learned templates + armed rules), filled by the
    // <template_save>/<rule> tools and consumed by <play>. Created lazily.
    std::shared_ptr<GameState> game;
    // Single-use, in-process evidence; never loaded from model arguments or history.
    std::shared_ptr<const WindowEvidence> windowEvidence;
    bool scopedCoordinateClicks = false;
    bool desktopWorkflow = false;
    std::string codingWorkspace;
    std::shared_ptr<const WindowPointerScope> windowPointer;
    // Set by ToolRegistry::execute before the handler runs: lets <help> render the
    // manual pages from the live registry (so a plugin's tool is documented too).
    const ToolRegistry* registry = nullptr;
};

// Resolves the exact title once per run. The opaque scope owns the pinned identity.
std::shared_ptr<const WindowPointerScope> pinWindowPointer(const std::string& exactTitle,
                                                          std::string& error);
bool windowPointerToolAllowed(const std::string& name);
bool desktopWorkflowToolAllowed(const std::string& name);
bool codingWorkflowToolAllowed(const std::string& name);

struct ToolSpec {
    std::string name;
    std::string summary;                       // one line, shown in prompt
    std::string usage;                          // example tags
    std::vector<std::string> params;           // "target:string" etc (doc only)
    // Long-form manual notes (pitfalls, ordering rules, what the observation will look
    // like). Only the chapter page prints this, so it costs prompt space only when the
    // model actually asks for that page.
    std::string doc;
    // Manual chapter this tool is documented in (observe/pointer/files/shell/desktop/
    // vision/web/team/meta/plugin/misc). Filled from the tool name at add() time.
    std::string chapter;
    // Machine impact of this tool. The permission gate reads it; the prompt catalogue
    // prints it. Declared per tool so no gate has to keep a name list in sync.
    ToolPermission permission = ToolPermission::Read;
    bool touchesUi = false;                    // serialised by the screen mutex
    bool heavy = false;                        // may block for a while
    // A composite action that performs several UI steps: replaying it after a partial
    // failure would duplicate side effects (a second message), so it is never retried.
    bool noReplay = false;
    std::function<ToolResult(const ToolCall&, ToolContext&)> handler;
};

class ToolRegistry {
public:
    void add(ToolSpec spec);
    // Remove a tool (used by PluginManager when a plugin is disabled at runtime).
    bool remove(const std::string& name);
    const ToolSpec* find(const std::string& name) const;
    const std::vector<ToolSpec>& specs() const { return specs_; }
    ToolResult execute(const ToolCall& call, ToolContext& context) const;

    // Rendered catalogue for the system prompt.
    //   Full  — every tool with its summary, permission class and one example. Used by
    //           small/local models that cannot afford an extra step to look things up.
    //   Index — the manual's table of contents only (chapters + tool names + a one-line
    //           teaser). Pages are fetched at runtime with <help section="..."/>, so the
    //           fixed prompt stays small while every tool stays documented.
    enum class CatalogStyle { Full, Index };
    std::string promptCatalog(bool desktopOnly = false, bool codingOnly = false,
                              CatalogStyle style = CatalogStyle::Full) const;
    // Table of contents of the tool manual (same filtering as promptCatalog).
    std::string promptManualIndex(bool desktopOnly = false, bool codingOnly = false) const;
    // One manual page: "index", a chapter name (observe/pointer/...), or a tool name.
    // `found` reports whether the section exists, so <help> can list what does.
    std::string manualSection(const std::string& section, bool desktopOnly = false,
                              bool codingOnly = false, bool* found = nullptr) const;

    // Remove raw XML spans of KNOWN tool tags from text (used when a malformed tag
    // cannot be parsed, so the user never sees raw tool source in the chat).
    std::string stripToolTags(const std::string& text) const;
    // Same, plus raw JSON calls of known tools ({"click":{...}} / {"tool":"click",...}).
    std::string stripToolCalls(const std::string& text) const;

    // Parse at most `maxCalls` calls from model output (order preserved).
    // Accepts <tag .../>, <tag ...>body</tag>, {"tool":"x","args":{...}} and the
    // JSON tag form {"x":{"arg":...}} where the tool name is the key. `knownRegistry`
    // is what makes a JSON key count as a tool name at all.
    static std::vector<ToolCall> parse(const std::string& modelOutput, int maxCalls = 4,
                                       const ToolRegistry* strictRegistry = nullptr,
                                       std::string* malformedTag = nullptr,
                                       const ToolRegistry* knownRegistry = nullptr);
    // Same, but bound to this registry: JSON keys are validated against real tools
    // while `strict` only controls the malformed-tag gate (desktop workflow).
    std::vector<ToolCall> parseCalls(const std::string& modelOutput, int maxCalls = 4,
                                     bool strict = false,
                                     std::string* malformedTag = nullptr) const;
    static bool hasDoneMarker(const std::string& modelOutput);
    static std::string argOf(const ToolCall& call, const std::string& key,
                             const std::string& fallback = "");
    static int intArgOf(const ToolCall& call, const std::string& key, int fallback = 0);
    static bool boolArgOf(const ToolCall& call, const std::string& key, bool fallback = false);

    // Built-in tool set (binds to vision engine + runtime through ToolContext).
    static void registerBuiltins(ToolRegistry& registry);

private:
    std::vector<ToolSpec> specs_;
};

}  // namespace pc
