// paperclip/src/studio/studio_details.cpp
// Right-side "Details" tab: the full payload of the most recent tool calls
// (run command + stdout/stderr, typed text, clicked element, VLM prompt/answer,
// verify evidence…). The chat stream keeps compact cards only.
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

struct DetailSelection {
    int index = -1;   // index into the copied recent list
    bool initialized = false;
};

DetailSelection g_selection;

void copyButton(const char* label, const std::string& text) {
    if (theme::ghostButton(label, ImVec2(0.0f, 22.0f))) {
        ImGui::SetClipboardText(text.c_str());
        theme::toast("已复制到剪贴板");
    }
    ImGui::SameLine();
}

void drawEntryDetail(const ChatEntry& entry) {
    theme::sectionTitle(entry.toolName.empty() ? "command" : entry.toolName.c_str());
    ImGui::SameLine();
    theme::pill(entry.ok ? "ok" : "fail", entry.ok ? theme::kSuccess : theme::kDanger);
    ImGui::SameLine();
    theme::pill((std::to_string((int)entry.durationMs) + "ms").c_str(), theme::kTextDim);
    if (entry.step > 0) {
        ImGui::SameLine();
        theme::pill(("#" + std::to_string(entry.step)).c_str(), theme::kTextFaint);
    }
    if (!entry.args.empty()) {
        ImGui::Separator();
        ImGui::TextDisabled("参数");
        ImGui::PushFont(theme::fonts().mono);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
        ImGui::BeginChild("##args", ImVec2(0.0f, 92.0f), ImGuiChildFlags_Border);
        for (const auto& kv : entry.args) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kAccent));
            ImGui::TextUnformatted((kv.first + " =").c_str());
            ImGui::PopStyleColor();
            ImGui::SameLine();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(kv.second.c_str());
            ImGui::PopTextWrapPos();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }
    ImGui::Separator();
    ImGui::TextDisabled("输出");
    copyButton("复制输出", entry.observation);
    if (theme::ghostButton("打开 Log 面板", ImVec2(0.0f, 22.0f))) {
        studioChat().pendingRightTab = "Log";
    }
    ImGui::PushFont(theme::fonts().mono);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
    ImGui::BeginChild("##observation", ImVec2(0.0f, ImGui::GetContentRegionAvail().y - 8.0f),
                      ImGuiChildFlags_Border);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::TextUnformatted(entry.observation.empty() ? "(无输出)" : entry.observation.c_str());
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::PopFont();
}

class DetailsPanelImpl : public StudioPanels {
public:
    const char* name() const override { return "Details"; }
    void draw(StudioApp& app) override {
        StudioChat& chat = studioChat();
        std::vector<ChatEntry> entries;
        AgentState state = AgentState::Idle;
        bool running = chat.running.load();
        int steps = 0;
        int toolCalls = 0;
        std::string lastStatus;
        {
            std::lock_guard<std::mutex> lock(chat.mutex);
            for (const ChatEntry& entry : chat.entries) {
                if (entry.role == ChatRole::Tool || entry.role == ChatRole::Command)
                    entries.push_back(entry);
            }
            state = chat.state;
            steps = chat.steps;
            toolCalls = chat.toolCalls;
            lastStatus = chat.lastStatus;
        }
        theme::sectionTitle("执行详情");
        ImGui::SameLine();
        theme::pill(running ? "running" : agentStateName(state),
                    running ? theme::kAccent
                            : (state == AgentState::Done ? theme::kSuccess : theme::kTextDim));
        ImGui::SameLine();
        ImGui::TextDisabled("步 %d · 工具 %d · 会话 %s", steps, toolCalls,
                            truncateUtf8(chat.sessionTitle, 24).c_str());
        if (!lastStatus.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(lastStatus.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }
        theme::separatorY(4.0f);
        if (entries.empty()) {
            ImGui::TextDisabled("还没有工具调用。Agent 运行时这里会显示 run 的完整命令与输出、"
                                "click 的元素与坐标、type 的文本、VLM 的 prompt/回答、验证证据。");
            return;
        }
        // list of recent tool calls (newest last -> show newest first)
        ImGui::TextDisabled("最近 %d 次工具调用（点击查看详情）", (int)entries.size());
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
        ImGui::BeginChild("##recent", ImVec2(0.0f, 150.0f), ImGuiChildFlags_Border);
        for (int i = (int)entries.size() - 1; i >= 0; --i) {
            const ChatEntry& entry = entries[(size_t)i];
            ImGui::PushID(i);
            char label[192];
            snprintf(label, sizeof(label), "%s  %s  %.0fms  #%d",
                     entry.toolName.empty() ? "tool" : entry.toolName.c_str(),
                     entry.ok ? "ok" : "fail", entry.durationMs, entry.step);
            if (ImGui::Selectable(label, g_selection.index == i)) {
                g_selection.index = i;
            }
            ImGui::PopID();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        if (g_selection.index < 0 || g_selection.index >= (int)entries.size())
            g_selection.index = (int)entries.size() - 1;
        ImGui::Dummy(ImVec2(0.0f, 4.0f));
        drawEntryDetail(entries[(size_t)g_selection.index]);
        (void)app;
    }
};

}  // namespace

std::unique_ptr<StudioPanels> createDetailsPanel() {
    return std::make_unique<DetailsPanelImpl>();
}

}  // namespace pc
