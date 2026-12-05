// paperclip/src/agent/container.cpp
// Multi-agent container: sub-agent lifecycle, screen arbitration, team bus.
#include "paperclip/agent/container.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <sstream>
#include <thread>
#include <vector>

#include "agent_internal.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"

namespace pc {

// Set on sub-agent worker threads so a nested UI delegate can be refused instead of
// dead-locking on the (non-recursive) screen mutex.
namespace {
thread_local bool tlInsideSubAgent = false;
thread_local bool tlInsideUiSubAgent = false;

// ---- active container registry (used by <team/> / <wait name=.../>) ----
std::mutex g_activeMutex;
AgentContainer* g_activeContainer = nullptr;

std::string regionToString(const RectI& r) {
    if (r.empty()) return std::string();
    char buf[96];
    snprintf(buf, sizeof(buf), "%d,%d,%d,%d", r.x, r.y, r.w, r.h);
    return buf;
}

// Role -> config route mapping (overridable per role with option route_role_<role>).
std::string defaultModelTaskForRole(const Config& config, const std::string& role) {
    const std::string r = toLower(trim(role));
    std::string task = "chat";
    if (r == "planner" || r == "lead" || r == "plan")
        task = "planner";
    else if (r == "recon" || r == "sight" || r == "captcha" || r == "captcha-reader" ||
             r == "scout" || r == "observer" || r == "reconnaissance")
        task = "recon";
    else if (r == "fighter" || r == "combat" || r == "fight" || r == "attacker" ||
             r == "combatant")
        task = "fighter";
    else if (r == "driver" || r == "input" || r == "inputs" || r == "mover" || r == "pilot")
        task = "chat";
    else if (r == "synthesizer" || r == "synth" || r == "judge" || r == "arbiter")
        task = "synth";
    const std::string override = config.optStr("route_role_" + r, "");
    if (!override.empty()) task = override;
    return task;
}

AgentOptions subAgentOptions(const Config& config, const std::string& role,
                             const std::string& modelTask) {
    AgentOptions options;
    const AgentConfig& ac = config.agent();
    options.maxSteps = ac.maxSteps;   // 0 = unlimited (same as the parent run)
    options.maxTokens = ac.maxTokens;
    options.maxRunSeconds = ac.maxRunSeconds;
    options.gameMode = ac.gameMode;
    options.dryRun = ac.dryRun;
    options.autoVerify = ac.autoVerify;
    options.useLocalVision = ac.useLocalVision;
    options.useGrounding = ac.useGrounding;
    options.retriesPerAction = ac.retriesPerAction;
    options.historyTokenBudget = ac.historyTokenBudget;
    options.role = role;
    options.modelTask = modelTask.empty() ? "chat" : modelTask;
    // Sub-agents follow the same model-capability profile as their parent
    // ("local" = compact prompt for small local models).
    const std::string profile = toLower(trim(config.optStr("profile", "default")));
    options.profile = profile.empty() ? "default" : profile;
    return options;
}

ToolPolicy policyFromConfig(const Config& config) {
    ToolPolicy policy;
    // One mode decides what the run may do; the legacy booleans below are kept as an
    // additive restriction for existing config files and Studio panels.
    const std::string modeText = config.optStr("permission_mode", "");
    if (!modeText.empty() && !parsePermissionMode(modeText, &policy.mode))
        policy.mode = defaultPermissionMode();
    const std::string denied = config.optStr("deny_tools", "");
    for (auto& raw : split(denied, ',')) {
        const std::string name = toLower(trim(raw));
        if (!name.empty()) policy.denied.insert(name);
    }
    policy.allowUi = config.optBool("allow_ui", policy.allowUi);
    policy.allowShell = config.optBool("allow_shell", policy.allowShell);
    policy.allowFileWrite = config.optBool("allow_file_write", policy.allowFileWrite);
    policy.requireApprovalForUi = config.optBool("require_approval_ui", policy.requireApprovalForUi);
    policy.requireApprovalForShell =
        config.optBool("require_approval_shell", policy.requireApprovalForShell);
    return policy;
}

std::shared_ptr<AgentRuntime> makeSubRuntime(const Config& config, ToolRegistry& tools,
                                             VisionEngine* vision, AgentContainer* container,
                                             const std::string& name, const std::string& role,
                                             const AgentRuntime::ChatFn& chatHook,
                                             const AgentRuntime::AskFn& askHook,
                                             const AgentRuntime::PermissionAskFn& permissionAskHook) {
    auto runtime = std::make_shared<AgentRuntime>(config, tools, vision);
    runtime->toolContext().agentName = name;
    runtime->toolContext().agentRole = role;
    runtime->toolContext().policy = policyFromConfig(config);
    runtime->toolContext().bus = &container->bus();
    runtime->toolContext().config = &config;
    if (chatHook) runtime->setChatHook(chatHook);
    if (askHook) runtime->setAskHook(askHook);
    if (permissionAskHook) runtime->setPermissionAskHook(permissionAskHook);
    runtime->setSpawnHook([container](const std::string& n, const std::string& r,
                                      const std::string& g, bool ui) {
        return container->spawn(n, r, g, ui);
    });
    runtime->setDelegateHook(
        [container](const std::string& n, const std::string& task) { return container->delegate(n, task); });
    return runtime;
}

// Joins one entry's worker thread. Caller must not hold container mutex_.
template <typename EntryT>
bool joinEntryThread(EntryT* entry, std::thread::id self) {
    std::lock_guard<std::mutex> life(entry->lifeMutex);
    if (!entry->thread.joinable()) return false;
    if (entry->thread.get_id() == self) return false;  // never join ourselves
    entry->thread.join();
    return true;
}
}  // namespace

// ------------------------------ entry ------------------------------
struct AgentContainer::Entry {
    std::string name;
    std::string role;
    std::string goal;          // clean goal (focus marker stripped / re-added on spawn)
    std::string modelTask;     // config route
    RectI region;              // focus observation region (empty = whole screen)
    bool ui = false;
    std::shared_ptr<AgentRuntime> runtime;
    std::thread thread;
    std::mutex lifeMutex;      // guards thread start/join
    std::atomic<bool> stopIntent{false};
    std::atomic<bool> cancelIntent{false};
    std::atomic<bool> busy{false};
    AgentState state = AgentState::Idle;
    std::string result;
    std::string lastReport;
    int messages = 0;
    double startedMs = 0;
    double finishedMs = 0;
};

namespace {

// Builds the sub-agent goal: clean task + explicit focus-region instruction.
std::string buildSubGoal(const std::string& cleanGoal, const RectI& region) {
    if (region.empty()) return cleanGoal;
    std::ostringstream os;
    os << cleanGoal << "\n\n[观察区域] focus region=" << regionToString(region)
       << "：你的 <see/>、<describe/>、<watch/>、<vlm/>、<find/> 不带 region 参数时默认只看这块区域。"
          "需要看区域外的内容时，必须在正文里说明理由；其余区域交给队友，不要把整屏都自己看。";
    return os.str();
}

// Runs one sub-agent task on its own thread. UI agents are serialised behind the
// container screen mutex; text-only agents run in parallel. The Entry pointer stays
// valid because the container never erases entries and joins every thread before
// destroying them.
template <typename EntryT>
void startSubAgentThread(AgentContainer* container, EntryT* entry, const std::string& goal,
                         const AgentOptions& options, std::mutex* mutex, std::mutex* screenMutex,
                         bool screenLockEnabled) {
    std::lock_guard<std::mutex> life(entry->lifeMutex);
    entry->thread = std::thread([container, entry, goal, options, mutex, screenMutex,
                                 screenLockEnabled]() {
        (void)container;
        tlInsideSubAgent = true;
        tlInsideUiSubAgent = entry->ui;
        setThreadFocusRegion(entry->region);
        {
            std::lock_guard<std::mutex> lock(*mutex);
            if (entry->stopIntent.load()) {
                entry->state = AgentState::Stopped;
                entry->result = "未开始就被停止";
                entry->finishedMs = wallClockMs();
                entry->busy = false;
                tlInsideSubAgent = false;
                return;
            }
            entry->state = AgentState::Running;
            entry->busy = true;
            entry->startedMs = wallClockMs();
            entry->finishedMs = 0;
            entry->result.clear();
        }
        PC_LOGI("agent", "子 Agent[%s] 开始 role=%s model=%s ui=%d goal=%s", entry->name.c_str(),
                entry->role.c_str(), entry->modelTask.c_str(), entry->ui ? 1 : 0, goal.c_str());
        AgentRunResult run;
        if (entry->ui && screenLockEnabled) {
            std::lock_guard<std::mutex> screen(*screenMutex);
            if (entry->stopIntent.load()) {
                std::lock_guard<std::mutex> lock(*mutex);
                entry->state = AgentState::Stopped;
                entry->result = "等待屏幕锁时被停止";
                entry->finishedMs = wallClockMs();
                entry->busy = false;
                tlInsideSubAgent = false;
                return;
            }
            run = entry->runtime->run(goal, options);
        } else {
            run = entry->runtime->run(goal, options);
        }
        {
            std::lock_guard<std::mutex> lock(*mutex);
            entry->state = run.state;
            entry->result = run.summary;
            entry->finishedMs = wallClockMs();
            entry->busy = false;
            if (!run.summary.empty()) entry->lastReport = run.summary;
        }
        // Team lifecycle event: the Studio Team panel shows spawn/report traffic.
        if (container) {
            std::ostringstream rep;
            rep << "[report] state=" << agentStateName(run.state) << " steps=" << run.steps
                << " tools=" << run.toolCalls;
            if (!run.summary.empty()) rep << " 结果: " << utf8Truncate(run.summary, 200);
            container->bus().logEvent(entry->name, "planner", rep.str());
        }
        PC_LOGI("agent", "子 Agent[%s] 结束 state=%s steps=%d", entry->name.c_str(),
                agentStateName(run.state), run.steps);
        tlInsideSubAgent = false;
        tlInsideUiSubAgent = false;
    });
}

}  // namespace

// ------------------------------ lifecycle ------------------------------
AgentContainer::AgentContainer(const Config& config, ToolRegistry& tools, VisionEngine* vision)
    : config_(config), tools_(tools), vision_(vision) {
    // 0 = unlimited: the model creates as many sub-agents as the task needs.
    maxSubAgents_ = config_.agent().maxTeamAgents;
    registerActiveContainer(this);
}

AgentContainer::~AgentContainer() {
    unregisterActiveContainer(this);
    requestStopAll();
    joinAll();
}

std::string AgentContainer::spawn(const std::string& name, const std::string& role,
                                  const std::string& goal, bool ui, RectI region,
                                  const std::string& modelTask) {
    const std::string key = name.empty() ? "sub" : name;
    // A goal may carry "[focus region=...; model=...]" when produced by <spawn>.
    std::string cleanGoal = goal;
    std::string markerModel;
    RectI markerRegion;
    if (parseFocusMarker(goal, &markerRegion, &markerModel, &cleanGoal)) {
        if (region.empty()) region = markerRegion;
        if (modelTask.empty()) markerModel = markerModel;
    }
    const std::string effectiveRole = role.empty() ? "worker" : role;
    const std::string effectiveModel = !modelTask.empty()
                                           ? modelTask
                                           : (!markerModel.empty()
                                                  ? markerModel
                                                  : defaultModelTaskForRole(config_, effectiveRole));

    std::shared_ptr<Entry> entry;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = agents_.find(key);
        if (it != agents_.end())
            return "提示: 子 Agent \"" + key +
                   "\" 已存在（用 <delegate to=\"" + key +
                   "\">新任务</delegate> 派活，或换一个名字）。";
        if (maxSubAgents_ > 0 && (int)agents_.size() >= maxSubAgents_)
            return "拒绝: 子 Agent 数量已达用户设置的上限 " + std::to_string(maxSubAgents_) +
                   "，请复用已有子 Agent（<delegate>）或把设置里的 max_team_agents 调大"
                   "（0 = 不限制）。";
        entry = std::make_shared<Entry>();
        entry->name = key;
        entry->role = effectiveRole;
        entry->goal = cleanGoal;
        entry->modelTask = effectiveModel;
        entry->region = region;
        entry->ui = ui;
        entry->state = AgentState::Running;  // set before the thread starts (join() safety)
        entry->busy = true;
        entry->runtime = makeSubRuntime(config_, tools_, vision_, this, entry->name, entry->role,
                                        chatHook_, askHook_, permissionAskHook_);
        // Keep bus inbox registered early so team broadcasts reach this agent.
        bus_.take(key, 0);
        agents_[key] = entry;
    }
    // Stream the agent's reports into the entry so <team/>/<wait> can show progress.
    {
        Entry* raw = entry.get();
        std::mutex* m = &mutex_;
        entry->runtime->callbacks().onMessage = [raw, m](const std::string& role2,
                                                         const std::string& text) {
            std::lock_guard<std::mutex> lock(*m);
            raw->messages++;
            if (role2 == "assistant" && !text.empty()) {
                raw->lastReport = text.size() > 240 ? utf8Truncate(text, 240) : text;
            }
        };
    }
    AgentOptions options = subAgentOptions(config_, entry->role, entry->modelTask);
    options.cancelFlag = &entry->cancelIntent;
    startSubAgentThread(this, entry.get(), buildSubGoal(cleanGoal, region), options, &mutex_,
                        &screenMutex_, screenLockEnabled_);
    {
        std::ostringstream ev;
        ev << "[spawn] role=" << entry->role << " model=" << entry->modelTask
           << " ui=" << (ui ? 1 : 0);
        if (!region.empty()) ev << " region=" << regionToString(region);
        ev << " goal=" << utf8Truncate(cleanGoal, 160);
        bus_.logEvent("planner", key, ev.str());
    }
    std::ostringstream os;
    os << "已创建子 Agent \"" << key << "\"（role=" << entry->role << "，model=" << entry->modelTask
       << "，ui=" << (ui ? 1 : 0) << (region.empty() ? "" : "，region=" + regionToString(region))
       << "），后台任务已启动。";
    if (region.empty())
        os << "提示: 想让它只看某块屏幕，spawn 时加 region=\"x,y,w,h\"。";
    os << "用 <wait name=\"" << key << "\" timeout=\"20000\"/> 等结果，或 <send to=\"" << key
       << "\" .../> 沟通。";
    PC_LOGI("agent", "spawn 子 Agent[%s] role=%s model=%s ui=%d region=%s", key.c_str(),
            entry->role.c_str(), entry->modelTask.c_str(), ui ? 1 : 0,
            regionToString(region).c_str());
    return os.str();
}

std::string AgentContainer::delegate(const std::string& name, const std::string& task) {
    std::shared_ptr<Entry> entry;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = agents_.find(name);
        if (it == agents_.end())
            return "错误: 没有名为 \"" + name + "\" 的子 Agent（先用 <spawn name=\"" + name +
                   "\">...</spawn> 创建）。";
        entry = it->second;
    }
    joinEntryThread(entry.get(), std::this_thread::get_id());
    if (tlInsideUiSubAgent && entry->ui) {
        return "错误: 你是 UI 子 Agent，正在独占屏幕锁；同步等待另一个 UI 子 Agent 会死锁。"
               "请改为 delegate 给纯文本子 Agent（ui=\"false\"），或由主 Agent 统一调度。";
    }
    std::string cleanTask = task;
    std::string markerModel;
    RectI markerRegion;
    parseFocusMarker(task, &markerRegion, &markerModel, &cleanTask);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (markerRegion.empty()) markerRegion = entry->region;
        if (!markerModel.empty()) entry->modelTask = markerModel;
        entry->goal = cleanTask;
        entry->stopIntent = false;
        entry->state = AgentState::Running;
        entry->busy = true;
        entry->finishedMs = 0;
        entry->result.clear();
    }
    PC_LOGI("agent", "delegate 子 Agent[%s] task=%s", name.c_str(), cleanTask.c_str());
    bus_.logEvent("planner", name, "[delegate] " + utf8Truncate(cleanTask, 160));
    AgentOptions options = subAgentOptions(config_, entry->role, entry->modelTask);
    options.cancelFlag = &entry->cancelIntent;
    startSubAgentThread(this, entry.get(), buildSubGoal(cleanTask, markerRegion), options, &mutex_,
                        &screenMutex_, screenLockEnabled_);
    joinEntryThread(entry.get(), std::this_thread::get_id());

    std::lock_guard<std::mutex> lock(mutex_);
    std::ostringstream os;
    os << "子 Agent \"" << entry->name << "\"（" << entry->role << "，model=" << entry->modelTask
       << "，ui=" << (entry->ui ? 1 : 0) << "）任务完成: state=" << agentStateName(entry->state);
    if (entry->finishedMs > 0 && entry->startedMs > 0)
        os << " 用时=" << (int)(entry->finishedMs - entry->startedMs) << "ms";
    os << "\n结果: " << (entry->result.empty() ? "(无结果)" : entry->result);
    return os.str();
}

bool AgentContainer::join(const std::string& name, int timeoutMs) {
    std::shared_ptr<Entry> entry;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = agents_.find(name);
        if (it == agents_.end()) return false;
        entry = it->second;
    }
    const double t0 = nowMs();
    const int waitMs = timeoutMs > 0 ? timeoutMs : 30000;
    for (;;) {
        bool finished = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            finished = entry->state != AgentState::Running && !entry->busy.load();
        }
        if (finished) {
            joinEntryThread(entry.get(), std::this_thread::get_id());
            return true;
        }
        if (nowMs() - t0 >= (double)waitMs) return false;
        sleepMs(10);
    }
}

void AgentContainer::joinAll() {
    const std::thread::id self = std::this_thread::get_id();
    // Sub-agents can spawn more sub-agents while we wait, so loop until a full
    // pass joins nothing (bounded to avoid pathological spawning).
    for (int round = 0; round < 100; round++) {
        std::vector<std::shared_ptr<Entry>> entries;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& kv : agents_) entries.push_back(kv.second);
        }
        bool joinedAny = false;
        for (auto& e : entries) joinedAny = joinEntryThread(e.get(), self) || joinedAny;
        if (!joinedAny) break;
    }
}

void AgentContainer::cancel(const std::string& name) {
    std::shared_ptr<Entry> entry;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = agents_.find(name);
        if (it == agents_.end()) return;
        entry = it->second;
    }
    entry->cancelIntent = true;
    if (entry->runtime) entry->runtime->requestCancel();
    bus_.logEvent("planner", "[cancel]", "[cancel] 取消子 Agent " + name);
}

void AgentContainer::cancelAll() {
    size_t count = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& kv : agents_) {
            kv.second->cancelIntent = true;
            if (kv.second->runtime) kv.second->runtime->requestCancel();
            count++;
        }
    }
    if (count > 0)
        bus_.logEvent("planner", "[cancel]",
                      "[cancel] 取消所有子 Agent（" + std::to_string(count) + " 个）");
}

void AgentContainer::requestStopAll() {
    size_t count = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& kv : agents_) {
            kv.second->stopIntent = true;
            if (kv.second->runtime) kv.second->runtime->requestStop();
            count++;
        }
    }
    if (count > 0) bus_.logEvent("planner", "[team]", "[team] 请求停止所有子 Agent（" +
                                                       std::to_string(count) + " 个）");
}

std::vector<SubAgentInfo> AgentContainer::list() const {
    std::vector<SubAgentInfo> out;
    std::lock_guard<std::mutex> lock(mutex_);
    out.reserve(agents_.size());
    for (auto& kv : agents_) {
        const Entry& e = *kv.second;
        SubAgentInfo info;
        info.name = e.name;
        info.role = e.role;
        info.goal = e.goal;
        info.ui = e.ui;
        info.busy = e.busy.load();
        info.state = e.state;
        info.modelTask = e.modelTask;
        info.region = e.region;
        info.messages = e.messages;
        info.lastReport = e.lastReport;
        info.result = e.result;
        info.startedMs = e.startedMs;
        info.finishedMs = e.finishedMs;
        out.push_back(std::move(info));
    }
    return out;
}

std::string AgentContainer::report() const {
    std::vector<SubAgentInfo> agents;
    int maxSub = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        maxSub = maxSubAgents_;
        agents.reserve(agents_.size());
        for (auto& kv : agents_) {
            const Entry& e = *kv.second;
            SubAgentInfo info;
            info.name = e.name;
            info.role = e.role;
            info.goal = e.goal;
            info.ui = e.ui;
            info.busy = e.busy.load();
            info.state = e.state;
            info.modelTask = e.modelTask;
            info.region = e.region;
            info.messages = e.messages;
            info.lastReport = e.lastReport;
            info.result = e.result;
            info.startedMs = e.startedMs;
            info.finishedMs = e.finishedMs;
            agents.push_back(std::move(info));
        }
    }
    std::ostringstream os;
    os << "== 子 Agent 报告（" << agents.size() << "/"
       << (maxSub > 0 ? std::to_string(maxSub) : std::string("∞")) << "）==\n";
    if (agents.empty()) {
        os << "（本次没有创建子 Agent）\n";
        return os.str();
    }
    for (auto& a : agents) {
        os << "- [" << a.name << "] role=" << a.role
           << " model=" << (a.modelTask.empty() ? "?" : a.modelTask)
           << " ui=" << (a.ui ? 1 : 0) << " state=" << agentStateName(a.state)
           << (a.busy ? " (busy)" : "");
        if (a.finishedMs > 0 && a.startedMs > 0)
            os << " 用时=" << (int)(a.finishedMs - a.startedMs) << "ms";
        if (!a.region.empty()) os << " region=" << regionToString(a.region);
        os << " 消息=" << a.messages;
        os << "\n  目标: " << (a.goal.size() > 160 ? utf8Truncate(a.goal, 160) : a.goal) << "\n";
        if (!a.lastReport.empty() && a.lastReport != a.result)
            os << "  最近报告: " << (a.lastReport.size() > 200 ? utf8Truncate(a.lastReport, 200) : a.lastReport)
               << "\n";
        if (!a.result.empty())
            os << "  结果: " << (a.result.size() > 240 ? utf8Truncate(a.result, 240) : a.result) << "\n";
    }
    const std::vector<BusMessage> traffic = bus_.log(12);
    if (!traffic.empty()) {
        os << "  最近总线消息:\n";
        for (auto& m : traffic)
            os << "    " << m.from << (m.to.empty() ? " -> (广播)" : " -> " + m.to) << ": "
               << (m.text.size() > 100 ? utf8Truncate(m.text, 100) : m.text) << "\n";
    }
    return os.str();
}

// ------------------------------ active container registry ------------------------------
void registerActiveContainer(AgentContainer* container) {
    std::lock_guard<std::mutex> lock(g_activeMutex);
    g_activeContainer = container;
}

void unregisterActiveContainer(AgentContainer* container) {
    std::lock_guard<std::mutex> lock(g_activeMutex);
    if (g_activeContainer == container) g_activeContainer = nullptr;
}

AgentContainer* activeContainer() {
    std::lock_guard<std::mutex> lock(g_activeMutex);
    return g_activeContainer;
}

}  // namespace pc
