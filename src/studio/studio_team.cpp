// paperclip/src/studio/studio_team.cpp
// Multi-agent team + VLM workbench: AgentBus timeline, shared blackboard, VLM
// query history, agent roster/detail and model routing.
#include "studio_team.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "json.hpp"

#include "paperclip/agent/settings.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/vision/engine.h"
#include "paperclip/vision/vlm.h"

#include "studio_chat.h"
#include "studio_theme.h"
#include "studio_ui.h"

using nlohmann::json;

namespace pc {
namespace {

double teamNowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

std::string teamEnv(const char* name) {
    std::wstring wide = utf8ToWide(name);
    wchar_t buffer[512] = {0};
    DWORD len = GetEnvironmentVariableW(wide.c_str(), buffer, 512);
    if (len == 0 || len >= 512) return std::string();
    return wideToUtf8(std::wstring(buffer, len));
}

// ------------------------------------------------- optional engine APIs ----
template <typename T, typename = void>
struct HasBusMember : std::false_type {};
template <typename T>
struct HasBusMember<T, std::void_t<decltype(std::declval<T&>().bus())>> : std::true_type {};

template <typename T, typename = void>
struct HasRegionField : std::false_type {};
template <typename T>
struct HasRegionField<T, std::void_t<decltype(std::declval<T&>().region)>> : std::true_type {};

template <typename T, typename = void>
struct HasModelTaskField : std::false_type {};
template <typename T>
struct HasModelTaskField<T, std::void_t<decltype(std::declval<T&>().modelTask)>>
    : std::true_type {};

template <typename T, typename = void>
struct HasMessagesField : std::false_type {};
template <typename T>
struct HasMessagesField<T, std::void_t<decltype(std::declval<T&>().messages)>> : std::true_type {};

template <typename T, typename = void>
struct HasLastReportField : std::false_type {};
template <typename T>
struct HasLastReportField<T, std::void_t<decltype(std::declval<T&>().lastReport)>>
    : std::true_type {};

template <typename T, typename = void>
struct HasBusyField : std::false_type {};
template <typename T>
struct HasBusyField<T, std::void_t<decltype(std::declval<T&>().busy)>> : std::true_type {};

template <typename Fn>
void callWithBus(AgentContainer& container, Fn fn) {
    if constexpr (HasBusMember<AgentContainer>::value) {
        using Ret = std::remove_reference_t<decltype(container.bus())>;
        if constexpr (std::is_pointer_v<Ret>) {
            auto* ptr = container.bus();
            if (ptr != nullptr) fn(*ptr);
        } else {
            fn(container.bus());
        }
    }
}

RectI infoRegion(const SubAgentInfo& info) {
    if constexpr (HasRegionField<SubAgentInfo>::value) return info.region;
    return RectI();
}
std::string infoModelTask(const SubAgentInfo& info) {
    if constexpr (HasModelTaskField<SubAgentInfo>::value) return info.modelTask;
    return std::string();
}
int infoMessages(const SubAgentInfo& info) {
    if constexpr (HasMessagesField<SubAgentInfo>::value) return (int)info.messages;
    return 0;
}
std::string infoLastReport(const SubAgentInfo& info) {
    if constexpr (HasLastReportField<SubAgentInfo>::value) return info.lastReport;
    return std::string();
}
bool infoBusy(const SubAgentInfo& info) {
    if constexpr (HasBusyField<SubAgentInfo>::value) return info.busy;
    return info.state == AgentState::Running;
}

// -------------------------------------------------------------- helpers ----
std::string clockShort(double epochMs) {
    std::string full = clockString(epochMs);
    return full.size() >= 8 ? full.substr(0, 8) : full;
}

ImU32 senderColor(const std::string& from) {
    static const ImU32 palette[] = {IM_COL32(76, 141, 255, 255),  IM_COL32(34, 211, 238, 255),
                                    IM_COL32(52, 211, 153, 255),  IM_COL32(251, 191, 36, 255),
                                    IM_COL32(248, 113, 113, 255), IM_COL32(190, 140, 255, 255)};
    if (from.empty()) return theme::kTextDim;
    unsigned hash = 2166136261u;
    for (char c : from) hash = (hash ^ (unsigned char)c) * 16777619u;
    return palette[hash % (sizeof(palette) / sizeof(palette[0]))];
}

ImU32 roleBadgeColor(const std::string& role) {
    std::string lowered = toLower(role);
    if (lowered.find("plan") != std::string::npos) return theme::kPrimary;
    if (lowered.find("recon") != std::string::npos) return theme::kAccent;
    if (lowered.find("fighter") != std::string::npos || lowered.find("combat") != std::string::npos)
        return theme::kDanger;
    if (lowered.find("input") != std::string::npos) return theme::kSuccess;
    if (lowered.find("synth") != std::string::npos || lowered.find("vlm") != std::string::npos)
        return IM_COL32(190, 140, 255, 255);
    return theme::kWarn;
}

ImU32 stateColor(AgentState state) {
    switch (state) {
        case AgentState::Running: return theme::kAccent;
        case AgentState::Done: return theme::kSuccess;
        case AgentState::Failed: return theme::kDanger;
        case AgentState::Stopped: return theme::kWarn;
        default: return theme::kTextFaint;
    }
}

RectI parseRegion(const std::string& text) {
    int x = 0, y = 0, w = 0, h = 0;
    if (sscanf(text.c_str(), "%d,%d,%d,%d", &x, &y, &w, &h) == 4) return RectI(x, y, w, h);
    if (sscanf(text.c_str(), "(%d,%d,%d,%d)", &x, &y, &w, &h) == 4) return RectI(x, y, w, h);
    if (sscanf(text.c_str(), "%d %d %d %d", &x, &y, &w, &h) == 4) return RectI(x, y, w, h);
    return RectI();
}

std::string toolArg(const ToolCall& call, const char* key) {
    auto it = call.args.find(key);
    return it == call.args.end() ? std::string() : it->second;
}

void appendBusLocked(StudioTeam& team, const std::string& from, const std::string& to,
                     const std::string& text, double tMs) {
    if (trim(text).empty()) return;
    team.bus.push_back(TeamBusLine{from, to, text, tMs > 0 ? tMs : wallClockMs()});
    while ((int)team.bus.size() > team.maxBusLines) team.bus.erase(team.bus.begin());
}

void appendBoardLocked(StudioTeam& team, const std::string& key, const std::string& value,
                       const std::string& owner, double tMs) {
    if (key.empty()) return;
    for (TeamBoardRow& row : team.board) {
        if (row.key == key) {
            row.value = value;
            row.owner = owner;
            row.updatedMs = tMs > 0 ? tMs : wallClockMs();
            return;
        }
    }
    team.board.push_back(TeamBoardRow{key, value, owner, tMs > 0 ? tMs : wallClockMs()});
    if (team.board.size() > 200) team.board.erase(team.board.begin());
}

}  // namespace

StudioTeam& studioTeam() {
    static StudioTeam team;
    return team;
}

// --------------------------------------------------------------- status ----
bool studioTeamVlmStatus(StudioApp& app, std::string* model, std::string* whyNot) {
    const ModelConfig* routed = app.config().route("vision");
    const ModelConfig* any = app.config().anyVision();
    const ModelConfig* use = nullptr;
    if (routed != nullptr && routed->vision) use = routed;
    else if (any != nullptr) use = any;
    if (use == nullptr) {
        if (model) model->clear();
        if (whyNot) {
            if (routed != nullptr)
                *whyNot = "route vision 指向的模型不是多模态（vision=false）";
            else
                *whyNot = "Public/config.txt 未配置 vision 模型（走本地视觉回退）";
        }
        return false;
    }
    if (model) *model = use->model.empty() ? use->name : use->model;
    std::string clientWhy;
    VisionModelClient client(app.config(), app.visionOrNull());
    if (client.available(&clientWhy)) {
        if (whyNot) whyNot->clear();
        return true;
    }
    if (whyNot) *whyNot = clientWhy.empty() ? "VisionModelClient 不可用" : clientWhy;
    return false;
}

int studioTeamRunningCount() {
    StudioTeam& team = studioTeam();
    std::lock_guard<std::mutex> lock(team.mutex);
    int running = 0;
    for (const TeamAgent& agent : team.agents)
        if (agent.state == AgentState::Running) ++running;
    return running;
}

// ---------------------------------------------------------------- feeds ----
void studioTeamOnToolCall(const ToolCall& call, const ToolResult& result) {
    StudioTeam& team = studioTeam();
    const std::string name = call.name;
    const double now = wallClockMs();
    std::lock_guard<std::mutex> lock(team.mutex);
    if (name == "send") {
        std::string from = toolArg(call, "from");
        std::string to = toolArg(call, "to");
        std::string text = toolArg(call, "text");
        if (text.empty()) text = call.body;
        if (!team.usingRealBus) appendBusLocked(team, from.empty() ? "agent" : from, to, text, now);
    } else if (name == "board_set") {
        std::string key = toolArg(call, "key");
        std::string value = toolArg(call, "value");
        if (value.empty()) value = call.body;
        std::string owner = toolArg(call, "owner");
        if (!team.usingRealBus)
            appendBoardLocked(team, key, value, owner.empty() ? "agent" : owner, now);
    } else if (name == "spawn") {
        std::string agentName = toolArg(call, "name");
        std::string role = toolArg(call, "role");
        std::string region = toolArg(call, "region");
        TeamAgent agent;
        agent.name = agentName.empty() ? "sub-agent" : agentName;
        agent.role = role.empty() ? "recon" : role;
        agent.goal = toolArg(call, "goal");
        agent.region = parseRegion(region);
        agent.modelTask = toolArg(call, "model");
        agent.state = result.ok ? AgentState::Running : AgentState::Failed;
        agent.startedMs = now;
        bool exists = false;
        for (TeamAgent& existing : team.agents)
            if (existing.name == agent.name) exists = true;
        if (!exists) team.agents.push_back(agent);
    } else if (name == "vlm") {
        TeamVlmRecord record;
        record.tMs = now;
        record.agent = toolArg(call, "agent");
        record.prompt = toolArg(call, "prompt");
        if (record.prompt.empty()) record.prompt = call.body;
        record.region = parseRegion(toolArg(call, "region"));
        record.answer = result.observation;
        record.ok = result.ok;
        if (!result.dataJson.empty()) {
            try {
                json data = json::parse(result.dataJson);
                record.model = data.value("model", std::string());
                record.latencyMs = data.value("latency_ms", 0.0);
                record.promptTokens = data.value("prompt_tokens", 0);
                record.completionTokens = data.value("completion_tokens", 0);
                record.localFallback = data.value("local_fallback", false);
                if (data.contains("region") && data["region"].is_string()) {
                    RectI region = parseRegion(data["region"].get<std::string>());
                    if (!region.empty()) record.region = region;
                }
            } catch (...) {
            }
        }
        if (record.model.empty()) record.model = record.localFallback ? "local" : "vlm";
        team.vlm.push_back(record);
        while ((int)team.vlm.size() > team.maxVlmRecords) team.vlm.erase(team.vlm.begin());
    }
}

// ------------------------------------------------------------- refresh ----
void studioTeamRefresh(StudioApp& app) {
    StudioTeam& team = studioTeam();
    double now = teamNowMs();
    if (now - team.lastRefreshMs < 150.0) return;
    team.lastRefreshMs = now;

    std::string vlmModel;
    std::string vlmWhyNot;
    bool vlmAvailable = studioTeamVlmStatus(app, &vlmModel, &vlmWhyNot);

    StudioChat& chat = studioChat();
    std::lock_guard<std::mutex> lock(team.mutex);
    team.vlmAvailable = vlmAvailable;
    team.vlmModel = vlmModel;
    team.vlmWhyNot = vlmWhyNot;

    if (!chat.container) return;
    std::vector<SubAgentInfo> infos = chat.container->list();
    std::vector<TeamAgent> merged;
    for (const SubAgentInfo& info : infos) {
        TeamAgent agent;
        agent.name = info.name;
        agent.role = info.role;
        agent.goal = info.goal;
        agent.state = info.state;
        agent.region = infoRegion(info);
        agent.modelTask = infoModelTask(info);
        agent.messages = infoMessages(info);
        agent.lastReport = infoLastReport(info);
        agent.busy = infoBusy(info);
        agent.ui = info.ui;
        agent.startedMs = info.startedMs;
        agent.finishedMs = info.finishedMs;
        if (agent.lastReport.empty()) agent.lastReport = info.result;
        merged.push_back(std::move(agent));
    }
    callWithBus(*chat.container, [&](AgentBus& bus) {
        team.usingRealBus = true;
        std::vector<BusMessage> lines = bus.log(team.maxBusLines);
        // Until the real bus carries traffic keep the demo/echo timeline visible.
        if (!lines.empty()) {
            team.bus.clear();
            for (const BusMessage& message : lines)
                team.bus.push_back(
                    TeamBusLine{message.from, message.to, message.text, message.tMs});
        }
        std::vector<BoardEntry> board = bus.boardList();
        if (!board.empty()) {
            team.board.clear();
            for (const BoardEntry& entry : board)
                team.board.push_back(
                    TeamBoardRow{entry.key, entry.value, entry.owner, entry.updatedMs});
        }
        for (TeamAgent& agent : merged) {
            if (agent.messages <= 0) agent.messages = (int)bus.pending(agent.name);
        }
    });
    if (!merged.empty()) team.agents = std::move(merged);
}

// ------------------------------------------------------------ demo data ----
void studioTeamAddAgent(const std::string& name, const std::string& role,
                        const std::string& goal, bool ui) {
    StudioTeam& team = studioTeam();
    std::lock_guard<std::mutex> lock(team.mutex);
    for (const TeamAgent& agent : team.agents)
        if (agent.name == name) return;
    TeamAgent agent;
    agent.name = name;
    agent.role = role;
    agent.goal = goal;
    agent.ui = ui;
    agent.state = AgentState::Running;
    agent.startedMs = wallClockMs();
    agent.modelTask = role;
    team.agents.push_back(std::move(agent));
}

void studioTeamSeedDemo(StudioApp& app) {
    StudioTeam& team = studioTeam();
    if (team.demoSeeded) return;
    team.demoSeeded = true;
    (void)app;
    const double now = wallClockMs();
    std::lock_guard<std::mutex> lock(team.mutex);

    TeamAgent planner;
    planner.name = "planner";
    planner.role = "planner";
    planner.goal = "规划下一步：关闭高对比度并截屏验证";
    planner.modelTask = "planner";
    planner.state = AgentState::Running;
    planner.region = RectI(0, 0, 1920, 1080);
    planner.messages = 2;
    planner.busy = true;
    planner.startedMs = now - 84000;
    planner.lastReport = "已拆解为 3 步：1) 打开系统设置 2) 关闭高对比度 3) 截图确认。";
    team.agents.push_back(planner);

    TeamAgent recon = planner;
    recon.name = "recon1";
    recon.role = "recon";
    recon.goal = "监视左上角区域，报告 UIA 元素变化";
    recon.modelTask = "vision";
    recon.state = AgentState::Running;
    recon.region = RectI(0, 0, 960, 540);
    recon.messages = 1;
    recon.busy = true;
    recon.lastReport = "检测到设置窗口已打开（#12 window \"设置\"），当前选中「轻松使用」。";
    team.agents.push_back(recon);

    TeamAgent recon2 = recon;
    recon2.name = "recon2";
    recon2.goal = "监视右侧区域并识别验证码/提示文字";
    recon2.region = RectI(960, 0, 960, 540);
    recon2.state = AgentState::Done;
    recon2.busy = false;
    recon2.messages = 0;
    recon2.lastReport = "右上角无验证码；发现 toast「已关闭高对比度」，置信度 0.86。";
    team.agents.push_back(recon2);

    TeamAgent fighter = recon;
    fighter.name = "fighter1";
    fighter.role = "fighter";
    fighter.goal = "按 planner 指令执行点击/按键";
    fighter.modelTask = "fighter";
    fighter.state = AgentState::Idle;
    fighter.region = RectI(480, 240, 960, 540);
    fighter.busy = false;
    fighter.messages = 0;
    fighter.lastReport = "待命中，等待 planner 的下一步指令。";
    team.agents.push_back(fighter);
    team.selectedAgent = "recon1";
    // Only auto-open the transcript window when the probe asks for it (agents shot).
    team.showAgentDetail = teamEnv("PC_STUDIO_AGENT_WINDOW") == "1";

    appendBusLocked(team, "planner", "", "任务开始：关闭高对比度并截图确认（3 步）", now - 82000);
    appendBusLocked(team, "planner", "recon1", "监视左上角设置窗口，发现变化立即汇报",
                    now - 81000);
    appendBusLocked(team, "recon1", "planner", "设置窗口已打开，当前在「轻松使用」页",
                    now - 76000);
    appendBusLocked(team, "planner", "fighter1", "点击元素 #37 「高对比度」开关", now - 68000);
    appendBusLocked(team, "fighter1", "planner", "已点击 #37，验证：toggle=false（旧值 true）",
                    now - 64000);
    appendBusLocked(team, "recon2", "", "广播：右上角无验证码，没有拦截弹窗", now - 52000);
    appendBusLocked(team, "planner", "", "步骤 2/3 完成，开始截屏验证", now - 21000);
    appendBusLocked(team, "recon1", "", "左上角画面稳定，无新元素出现", now - 9000);

    appendBoardLocked(team, "plan.now", "关闭高对比度 → 截图验证", "planner", now - 80000);
    appendBoardLocked(team, "recon1.region", "设置窗口 #12 · 左上 (0,0,960,540)", "recon1",
                      now - 75000);
    appendBoardLocked(team, "settings.toggle", "高对比度 = false", "fighter1", now - 63000);
    appendBoardLocked(team, "captcha.answer", "无验证码", "recon2", now - 51000);
    appendBoardLocked(team, "team.status", "3 agents running, 1 idle", "planner", now - 8000);

    TeamVlmRecord first;
    first.tMs = now - 74000;
    first.agent = "recon1";
    first.prompt = "这个窗口当前在哪个设置页？只回答页面标题。";
    first.answer = "轻松使用（Ease of Access）";
    first.model = "qwen-vl-max";
    first.region = RectI(0, 0, 960, 540);
    first.latencyMs = 820;
    first.promptTokens = 312;
    first.completionTokens = 128;
    team.vlm.push_back(first);

    TeamVlmRecord second = first;
    second.tMs = now - 50000;
    second.agent = "recon2";
    second.prompt = "右上角是否有验证码或弹窗？只回答有/没有和内容。";
    second.answer = "没有。右上角只有一条 toast：「已关闭高对比度」。";
    second.region = RectI(960, 0, 960, 540);
    second.latencyMs = 640;
    second.promptTokens = 287;
    second.completionTokens = 96;
    team.vlm.push_back(second);

    TeamVlmRecord third = first;
    third.tMs = now - 18000;
    third.agent = "fighter1";
    third.prompt = "按钮 #37 现在是开还是关？";
    third.answer = "开关处于关闭状态（灰色圆点在左侧）。";
    third.model = "local(OCR+UIA 回退)";
    third.region = RectI(780, 300, 360, 220);
    third.latencyMs = 35;
    third.promptTokens = 0;
    third.completionTokens = 0;
    third.localFallback = true;
    team.vlm.push_back(third);

    PC_LOGI("studio", "team demo seeded: %d agents, %d bus lines, %d board keys, %d vlm",
            (int)team.agents.size(), (int)team.bus.size(), (int)team.board.size(),
            (int)team.vlm.size());
}

void studioTeamInit(StudioApp& app) {
    StudioTeam& team = studioTeam();
    std::lock_guard<std::mutex> lock(team.mutex);
    team.bus.clear();
    team.board.clear();
    team.vlm.clear();
    team.agents.clear();
    team.selectedAgent.clear();
    team.showAgentDetail = false;
    team.demoSeeded = false;
    team.usingRealBus = false;
    team.routesLoaded = false;
    team.routeDraft.clear();
    team.lastRefreshMs = 0;
    (void)app;
    PC_LOGI("studio", "team workbench ready");
}

void studioTeamShutdown(StudioApp& app) {
    (void)app;
    StudioTeam& team = studioTeam();
    std::lock_guard<std::mutex> lock(team.mutex);
    team.agents.clear();
    team.bus.clear();
    team.board.clear();
    team.vlm.clear();
}

// ================================================================ drawing ====
namespace {

void drawClearButton(const char* label, bool* clicked) {
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
    *clicked = ImGui::SmallButton(label);
    ImGui::PopStyleColor(2);
}

void drawBusSection(StudioTeam& team) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
    ImGui::BeginChild("##bus_lines", ImVec2(0.0f, 170.0f), ImGuiChildFlags_Border);
    if (team.bus.empty()) ImGui::TextDisabled("暂无总线消息（send/broadcast 会出现在这里）");
    for (const TeamBusLine& line : team.bus) {
        if (team.showBroadcastOnly && !line.to.empty()) continue;
        ImGui::PushFont(theme::fonts().mono);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        ImGui::TextUnformatted(clockShort(line.tMs).c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::SameLine(0.0f, 8.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(senderColor(line.from)));
        ImGui::TextUnformatted(line.from.c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine(0.0f, 4.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        ImGui::TextUnformatted(line.to.empty() ? "* broadcast" : ("-> " + line.to).c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine(0.0f, 8.0f);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(line.text.c_str());
        ImGui::PopTextWrapPos();
    }
    if (team.autoScrollBus && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f)
        ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

void drawBoardSection(StudioTeam& team) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
    ImGui::BeginChild("##board_rows", ImVec2(0.0f, 132.0f), ImGuiChildFlags_Border);
    if (team.board.empty()) ImGui::TextDisabled("黑板为空（board_set 会出现在这里）");
    for (const TeamBoardRow& row : team.board) {
        ImGui::PushFont(theme::fonts().mono);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kAccent));
        ImGui::TextUnformatted(row.key.c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::SameLine(0.0f, 8.0f);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(truncateUtf8(row.value, 220).c_str());
        ImGui::PopTextWrapPos();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        ImGui::Text("   %s · %s", row.owner.c_str(), clockShort(row.updatedMs).c_str());
        ImGui::PopStyleColor();
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

void drawVlmSection(StudioTeam& team) {
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
    ImGui::BeginChild("##vlm_records", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Border);
    if (team.vlm.empty()) ImGui::TextDisabled("暂无视觉查询记录（<vlm> 工具调用会出现在这里）");
    int index = 0;
    for (TeamVlmRecord& record : team.vlm) {
        ImGui::PushID(index++);
        ImU32 color = record.localFallback ? theme::kWarn : theme::kAccent;
        ImGui::PushFont(theme::fonts().mono);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(color));
        char header[256];
        snprintf(header, sizeof(header), "[VLM] %s  %.0fms  %d+%d tok%s",
                 record.model.empty() ? "local" : record.model.c_str(), record.latencyMs,
                 record.promptTokens, record.completionTokens,
                 record.localFallback ? "  (local fallback)" : "");
        ImGui::TextUnformatted(header);
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::SameLine(0.0f, 8.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        if (record.region.empty())
            ImGui::TextUnformatted("全屏");
        else
            ImGui::TextUnformatted(formatRect(record.region).c_str());
        ImGui::SameLine(0.0f, 8.0f);
        ImGui::TextUnformatted(clockShort(record.tMs).c_str());
        if (!record.agent.empty()) {
            ImGui::SameLine(0.0f, 8.0f);
            ImGui::TextUnformatted(("by " + record.agent).c_str());
        }
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(("prompt: " + truncateUtf8(record.prompt, 500)).c_str());
        ImGui::PopTextWrapPos();
        if (record.expanded) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kText));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(("answer: " + truncateUtf8(record.answer, 2000)).c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            if (record.answer.size() > 300 && ImGui::SmallButton("回答折叠")) record.expanded = false;
        } else {
            if (ImGui::SmallButton("回答展开")) record.expanded = true;
        }
        ImGui::PopStyleColor();
        ImGui::Separator();
        ImGui::PopID();
    }
    if (team.autoScrollVlm && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f)
        ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

}  // namespace

void drawTeamPanel(StudioApp& app) {
    StudioTeam& team = studioTeam();
    studioTeamRefresh(app);
    ImGui::PushFont(theme::fonts().title);
    ImGui::TextUnformatted("Team");
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::TextDisabled("多智能体总线 / 黑板 / 视觉查询");
    ImGui::SameLine(ImGui::GetContentRegionMax().x - 214.0f);
    std::string vlmModel;
    std::string vlmWhyNot;
    bool vlmOk = studioTeamVlmStatus(app, &vlmModel, &vlmWhyNot);
    if (vlmOk) {
        theme::pill(("VLM: " + vlmModel).c_str(), theme::kSuccess, "config route vision");
    } else {
        theme::pill("VLM: 未配置（本地回退）", theme::kWarn, vlmWhyNot.c_str());
    }
    theme::separatorY(4.0f);

    int running = 0;
    for (const TeamAgent& agent : team.agents)
        if (agent.state == AgentState::Running) ++running;
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::Text("团队 %d/%d  运行 %d  总线 %d 条  黑板 %d 键  视觉查询 %d 次",
                (int)team.agents.size(), 8, running, (int)team.bus.size(), (int)team.board.size(),
                (int)team.vlm.size());
    ImGui::PopStyleColor();

    if (sectionHeader("消息总线", true)) {
        bool clear = false;
        drawClearButton("清空显示", &clear);
        if (clear) {
            std::lock_guard<std::mutex> lock(team.mutex);
            team.bus.clear();
        }
        ImGui::SameLine(0.0f, 12.0f);
        ImGui::Checkbox("自动滚动", &team.autoScrollBus);
        ImGui::SameLine(0.0f, 12.0f);
        ImGui::Checkbox("仅广播", &team.showBroadcastOnly);
        drawBusSection(team);
    }
    if (sectionHeader("共享黑板", true)) {
        bool clear = false;
        drawClearButton("清空显示", &clear);
        if (clear) {
            std::lock_guard<std::mutex> lock(team.mutex);
            team.board.clear();
        }
        drawBoardSection(team);
    }
    if (sectionHeader("视觉查询记录", true)) {
        bool clear = false;
        drawClearButton("清空显示", &clear);
        if (clear) {
            std::lock_guard<std::mutex> lock(team.mutex);
            team.vlm.clear();
        }
        ImGui::SameLine(0.0f, 12.0f);
        ImGui::Checkbox("自动滚动", &team.autoScrollVlm);
        drawVlmSection(team);
    }
}

// ------------------------------------------------------------ agent rows ----
namespace {

void drawAgentRowImpl(StudioApp& app, const TeamAgent& agent, bool selected) {
    StudioTeam& team = studioTeam();
    ImGui::PushID(agent.name.c_str());
    ImVec2 pos = ImGui::GetCursorScreenPos();
    float width = ImGui::GetContentRegionAvail().x;
    float height = 54.0f;
    bool clicked = ImGui::InvisibleButton("##agent_row", ImVec2(width, height));
    bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (selected || hovered) {
        dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height),
                          selected ? theme::withAlpha(theme::kPrimary, theme::isLight() ? 36 : 66) : theme::kCardHover, 7.0f);
        if (selected)
            dl->AddRectFilled(pos, ImVec2(pos.x + 3.0f, pos.y + height), theme::kPrimary, 2.0f);
    }
    ImU32 dot = stateColor(agent.state);
    dl->AddCircleFilled(ImVec2(pos.x + 14.0f, pos.y + 16.0f), 4.0f, dot);
    ImFont* font = theme::fonts().body;
    dl->AddText(font, ImGui::GetFontSize(), ImVec2(pos.x + 24.0f, pos.y + 7.0f), theme::kText,
                agent.name.c_str());
    float nameWidth = font->CalcTextSizeA(ImGui::GetFontSize(), FLT_MAX, 0.0f,
                                          agent.name.c_str()).x;
    ImVec2 badgePos(pos.x + 30.0f + nameWidth, pos.y + 8.0f);
    const char* roleText = agent.role.empty() ? "agent" : agent.role.c_str();
    ImU32 badge = roleBadgeColor(agent.role);
    float badgeW = font->CalcTextSizeA(ImGui::GetFontSize() * 0.78f, FLT_MAX, 0.0f, roleText).x +
                   10.0f;
    dl->AddRectFilled(badgePos, ImVec2(badgePos.x + badgeW, badgePos.y + 15.0f),
                      theme::withAlpha(badge, 46), 4.0f);
    dl->AddText(font, ImGui::GetFontSize() * 0.78f, ImVec2(badgePos.x + 5.0f, badgePos.y + 1.0f),
                badge, roleText);
    char info[192];
    if (agent.region.empty())
        snprintf(info, sizeof(info), "%s · 全屏",
                 agent.modelTask.empty() ? "local" : agent.modelTask.c_str());
    else
        snprintf(info, sizeof(info), "%s · %s",
                 agent.modelTask.empty() ? "local" : agent.modelTask.c_str(),
                 formatRect(agent.region).c_str());
    dl->AddText(font, ImGui::GetFontSize() * 0.8f, ImVec2(pos.x + 24.0f, pos.y + 32.0f),
                theme::kTextFaint, info);
    if (agent.messages > 0) {
        char unread[16];
        snprintf(unread, sizeof(unread), "%d", agent.messages);
        ImVec2 badgePos2(pos.x + width - 22.0f, pos.y + 8.0f);
        dl->AddCircleFilled(ImVec2(badgePos2.x, badgePos2.y + 8.0f), 9.0f, theme::kDanger);
        dl->AddText(font, ImGui::GetFontSize() * 0.76f,
                    ImVec2(badgePos2.x - 4.0f, badgePos2.y + 1.0f),
                    IM_COL32(255, 255, 255, 240), unread);
    } else {
        dl->AddText(font, ImGui::GetFontSize() * 0.76f,
                    ImVec2(pos.x + width - 42.0f, pos.y + 9.0f), dot,
                    agent.state == AgentState::Running ? "run" : "idle");
    }
    if (clicked) {
        team.selectedAgent = agent.name;
        team.showAgentDetail = true;
    }
    if (hovered)
        ImGui::SetTooltip("%s · %s\n%s", agent.name.c_str(), agent.role.c_str(),
                          agent.goal.c_str());
    ImGui::PopID();
    (void)app;
}

}  // namespace

void drawAgentListRows(StudioApp& app) {
    StudioTeam& team = studioTeam();
    studioTeamRefresh(app);
    std::lock_guard<std::mutex> lock(team.mutex);
    if (team.agents.empty()) {
        ImGui::TextDisabled("暂无子 Agent（点 + 创建）");
        return;
    }
    for (const TeamAgent& agent : team.agents)
        drawAgentRowImpl(app, agent, agent.name == team.selectedAgent);
}

void drawAgentDetailWindow(StudioApp& app) {
    StudioTeam& team = studioTeam();
    studioTeamRefresh(app);
    std::string selected;
    {
        std::lock_guard<std::mutex> lock(team.mutex);
        if (!team.showAgentDetail) return;
        selected = team.selectedAgent;
    }
    if (selected.empty()) return;
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 500.0f, 74.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(478.0f, 470.0f), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(theme::kBorder));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::Begin(("Agent 详情 · " + selected).c_str(), &team.showAgentDetail,
                 ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleColor();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    TeamAgent agent;
    std::vector<TeamBusLine> related;
    {
        std::lock_guard<std::mutex> lock(team.mutex);
        for (const TeamAgent& row : team.agents)
            if (row.name == selected) agent = row;
        for (const TeamBusLine& line : team.bus)
            if (line.from == selected || line.to == selected) related.push_back(line);
    }
    ImGui::PushFont(theme::fonts().title);
    ImGui::TextUnformatted(agent.name.c_str());
    ImGui::PopFont();
    ImGui::SameLine();
    theme::pill(agent.role.empty() ? "agent" : agent.role.c_str(), roleBadgeColor(agent.role));
    ImGui::SameLine();
    theme::pill(agentStateName(agent.state), stateColor(agent.state));
    if (agent.busy) {
        ImGui::SameLine();
        theme::pill("busy", theme::kWarn);
    }
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::Text("模型: %s   区域: %s   未读: %d", agent.modelTask.empty() ? "local" : agent.modelTask.c_str(),
                agent.region.empty() ? "全屏" : formatRect(agent.region).c_str(), agent.messages);
    ImGui::TextWrapped("目标: %s", agent.goal.c_str());
    ImGui::PopStyleColor();
    ImGui::Separator();
    if (sectionHeader("最近报告", true)) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
        ImGui::BeginChild("##agent_report", ImVec2(0.0f, 96.0f), ImGuiChildFlags_Border);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(agent.lastReport.empty() ? "（还没有报告）" : agent.lastReport.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }
    if (sectionHeader("相关总线消息", true)) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
        ImGui::BeginChild("##agent_bus", ImVec2(0.0f, 130.0f), ImGuiChildFlags_Border);
        if (related.empty()) ImGui::TextDisabled("暂无与该 agent 相关的消息");
        for (const TeamBusLine& line : related) {
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImGui::ColorConvertU32ToFloat4(senderColor(line.from)));
            ImGui::TextUnformatted(line.from.c_str());
            ImGui::PopStyleColor();
            ImGui::SameLine();
            ImGui::TextDisabled("%s", line.to.empty() ? "*" : ("-> " + line.to).c_str());
            ImGui::SameLine();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(truncateUtf8(line.text, 300).c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }
    ImGui::Separator();
    if (theme::ghostButton("关闭", ImVec2(80.0f, 26.0f))) team.showAgentDetail = false;
    ImGui::SameLine();
    if (theme::ghostButton("清空选择", ImVec2(96.0f, 26.0f))) {
        std::lock_guard<std::mutex> lock(team.mutex);
        team.selectedAgent.clear();
        team.showAgentDetail = false;
    }
    ImGui::End();
}

// ================================================================ models ====
namespace {

const char* kRouteTasks[] = {"planner", "vision", "recon", "fighter", "synth", "chat"};

void loadRouteDraft(StudioApp& app) {
    StudioTeam& team = studioTeam();
    std::lock_guard<std::mutex> lock(team.mutex);
    if (team.routesLoaded) return;
    team.routesLoaded = true;
    team.routeDraft.clear();
    for (const char* task : kRouteTasks) {
        const ModelConfig* model = app.config().route(task);
        team.routeDraft[task] = model ? model->name : std::string();
    }
}

void saveRouteDraft(StudioApp& app) {
    StudioTeam& team = studioTeam();
    std::map<std::string, std::string> routes;
    {
        std::lock_guard<std::mutex> lock(team.mutex);
        routes = team.routeDraft;
    }
    for (const auto& kv : routes) app.config().setRoute(kv.first, kv.second);
    ConfigStore store(app.config());   // agent-core backend (atomic config.json write)
    if (!store.save()) {
        theme::toast("模型路由保存失败: " + store.lastError(), true);
        return;
    }
    app.config().loadDefault();
    theme::toast("模型路由已保存并重新加载");
    std::lock_guard<std::mutex> lock(studioTeam().mutex);
    studioTeam().routeStatus = "已保存: " + store.path();
    PC_LOGI("studio", "routes saved through ConfigStore: %s", store.path().c_str());
}
}  // namespace

void drawModelsPanel(StudioApp& app) {
    StudioTeam& team = studioTeam();
    loadRouteDraft(app);
    theme::sectionTitle("模型路由");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("把任务名映射到 Public/config.txt / config.json 里配置的模型；"
                           "vision 路由用于 <vlm> 视觉查询（多模态模型）。");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();

    std::vector<std::string> modelNames;
    for (const auto& kv : app.config().models()) modelNames.push_back(kv.first);
    std::sort(modelNames.begin(), modelNames.end());

    if (ImGui::BeginTable("##routes_table", 3,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                              ImGuiTableFlags_SizingStretchProp,
                          ImVec2(0.0f, 0.0f))) {
        ImGui::TableSetupColumn("任务", ImGuiTableColumnFlags_WidthFixed, 96.0f);
        ImGui::TableSetupColumn("模型", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("说明", ImGuiTableColumnFlags_WidthFixed, 180.0f);
        ImGui::TableHeadersRow();
        for (const char* task : kRouteTasks) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushFont(theme::fonts().mono);
            ImGui::TextUnformatted(task);
            ImGui::PopFont();
            ImGui::TableNextColumn();
            std::string current;
            {
                std::lock_guard<std::mutex> lock(team.mutex);
                current = team.routeDraft[task];
            }
            std::string preview = current.empty() ? "(未配置)" : current;
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::BeginCombo(("##route_" + std::string(task)).c_str(), preview.c_str())) {
                if (ImGui::Selectable("(未配置)", current.empty())) {
                    std::lock_guard<std::mutex> lock(team.mutex);
                    team.routeDraft[task] = "";
                }
                for (const std::string& name : modelNames) {
                    bool isSelected = current == name;
                    if (ImGui::Selectable(name.c_str(), isSelected)) {
                        std::lock_guard<std::mutex> lock(team.mutex);
                        team.routeDraft[task] = name;
                    }
                    if (isSelected) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            ImGui::TableNextColumn();
            const ModelConfig* model = current.empty() ? nullptr : app.config().route(task);
            if (model == nullptr) {
                ImGui::TextDisabled(strcmp(task, "vision") == 0 ? "本地视觉回退" : "未配置");
            } else {
                ImGui::Text("vision=%s", model->vision ? "yes" : "no");
            }
        }
        ImGui::EndTable();
    }
    ImGui::Spacing();
    if (theme::primaryButton("保存路由", ImVec2(110.0f, 28.0f))) saveRouteDraft(app);
    ImGui::SameLine();
    if (theme::ghostButton("重新加载", ImVec2(100.0f, 28.0f))) {
        app.config().loadDefault();
        {
            std::lock_guard<std::mutex> lock(team.mutex);
            team.routesLoaded = false;
        }
        theme::toast("配置已重新加载");
    }
    ImGui::SameLine();
    if (theme::ghostButton("测试视觉模型", ImVec2(130.0f, 28.0f))) {
        std::string model;
        std::string whyNot;
        bool available = studioTeamVlmStatus(app, &model, &whyNot);
        if (available) {
            theme::toast("VLM 可用: " + model + "（vision 路由已配置）");
            PC_LOGI("studio", "VLM test: available model=%s", model.c_str());
        } else {
            theme::toast("VLM 不可用: " + whyNot, true);
            PC_LOGI("studio", "VLM test: unavailable (%s)", whyNot.c_str());
        }
        std::lock_guard<std::mutex> lock(team.mutex);
        team.routeStatus = available ? ("VLM OK: " + model) : ("VLM 不可用: " + whyNot);
    }
    {
        std::lock_guard<std::mutex> lock(team.mutex);
        if (!team.routeStatus.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
            ImGui::TextWrapped("%s", team.routeStatus.c_str());
            ImGui::PopStyleColor();
        }
    }
    ImGui::Separator();
    theme::sectionTitle("已配置模型");
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
    ImGui::BeginChild("##models_list", ImVec2(0.0f, 190.0f), ImGuiChildFlags_Border);
    if (app.config().models().empty()) ImGui::TextDisabled("Public/config.txt 里没有 models 配置");
    for (const auto& kv : app.config().models()) {
        const ModelConfig& model = kv.second;
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kText));
        ImGui::TextUnformatted(model.name.c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine();
        theme::pill(model.vision ? "vision" : "text",
                    model.vision ? theme::kAccent : theme::kTextDim);
        ImGui::SameLine();
        ImGui::TextDisabled("%s · %s", model.model.c_str(),
                            truncateUtf8(model.baseUrl, 60).c_str());
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::Separator();
    theme::sectionTitle("视觉模型状态");
    std::string model;
    std::string whyNot;
    bool available = studioTeamVlmStatus(app, &model, &whyNot);
    if (available) {
        theme::pill(("VLM: " + model).c_str(), theme::kSuccess);
        ImGui::SameLine();
        ImGui::TextDisabled("vision 路由就绪（VisionModelClient::available() = true）");
    } else {
        theme::pill("VLM: 未配置（本地回退）", theme::kWarn);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", whyNot.c_str());
    }
}

// ================================================================ panels ====
namespace {

class TeamPanelImpl : public StudioPanels {
public:
    const char* name() const override { return "Team"; }
    void draw(StudioApp& app) override { drawTeamPanel(app); }
};

class ModelsPanelImpl : public StudioPanels {
public:
    const char* name() const override { return "Models"; }
    void draw(StudioApp& app) override { drawModelsPanel(app); }
};

}  // namespace

std::unique_ptr<StudioPanels> createTeamPanel() { return std::make_unique<TeamPanelImpl>(); }
std::unique_ptr<StudioPanels> createModelsPanel() { return std::make_unique<ModelsPanelImpl>(); }

}  // namespace pc
