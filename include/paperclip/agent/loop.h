// paperclip/include/paperclip/agent/loop.h
// The autonomous agent loop: perceive -> decide -> act -> verify -> learn.
#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "paperclip/agent/context.h"
#include "paperclip/agent/tools.h"
#include "paperclip/core/config.h"
#include "paperclip/vision/engine.h"
#include "paperclip/vision/vlm.h"

namespace pc {

class AgentRuntime;
struct AgentRunResult;

enum class AgentState { Idle, Running, Done, Failed, Stopped, Cancelled };

const char* agentStateName(AgentState state);

// Per-message model override (Studio model picker): "providerId/model".
struct ModelRef {
    std::string providerId;
    std::string model;
    bool valid() const { return !model.empty(); }
};

struct AgentOptions {
    // 0 = no hard step cap: long serial tasks (games, batch jobs, refactors) run
    // until DONE / stop / budget. Positive values restore a hard cap.
    int maxSteps = 0;
    // Safety budgets that replace the old arbitrary step cap:
    // 0 = unlimited. maxTokens counts prompt+completion of every model request.
    long long maxTokens = 0;
    int maxRunSeconds = 0;
    bool dryRun = false;
    bool autoVerify = true;
    bool useLocalVision = true;
    bool useGrounding = true;
    // Strategy: prefer command-line / file tools; only fall back to UI automation
    // when there is no CLI way to do the job.
    bool cliFirst = true;
    bool desktopWorkflow = false;
    std::string codingWorkspace;  // Explicit canonical workspace; empty disables coding mode.
    // Game / real-time serial mode: local fast loop (templates+rules) instead of
    // one model round-trip per action.
    bool gameMode = false;
    int retriesPerAction = 2;
    int historyTokenBudget = 12000;
    std::vector<std::string> recentUserTurns;  // oldest first, excludes current request
    // One-shot Studio image evidence (base64 PNG, already validated by the CLI).
    // Attached to the first user turn of the first model request only; never
    // copied into Conversation, the archive, logs, screenshots or reviewer calls.
    std::vector<ChatImage> studioImages;
    std::filesystem::path historyArchivePath; // opt-in; caller selects the session database
    std::string historyRecallQuery;          // opt-in literal lookup in that database
    bool streamOutput = false;
    std::string role = "build";
    std::string modelTask = "chat";   // planning route (chat=cloud text; <vlm> uses "vision")
    // Model capability profile: "default" = full prompt for large models;
    // "local" = compact prompt (<=1200 tokens) + single-tool-step protocol for
    // small local CPU models (1.5B/3B). See docs/LOCAL_MODEL.md.
    std::string profile = "default";
    // ---- P0: cancellation ----
    // Optional external cancel flag (Studio: chat.cancelRequested; container: per
    // sub-agent flag). Checked before each step, model request and tool call.
    std::atomic<bool>* cancelFlag = nullptr;
    // ---- P0: thinking level ----
    // "off" | "low" | "medium" | "high": adds a reasoning instruction to the system
    // prompt and maps to max_tokens (high = more room, off/low = shorter answers).
    std::string thinkingLevel = "medium";
    // ---- P1: vision token saving ----
    int visionBudget = 6;            // max VLM calls per task (0 = unlimited)
    int observationMaxElements = 12; // local <see>/<find> observation element cap
    // ---- P0-3: per-message model override (Studio model picker) ----
    ModelRef modelOverride;
    // ---- P2: background operation mode ----
    // Prefer UIA Invoke/ValuePattern (no physical cursor move, no focus steal) and
    // PostMessage-based clicks; screenshots via DXGI/PrintWindow. Default on.
    bool backgroundMode = true;
    // Opt-in mode for one exact, visible native top-level window per run.
    std::string pointerWindowTitle;
};

// One model / vision / local-sense call for the token-usage dashboard.
struct UsageEvent {
    std::string kind = "chat";   // chat | vlm | local
    std::string modelId;         // provider model id (empty for local calls)
    std::string task;            // config route key (chat/planner/vision/...)
    std::string toolName;        // tool that triggered the call (vlm/ask_vision/see/...)
    int promptTokens = 0;
    int completionTokens = 0;
    int cachedTokens = 0;
    double latencyMs = 0;
    bool cacheHit = false;
    bool local = false;          // local OCR/UIA/describe (tokens = none)
    double costUsd = 0;          // estimated from config pricing (0 when unknown)
    bool hasPromptTokens = false;
    bool hasCompletionTokens = false;
    bool hasCachedTokens = false;
    bool estimatedTokens = false;
};

struct AgentCallbacks {
    std::function<void(const std::string& role, const std::string& text)> onMessage;
    std::function<void(int step, const ToolCall& call, const ToolResult& result)> onTool;
    std::function<void(const std::string& base64Png, const std::string& note)> onScreenshot;
    // Token accounting for the UI (legacy, kept for older consumers).
    std::function<void(int promptTokens, int completionTokens, double latencyMs)> onUsage;
    // Structured usage event (chat + VLM + local calls), for the token dashboard.
    std::function<void(const UsageEvent&)> onUsageEvent;
    // Called once when the run ends (cancelled/stopped/failed included).
    std::function<void(const AgentRunResult&)> onFinish;
    // ---- P1-1: realtime progress events (thread-safe, also for sub-agents) ----
    std::function<void(int step, int totalSteps)> onStep;
    std::function<void(const std::string& toolName, const std::string& argsSummary)> onToolStart;
    std::function<void(const std::string& toolName, bool ok, double latencyMs,
                       const std::string& observationSummary)> onToolEnd;
    std::function<void(const std::string& text)> onThinkDelta;
    std::function<void(int tokens, int budget)> onContextUsage;
    std::function<void(AgentState state, const std::string& note)> onState;
    std::function<void(const std::string& statusLine)> onStatus;
    std::function<bool()> shouldStop;      // polled between steps
};

struct AgentRunResult {
    AgentState state = AgentState::Idle;
    std::string summary;
    int steps = 0;
    int toolCalls = 0;
    int failedVerifications = 0;
    int promptTokens = 0;
    int completionTokens = 0;
    int cachedTokens = 0;
    double elapsedMs = 0;
    bool cancelled = false;
    std::string thinkingLevel = "medium";
    std::string modelUsed;     // model actually used for planning (override aware)
    std::string providerUsed;  // provider id when the route came from a provider
};

// One autonomous worker. Thread safe for the callbacks but run() must be called
// once per instance (create a new AgentRuntime per task/sub-agent).
class AgentRuntime {
public:
    AgentRuntime(const Config& config, ToolRegistry& tools, VisionEngine* vision);
    ~AgentRuntime();

    void addTool(ToolSpec spec);
    ToolRegistry& tools() { return tools_; }
    ToolContext& toolContext() { return toolContext_; }
    AgentCallbacks& callbacks() { return callbacks_; }
    const Config& config() const { return config_; }
    VisionEngine* vision() { return vision_; }

    // Hooks used by the <spawn>/<delegate> tools.
    using SpawnFn = std::function<std::string(const std::string& name, const std::string& role,
                                             const std::string& goal, bool ui)>;
    using DelegateFn = std::function<std::string(const std::string& name, const std::string& task)>;
    void setSpawnHook(SpawnFn fn) { spawnHook_ = std::move(fn); }
    void setDelegateHook(DelegateFn fn) { delegateHook_ = std::move(fn); }
    SpawnFn& spawnHook() { return spawnHook_; }
    DelegateFn& delegateHook() { return delegateHook_; }

    // Ask-user hook (CLI reads stdin, Studio opens a dialog).
    using AskFn = std::function<std::string(const std::string& question)>;
    void setAskHook(AskFn fn) { askHook_ = std::move(fn); }
    AskFn& askHook() { return askHook_; }

    // Permission hook: the gate hands over the whole request (tool, impact class,
    // target, why the level asks) so the front-end can offer "allow once / always /
    // deny" instead of guessing from a question string. Returns the same answer
    // vocabulary as the text hook: "allow", "allow-always", "deny" ("" = deny).
    // Falls back to askHook_ when unset, so a plain text front-end keeps working.
    using PermissionAskFn = std::function<std::string(const PermissionRequest& request)>;
    void setPermissionAskHook(PermissionAskFn fn) { permissionAskHook_ = std::move(fn); }
    PermissionAskFn& permissionAskHook() { return permissionAskHook_; }

    // Model hook: when set, replaces the remote model client (offline tests,
    // benchmarks with scripted model behaviour, local model backends).
    // Receives the full conversation and returns the assistant reply text.
    using ChatFn = std::function<std::string(const std::vector<ChatMessage>&)>;
    void setChatHook(ChatFn fn) { chatHook_ = std::move(fn); }
    ChatFn& chatHook() { return chatHook_; }

    // Run the task. Blocks until done/stopped/failed.
    AgentRunResult run(const std::string& goal, const AgentOptions& options = {});

    void requestStop() { stopRequested_ = true; }
    bool stopRequested() const { return stopRequested_; }
    // P0: cooperative cancellation (distinct from stop: reported as Cancelled and
    // keeps the transcript).
    void requestCancel();
    bool cancelRequested() const;
    // P1: token usage (also called by <vlm>/<ask_vision>/local senses).
    void reportUsage(const UsageEvent& event);
    std::string usageSummary() const;  // JSON: totals/per-model/per-task/per-tool/context
    // Vision token budget for this run (0 = unlimited).
    void setVisionBudget(int calls);
    bool consumeVisionCall();
    int visionCalls() const;
    int visionBudgetRemaining() const;
    int observationMaxElements() const;
    // Per-task VisionCostPolicy (wired to AgentOptions.visionBudget); tools pass it
    // to VisionModelClient::setCostPolicy() so cost stats/budget are shared.
    VisionCostPolicy* visionCostPolicy();
    // Vision route unusable (not configured / network failure): tools degrade to
    // local OCR/UIA instead of retrying a dead VLM endpoint.
    bool visionOffline() const;
    void markVisionOffline(const std::string& why);
    const std::string& visionOfflineReason() const;
    AgentState state() const { return state_; }
    const std::string& goal() const { return goal_; }

    // Last N log lines for the UI.
    std::vector<std::string> recentLog(int maxLines = 200) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    const Config& config_;
    ToolRegistry& tools_;
    VisionEngine* vision_;
    ToolContext toolContext_;
    AgentCallbacks callbacks_;
    SpawnFn spawnHook_;
    DelegateFn delegateHook_;
    AskFn askHook_;
    PermissionAskFn permissionAskHook_;
    ChatFn chatHook_;
    std::atomic<bool> stopRequested_{false};
    AgentState state_ = AgentState::Idle;
    std::string goal_;
};

// Build the default system prompt (persona + tool catalogue + local vision guide).
// profile: "default" (full prompt, big models) or "local" (compact prompt for
// small local models; only the core tools are listed, rules are compressed).
std::string buildSystemPrompt(const ToolRegistry& registry, const Config& config,
                              const std::string& profile = "default");

}  // namespace pc
