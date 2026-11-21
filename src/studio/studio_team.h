// paperclip/src/studio/studio_team.h
// Multi-agent team + vision-model workbench state: AgentBus timeline, shared
// blackboard, VLM query history, per-agent roster/transcript and model routing.
//
// The UI must compile and run before agent-core finishes the AgentContainer::bus()
// and extended SubAgentInfo fields, so all optional engine APIs are probed with
// SFINAE (see studio_team.cpp) and the display state is fed from tool callbacks
// until the real bus is available.
#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "paperclip/agent/bus.h"
#include "paperclip/agent/container.h"
#include "paperclip/agent/tools.h"
#include "paperclip/studio/app.h"
#include "paperclip/vision/image.h"

namespace pc {

struct TeamBusLine {
    std::string from;
    std::string to;      // empty = broadcast
    std::string text;
    double tMs = 0;
};

struct TeamBoardRow {
    std::string key;
    std::string value;
    std::string owner;
    double updatedMs = 0;
};

struct TeamVlmRecord {
    double tMs = 0;
    std::string agent;
    std::string prompt;
    std::string answer;
    std::string model;
    RectI region;
    double latencyMs = 0;
    int promptTokens = 0;
    int completionTokens = 0;
    bool localFallback = false;
    bool ok = true;
    bool expanded = true;
};

// One roster row: the Studio-owned view of a sub-agent (survives whether the
// container exposes the extended SubAgentInfo fields yet or not).
struct TeamAgent {
    std::string name;
    std::string role;
    std::string goal;
    std::string modelTask;   // config route, e.g. "darkvision"
    std::string lastReport;
    AgentState state = AgentState::Idle;
    RectI region;
    int messages = 0;        // inbox depth
    int steps = 0;
    bool busy = false;
    bool ui = false;
    double startedMs = 0;
    double finishedMs = 0;
};

struct StudioTeam {
    std::mutex mutex;
    std::vector<TeamBusLine> bus;
    std::vector<TeamBoardRow> board;
    std::vector<TeamVlmRecord> vlm;
    std::vector<TeamAgent> agents;

    // UI state
    std::string selectedAgent;    // click in the sidebar -> detail window
    bool showAgentDetail = false;
    bool autoScrollBus = true;
    bool autoScrollVlm = true;
    bool showBroadcastOnly = false;
    int maxBusLines = 400;
    int maxVlmRecords = 80;

    // VLM availability (config based until vision-sense's client lands)
    bool vlmAvailable = false;
    std::string vlmModel;
    std::string vlmWhyNot;

    // refresh bookkeeping
    double lastRefreshMs = 0;
    bool demoSeeded = false;
    bool usingRealBus = false;
    int maxAgents = 8;

    // model routing draft (Models tab)
    std::map<std::string, std::string> routeDraft;
    bool routesLoaded = false;
    std::string routeStatus;
};

StudioTeam& studioTeam();

void studioTeamInit(StudioApp& app);
void studioTeamShutdown(StudioApp& app);
// Cheap (<=6Hz): refresh roster/messages/board from the container + bus.
void studioTeamRefresh(StudioApp& app);
// Feed one tool call/result into the team display (bus echo / VLM records).
void studioTeamOnToolCall(const ToolCall& call, const ToolResult& result);
void studioTeamAddAgent(const std::string& name, const std::string& role,
                        const std::string& goal, bool ui);
void studioTeamSeedDemo(StudioApp& app);
int studioTeamRunningCount();
// Config-based VLM status; returns true when a vision-capable model is routed.
bool studioTeamVlmStatus(StudioApp& app, std::string* model, std::string* whyNot);

// right-tab panels
void drawTeamPanel(StudioApp& app);
void drawModelsPanel(StudioApp& app);
void drawAgentDetailWindow(StudioApp& app);
void drawAgentListRows(StudioApp& app);   // sidebar roster (uses TeamAgent rows)
std::unique_ptr<StudioPanels> createTeamPanel();
std::unique_ptr<StudioPanels> createModelsPanel();

}  // namespace pc
