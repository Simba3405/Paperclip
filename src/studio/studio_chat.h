// paperclip/src/studio/studio_chat.h
// DSH-style chat workbench: conversation model, AgentRuntime driver, sessions,
// token usage, permissions, workspace preview. Layout is drawn by studio_chat.cpp
// and composed into the main window by app.cpp.
#pragma once

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "imgui.h"
#include "paperclip/agent/container.h"
#include "paperclip/agent/loop.h"
#include "paperclip/agent/tools.h"
#include "paperclip/studio/app.h"

namespace pc {

enum class ChatRole { User, Assistant, Tool, Think, System, Error, Command };

struct ChatEntry {
    ChatRole role = ChatRole::Assistant;
    std::string text;          // user / assistant / think / system text
    std::string toolName;      // tool cards
    std::string argsSummary;
    std::map<std::string, std::string> args;   // raw tool arguments (rich cards)
    std::string observation;
    std::string dataJson;      // structured tool payload (VLM tokens/latency…)
    std::string thinkingLevel; // off|low|medium|high (badge on user bubbles)
    bool ok = true;
    double durationMs = 0;
    int step = 0;
    double timestampMs = 0;
    bool expanded = false;
    bool pending = false;      // command still running
    // render cache: measured against measureWidth (cleared on window resize)
    float measureWidth = -1.0f;
    float measuredHeight = 0.0f;
};

struct SessionMeta {
    std::string id;
    std::string title;
    double createdMs = 0;
    int tokens = 0;
};

struct ChatUsage {
    long long prompt = 0;
    long long completion = 0;
    int requests = 0;
    double lastLatencyMs = 0;
};

// Permissions the Studio applies to every agent run (via ToolContext::policy).
struct StudioPermissions {
    ToolPolicy policy;
    bool requireApprovalForUi = false;
    bool requireApprovalForShell = false;
};

struct StudioChat {
    // ---- conversation ----
    std::mutex mutex;
    std::vector<ChatEntry> entries;

    // ---- runtime ----
    std::unique_ptr<ToolRegistry> tools;
    std::unique_ptr<AgentRuntime> runtime;
    std::thread thread;
    std::atomic<bool> running{false};
    // Stop/cancel state: clicking Stop requests cancellation, shows "正在停止…",
    // and a watchdog force-detaches the worker after 3s (late writes are dropped
    // via runId). The agent thread is never joined on the UI thread.
    bool stopping = false;
    double stoppingSinceMs = 0.0;
    std::atomic<unsigned long long> runId{0};
    std::string runSessionId;                    // session that owns the running task
    std::string runSessionTitle;
    std::vector<ChatEntry> runEntriesStash;      // running session's live entries while viewing another session
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> cancelRequested{false};   // passed to AgentOptions::cancelFlag
    std::string thinkingLevel = "medium";       // off|low|medium|high (persisted in config options)
    // Model override chosen in the composer model picker (empty = follow tier route).
    std::string selectedProvider;
    std::string selectedModel;
    bool modelPickerOpen = false;               // persisted UI state while polling health
    std::vector<std::string> modelHealthLog;    // human readable health probe results
    // delete-session confirmation modal state
    std::string pendingDeleteSession;
    std::string pendingDeleteTitle;
    bool deleteConfirmOpen = false;
    // ---- P2: live Activity panel (progress events from the agent callbacks) ----
    int activityStep = 0;
    int activityTotalSteps = 0;
    std::string activityTool;
    std::string activityToolArgs;
    std::string activityThinking;
    std::vector<std::string> activityEvents;     // recent "▶ tool / ✓ tool 1.2s" lines
    int activityContextTokens = 0;
    int activityContextBudget = 0;
    bool activityDirty = false;
    PointI agentPointer;
    double agentPointerAt = 0;
    std::string agentPointerMethod;

    // Token dashboard aggregation (fed by AgentCallbacks::onUsageEvent).
    struct UsageAgg {
        long long prompt = 0;
        long long completion = 0;
        long long cached = 0;
        long long requests = 0;
        double latencySum = 0.0;
        double costUsd = 0.0;
        void add(int p, int c, int cachedTokens, double latency, double cost) {
            prompt += p;
            completion += c;
            cached += cachedTokens;
            ++requests;
            latencySum += latency;
            costUsd += cost;
        }
        long long total() const { return prompt + completion; }
        double avgLatency() const { return requests > 0 ? latencySum / (double)requests : 0.0; }
        double cacheRate() const {
            return prompt > 0 ? (double)cached / (double)prompt : 0.0;
        }
    };
    std::map<std::string, UsageAgg> usageByModel;
    std::map<std::string, UsageAgg> usageByTask;
    std::map<std::string, UsageAgg> usageByTool;
    UsageAgg usageTotal;
    double lastCostUsd = 0.0;
    bool showTokenDashboard = false;
    int contextLimitTokens = 120000;
    std::atomic<bool> finished{false};
    AgentState state = AgentState::Idle;
    int steps = 0;
    int toolCalls = 0;
    double startedMs = 0;
    double lastToolStartedMs = 0;
    std::string lastStatus;
    std::string summary;
    bool hasResult = false;
    AgentRunResult result;
    bool perceptionWasRunning = true;

    // ---- usage ----
    ChatUsage sessionUsage;
    ChatUsage todayUsage;

    // ---- sessions ----
    std::string sessionId;
    std::string sessionTitle;
    std::vector<SessionMeta> sessions;
    bool sessionsLoaded = false;

    // ---- input / scroll ----
    char input[8192] = "";
    bool stickToBottom = true;
    bool scrollToBottomRequested = true;
    bool inputFocusRequested = false;
    bool autoSendRequested = false;   // PC_STUDIO_AUTO_SEND: regression test of Enter-send clearing
    char autoSendText[1024] = "";
    bool userScrollPaused = false;   // wheel/scrollbar -> auto-follow paused
    float lastScrollY = -1.0f;
    size_t lastEntryCount = 0;
    double lastChatMeasureMs = 0;

    // ---- agent behaviour ----
    // Real actions by default (this is a computer-use agent workbench); the
    // dry-run switch stays one click away in the input row / permissions panel.
    bool dryRun = false;
    bool autoVerify = true;
    int maxSteps = 0;   // 0 = unlimited (bounded by token/time budgets)

    // ---- permissions ----
    StudioPermissions permissions;

    // ---- workspace ----
    std::string workspace;
    std::string previewPath;
    std::string previewText;
    std::string previewError;
    std::vector<std::string> workspaceDirs;
    std::vector<std::string> workspaceFiles;
    bool workspaceLoaded = false;

    // ---- sub agents (AgentContainer) ----
    std::unique_ptr<AgentContainer> container;
    struct AgentRow {
        std::string name;
        std::string role;
        std::string goal;
        AgentState state = AgentState::Idle;
        int steps = 0;
        double startedMs = 0;
    };
    std::vector<AgentRow> agents;

    // ---- UI flags ----
    bool showRightPanel = true;
    std::string pendingRightTab;   // tab to auto-select (probe/env driven)
    bool demoSeeded = false;
    bool demoMode = false;
    int demoScrollTopFrames = 0;   // demo screenshots: force scroll to conversation top

    // ---- sub-agent creation dialog ----
    bool showAgentDialog = false;
    char agentName[64] = "agent-2";
    char agentRole[32] = "build";
    char agentGoal[512] = "";
    bool agentUseUi = false;

    // ---- floating HUD (second top-most Win32 window) ----
    bool hudEnabled = true;
    bool hudVisible = false;         // derived: main window not foreground / agent busy
    bool hudPaused = false;          // UI "pause" button state shown on HUD
    std::string hudGoal;             // goal shown on the floating HUD
    std::string hudAction;           // "正在 点击 保存按钮"
    std::string hudLastOne;          // recent tool lines
    std::string hudLastTwo;
    std::mutex askMutex;
    std::condition_variable askCv;
    std::string askQuestion;         // <ask> from the agent (blocks agent thread)
    std::string askAnswer;
    bool askPending = false;
    bool askDialogOpen = false;
    // A permission request is a different question from a free-text <ask>: the
    // front-end must answer with allow / allow-always / deny, so it travels on the
    // structured hook with its own pending slot (same condition variable).
    PermissionRequest permissionRequest;
    std::string permissionAnswer;
    bool permissionPending = false;
    void* hudHwnd = nullptr;
};

StudioChat& studioChat();
void studioDrawAgentPointer(ImDrawList* draw, ImVec2 topLeft, float zoom,
                            PointI screenOrigin, int width, int height);

void studioChatInit(StudioApp& app);
void studioChatShutdown(StudioApp& app);
void studioChatSend(StudioApp& app, const std::string& text);
void studioChatSubmitAsk(const std::string& answer);
void studioDrawTokenDashboard(StudioApp& app);
void studioChatStop(StudioApp& app);
bool studioChatBusy();

// sessions
void studioChatNewSession(StudioApp& app, const std::string& title);
void studioChatSwitchSession(StudioApp& app, const std::string& id);
void studioChatDeleteSession(StudioApp& app, const std::string& id);
void studioChatSaveSession();
void studioChatRefreshSessions();
void studioChatSeedDemo();

// permissions
void studioPermissionsLoad();
void studioPermissionsSave(std::string* error);
void drawPermissionsPanel(StudioApp& app);

// workspace
void studioWorkspaceRefresh();
void studioWorkspaceOpen(const std::string& path);

// drawing — composed by app.cpp
void drawStudioTopBar(StudioApp& app);
void drawStudioSidebar(StudioApp& app);
void drawStudioChatArea(StudioApp& app);
void drawStudioChatInput(StudioApp& app);
void drawSubAgentDialog(StudioApp& app);
// Modal shown while a tool waits for the operator's decision ("允许一次 / 一直允许 / 拒绝").
void drawPermissionDialog(StudioApp& app);
// Answer a pending permission request. `answer` is "allow", "allow-always" or "deny";
// anything else is treated as deny (fail closed).
void studioChatSubmitPermission(const std::string& answer);

// right-tab panels implemented next to the chat (app.cpp registers them)
std::unique_ptr<StudioPanels> createVisionPanel();
std::unique_ptr<StudioPanels> createPermissionsPanel();
std::unique_ptr<StudioPanels> createFilesPanel();
std::unique_ptr<StudioPanels> createActivityPanel();

}  // namespace pc
