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

namespace pc {

class VisionEngine;
class AgentRuntime;
class AudioEngine;
class AgentBus;       // team messaging / blackboard (agent/bus.h)
class Config;         // model routing (core/config.h)
struct GameState;   // templates + rules for the fast local loop (game_loop.h)
struct WindowEvidence;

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
};

// Permission / safety policy for tool execution. The Studio exposes this in its
// Permissions panel; the CLI fills it from config; the agent loop copies it into
// every ToolContext.
struct ToolPolicy {
    std::set<std::string> denied;     // tool names blocked outright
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
};

struct ToolSpec {
    std::string name;
    std::string summary;                       // one line, shown in prompt
    std::string usage;                          // example tags
    std::vector<std::string> params;           // "target:string" etc (doc only)
    bool touchesUi = false;                    // serialised by the screen mutex
    bool heavy = false;                        // may block for a while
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
    std::string promptCatalog() const;

    // Remove raw XML spans of KNOWN tool tags from text (used when a malformed tag
    // cannot be parsed, so the user never sees raw tool source in the chat).
    std::string stripToolTags(const std::string& text) const;

    // Parse at most `maxCalls` calls from model output (order preserved).
    // Accepts <tag .../>, <tag ...>body</tag>, and {"tool":"x","args":{...}}.
    static std::vector<ToolCall> parse(const std::string& modelOutput, int maxCalls = 4);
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
