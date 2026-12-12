// paperclip/include/paperclip/agent/container.h
// Multi-agent container: sub-agent lifecycle, screen arbitration, isolation,
// team communication (bus) and per-agent observation regions.
#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "paperclip/agent/bus.h"
#include "paperclip/agent/loop.h"

namespace pc {

struct SubAgentInfo {
    std::string name;
    std::string role;
    std::string goal;
    bool ui = false;
    bool busy = false;              // currently running
    AgentState state = AgentState::Idle;
    std::string modelTask;          // config route used by this agent
    RectI region;                   // focus/observation region (empty = whole screen)
    int messages = 0;               // messages exchanged (assistant turns + bus traffic)
    std::string lastReport;         // latest report/observation line from the agent
    std::string result;             // final summary when finished
    double startedMs = 0;
    double finishedMs = 0;
};

// Owns sub-agent runtimes. UI sub-agents share one physical desktop, so they are
// serialised behind a screen mutex; text-only sub-agents run in parallel.
class AgentContainer {
public:
    AgentContainer(const Config& config, ToolRegistry& tools, VisionEngine* vision);
    ~AgentContainer();

    // Create and start a sub agent asynchronously (returns immediately; use
    // join()/joinAll()/delegate() to collect results). ui=true means it drives the
    // real desktop and therefore takes the screen lock while running.
    // region (screen coords) restricts the agent's default observation area;
    // modelTask overrides the role->route mapping (empty = map from role).
    std::string spawn(const std::string& name, const std::string& role,
                      const std::string& goal, bool ui, RectI region = RectI(),
                      const std::string& modelTask = "");

    // Run a task on an existing sub agent (joins previous run first, blocks until done).
    std::string delegate(const std::string& name, const std::string& task);

    // Wait for a specific agent to finish; false on timeout/unknown agent.
    bool join(const std::string& name, int timeoutMs);

    // Wait for all sub agents; returns when every thread finished.
    void joinAll();
    void requestStopAll();
    // P0 cooperative cancel (keeps transcript, reports AgentState::Cancelled).
    void cancel(const std::string& name);
    void cancelAll();

    std::vector<SubAgentInfo> list() const;
    std::string report() const;

    // Team communication bus (messages, blackboard, traffic log).
    AgentBus& bus() { return bus_; }
    const AgentBus& bus() const { return bus_; }

    // Offline tests / local model backends: these hooks are copied into every
    // sub-agent runtime before it starts (containers carry no model config of
    // their own). Leave unset for normal remote-model operation.
    void setChatHook(AgentRuntime::ChatFn fn) { chatHook_ = std::move(fn); }
    void setAskHook(AgentRuntime::AskFn fn) { askHook_ = std::move(fn); }
    // Permission requests reach the same front-end dialog as the lead's own calls, so a
    // sub-agent that needs shell access asks the operator instead of failing silently.
    void setPermissionAskHook(AgentRuntime::PermissionAskFn fn) { permissionAskHook_ = std::move(fn); }

    // 0 = unlimited (default; the model decides how many agents a task needs).
    void setMaxSubAgents(int n) { maxSubAgents_ = n; }
    int maxSubAgents() const { return maxSubAgents_; }
    void setScreenLockEnabled(bool on) { screenLockEnabled_ = on; }

private:
    struct Entry;
    const Config& config_;
    ToolRegistry& tools_;
    VisionEngine* vision_;
    AgentBus bus_;
    AgentRuntime::ChatFn chatHook_;
    AgentRuntime::AskFn askHook_;
    AgentRuntime::PermissionAskFn permissionAskHook_;
    mutable std::mutex mutex_;
    std::mutex screenMutex_;
    std::map<std::string, std::shared_ptr<Entry>> agents_;
    int maxSubAgents_ = 0;  // 0 = unlimited
    bool screenLockEnabled_ = true;
};

}  // namespace pc
