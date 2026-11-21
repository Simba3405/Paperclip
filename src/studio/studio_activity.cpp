// paperclip/src/studio/studio_activity.cpp
// Right-side "Activity" tab: realtime progress stream (step / running tool with
// full args / thinking deltas / tool outputs), fed by the agent progress callbacks.
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "imgui.h"
#include "paperclip/core/log.h"
#include "paperclip/studio/app.h"

#include "studio_chat.h"
#include "studio_extras.h"
#include "studio_theme.h"
#include "studio_ui.h"

namespace pc {
namespace {

void activityStatusPill(const char* text, ImU32 color) {
    theme::pill(text, color);
}

}  // namespace

void studioDrawActivityContent(StudioApp& app) {
    StudioChat& chat = studioChat();
    int step = 0;
    int totalSteps = 0;
    std::string tool;
    std::string toolArgs;
    std::string thinking;
    std::vector<std::string> events;
    int contextTokens = 0;
    int contextBudget = 0;
    bool stopping = false;
    AgentState state = AgentState::Idle;
    std::string pointerMethod;
    PointI pointer;
    {
        std::lock_guard<std::mutex> lock(chat.mutex);
        step = chat.activityStep;
        totalSteps = chat.activityTotalSteps;
        tool = chat.activityTool;
        toolArgs = chat.activityToolArgs;
        thinking = chat.activityThinking;
        events = chat.activityEvents;
        contextTokens = chat.activityContextTokens;
        contextBudget = chat.activityContextBudget;
        state = chat.state;
        stopping = chat.stopping;
        pointerMethod = chat.agentPointerMethod;
        pointer = chat.agentPointer;
    }
    const bool running = chat.running.load();

    theme::sectionTitle("实时活动");
    ImGui::SameLine();
    activityStatusPill(running ? (stopping ? "正在停止…" : "运行中")
                               : agentStateName(state),
                       running ? (stopping ? theme::kWarn : theme::kAccent)
                               : (state == AgentState::Failed ? theme::kDanger
                                                                   : theme::kTextDim));
    ImGui::SameLine();
    if (totalSteps > 0)
        ImGui::TextDisabled("步骤 %d / %d", step, totalSteps);
    else
        ImGui::TextDisabled("步骤 %d", step);
    if (totalSteps > 0) {
        const float fraction = std::min(1.0f, (float)step / (float)totalSteps);
        ImGui::PushStyleColor(ImGuiCol_PlotHistogram,
                              ImGui::ColorConvertU32ToFloat4(theme::kAccent));
        ImGui::ProgressBar(fraction, ImVec2(-1.0f, 8.0f), "");
        ImGui::PopStyleColor();
    }
    if (contextBudget > 0) {
        const float used = std::min(1.0f, (float)contextTokens / (float)contextBudget);
        char label[96];
        snprintf(label, sizeof(label), "上下文 %d / %d", contextTokens, contextBudget);
        ImGui::PushStyleColor(ImGuiCol_PlotHistogram,
                              ImGui::ColorConvertU32ToFloat4(used > 0.85f ? theme::kDanger
                                                                          : theme::kPrimary));
        ImGui::ProgressBar(used, ImVec2(-1.0f, 14.0f), label);
        ImGui::PopStyleColor();
    }
    ImGui::Separator();
    const bool idleEmpty = !running && step == 0 && tool.empty() && thinking.empty() &&
                           events.empty();
    if (idleEmpty) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
        ImGui::BeginChild("##activity_empty", ImVec2(0.0f, 112.0f), ImGuiChildFlags_Border,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kText));
        ImGui::TextUnformatted("任务进行时这里显示");
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextWrapped("· 步骤进度与当前工具（含完整参数）");
        ImGui::TextWrapped("· 思考流 · 工具事件与输出");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::TextDisabled("先输入任务开始（Enter 发送，Shift+Enter 换行）");
        ImGui::EndChild();
        ImGui::PopStyleColor();
        return;
    }

    // current tool (full name + arguments)
    theme::sectionTitle("当前动作");
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
    ImGui::BeginChild("##activity_current", ImVec2(0.0f, 92.0f), ImGuiChildFlags_Border,
                      ImGuiWindowFlags_NoScrollWithMouse);
    if (tool.empty()) {
        ImGui::TextDisabled(running ? "思考 / 等待模型响应…" : "空闲");
    } else {
        theme::pill(tool.c_str(), theme::kAccent);
        ImGui::PushFont(theme::fonts().mono);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(truncateUtf8(toolArgs, 600).c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();

    if (!pointerMethod.empty()) {
        const char* method = pointerMethod == "uia" ? "UIA" :
            (pointerMethod == "window_message" ? "目标窗口" : "桌面");
        ImGui::TextDisabled("最近点击  %s  ·  %d, %d", method, pointer.x, pointer.y);
    }

    // thinking stream: scroll to bottom only when new deltas arrive (never fight the user)
    theme::sectionTitle("思考流");
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
    ImGui::BeginChild("##activity_think", ImVec2(0.0f, std::min(170.0f, ImGui::GetContentRegionAvail().y * 0.4f)),
                      ImGuiChildFlags_Border);
    {
        static size_t lastThinkSize = 0;
        if (thinking.empty()) {
            ImGui::TextDisabled("（暂无思考输出）");
        } else {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(thinking.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            if (running && thinking.size() != lastThinkSize) ImGui::SetScrollHereY(1.0f);
        }
        lastThinkSize = thinking.size();
        if (!running) lastThinkSize = 0;
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();

    // event stream
    theme::sectionTitle("事件流");
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
    ImGui::BeginChild("##activity_events", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Border);
    ImGui::PushFont(theme::fonts().mono);
    for (const std::string& line : events) {
        ImU32 color = theme::kTextDim;
        if (line.rfind("[fail]", 0) == 0) color = theme::kDanger;
        else if (line.rfind("[ok]", 0) == 0) color = theme::kSuccess;
        else if (!line.empty() && line[0] == '>') color = theme::kAccent;
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(color));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(line.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    if (events.empty()) ImGui::TextDisabled("运行任务后这里会实时显示每一步与工具调用");
    ImGui::PopFont();
    {
        static size_t lastEventCount = 0;
        if (running && events.size() != lastEventCount) ImGui::SetScrollHereY(1.0f);
        lastEventCount = events.size();
        if (!running) lastEventCount = 0;
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    (void)app;
}

namespace {

class ActivityPanelImpl : public StudioPanels {
public:
    const char* name() const override { return "Activity"; }
    void draw(StudioApp& app) override { studioDrawActivityContent(app); }
};

}  // namespace

std::unique_ptr<StudioPanels> createActivityPanel() {
    return std::make_unique<ActivityPanelImpl>();
}

}  // namespace pc
