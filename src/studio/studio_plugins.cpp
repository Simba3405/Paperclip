// paperclip/src/studio/studio_plugins.cpp
// Plugins panel: list agent-core plugins (PluginManager), toggle enable, show
// capabilities/tools/agents/skills, reload, open directory and install .pcplugin.
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "imgui.h"
#include "paperclip/agent/plugins.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/platform/process.h"
#include "paperclip/studio/app.h"

#include "studio_backend.h"
#include "studio_chat.h"
#include "studio_extras.h"
#include "studio_theme.h"
#include "studio_ui.h"

namespace pc {
namespace {

PluginManager* g_manager = nullptr;   // intentionally leaked: lives for the process
std::vector<PluginInfo> g_plugins;
char g_installPath[1024] = "";
std::string g_status;
bool g_initialized = false;


void rescan(const Config& config) {
    if (g_manager == nullptr) g_manager = new PluginManager(config);
    const int count = g_manager->scan();
    g_plugins = g_manager->list();
    g_status = "扫描到 " + std::to_string((int)g_plugins.size()) + " 个插件（" +
               std::to_string(count) + " 个有效）";
    PC_LOGI("studio", "plugins scanned: %d total / %d valid (dir=%s)", (int)g_plugins.size(), count,
            g_manager->pluginsDir().c_str());
}

void openPluginsDir() {
    if (g_manager == nullptr) return;
    std::string dir = g_manager->pluginsDir();
    std::wstring wide = utf8ToWide(dir);
    ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void initialize(StudioApp& app) {
    if (g_initialized) return;
    g_initialized = true;
    rescan(app.config());
}

void drawPluginCard(StudioApp& app, const PluginInfo& plugin) {
    ImGui::PushID(plugin.id.c_str());
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
    ImGui::BeginChild("##plugin_card", ImVec2(0.0f, 0.0f),
                      ImGuiChildFlags_Border | ImGuiChildFlags_AutoResizeY,
                      ImGuiWindowFlags_NoScrollWithMouse);
    // header: name (id) version + validity + enabled switch
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kText));
    ImGui::PushFont(theme::fonts().title);
    ImGui::TextUnformatted(plugin.name.empty() ? plugin.id.c_str() : plugin.name.c_str());
    ImGui::PopFont();
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
    ImGui::Text("v%s", plugin.version.c_str());
    ImGui::PopStyleColor();
    ImGui::SameLine();
    if (plugin.valid) {
        theme::pill("valid", theme::kSuccess);
    } else {
        theme::pill("invalid", theme::kDanger, plugin.loadError.c_str());
    }
    if (plugin.enabled) {
        ImGui::SameLine();
        theme::pill("enabled", theme::kAccent);
    }
    bool enabled = plugin.enabled;
    ImGui::SameLine(ImGui::GetContentRegionMax().x - 96.0f);
    if (ImGui::Checkbox("启用", &enabled)) {
        if (g_manager) {
            g_manager->enable(plugin.id, enabled);
            // re-register so disabled plugin tools disappear (agent-core API)
            StudioBackend* backend = studioBackend();
            ToolRegistry* registry = studioChat().tools.get();
            if (registry != nullptr && backend != nullptr && backend->app != nullptr)
                studioPluginsRegisterTools(*registry, backend->app->visionOrNull());
            theme::toast((enabled ? "已启用插件: " : "已停用插件: ") + plugin.id);
        }
        g_plugins = g_manager ? g_manager->list() : std::vector<PluginInfo>();
    }
    if (!plugin.valid && !plugin.loadError.empty()) {
        textColored(theme::kDanger, "manifest 错误: %s", plugin.loadError.c_str());
    }
    if (!plugin.description.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(plugin.description.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    // capabilities chips
    for (const std::string& capability : plugin.capabilities) {
        theme::pill(capability.c_str(), theme::kPrimary);
        ImGui::SameLine(0.0f, 6.0f);
    }
    if (!plugin.capabilities.empty()) ImGui::NewLine();
    // counts
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
    ImGui::Text("tools %d · agents %d · skills %d · integrations %d · shell=%s write=%s",
                (int)plugin.tools.size(), (int)plugin.agents.size(), (int)plugin.skills.size(),
                (int)plugin.integrations.size(),
                plugin.permissions.allowShell ? "yes" : "no",
                plugin.permissions.allowFileWrite ? "yes" : "no");
    ImGui::TextUnformatted(truncateUtf8(plugin.dir, 110).c_str());
    ImGui::PopStyleColor();
    if (!plugin.skills.empty() && sectionHeader("技能 (skills)", false)) {
        for (const std::string& skill : plugin.skills) {
            ImGui::BulletText("%s", skill.c_str());
        }
    }
    if (!plugin.agents.empty() && sectionHeader("Agent 预设", false)) {
        for (const PluginAgentPreset& preset : plugin.agents) {
            ImGui::PushID(preset.id.c_str());
            ImGui::Text("%s  role=%s  tier=%s", preset.name.empty() ? preset.id.c_str()
                                                                   : preset.name.c_str(),
                        preset.role.c_str(), preset.modelTier.c_str());
            ImGui::SameLine();
            if (theme::ghostButton("启动", ImVec2(56.0f, 20.0f))) {
                AgentContainer* container = studioChat().container.get();
                if (g_manager && container) {
                    std::string presetId = plugin.id + ":" + preset.id;
                    std::string spawned = g_manager->spawnPreset(presetId, *container);
                    theme::toast(spawned.empty() ? "启动失败（见日志）"
                                                 : ("已启动插件 Agent: " + spawned),
                                 spawned.empty());
                } else {
                    theme::toast("Agent 容器未就绪", true);
                }
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0.0f, 6.0f));
    ImGui::PopID();
    (void)app;
}

}  // namespace
void studioPluginsRegisterTools(ToolRegistry& tools, VisionEngine* vision) {
    StudioBackend* backend = studioBackend();
    if (backend == nullptr || backend->app == nullptr) return;
    if (g_manager == nullptr) {
        g_manager = new PluginManager(backend->app->config());
        g_manager->scan();
        g_plugins = g_manager->list();
    }
    g_manager->registerTools(tools, vision);
    PC_LOGI("studio", "plugin tools registered (%d plugins)", (int)g_plugins.size());
}

void studioDrawPluginsContent(StudioApp& app) {
    initialize(app);
    theme::sectionTitle("插件");
    ImGui::SameLine();
    ImGui::TextDisabled("PluginManager · plugins/<id>/plugin.json");
    theme::separatorY(4.0f);
    if (theme::ghostButton("重载插件", ImVec2(90.0f, 26.0f))) {
        if (g_manager) {
            g_manager->reload();
            g_plugins = g_manager->list();
            g_status = "已重载: " + std::to_string((int)g_plugins.size()) + " 个插件";
            theme::toast("插件已重载");
        }
    }
    ImGui::SameLine();
    if (theme::ghostButton("打开插件目录", ImVec2(112.0f, 26.0f))) openPluginsDir();
    ImGui::SameLine();
    if (g_manager)
        ImGui::TextDisabled("dir: %s", truncateUtf8(g_manager->pluginsDir(), 60).c_str());
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 180.0f);
    ImGui::InputTextWithHint("##install", "安装：.pcplugin 文件路径", g_installPath,
                             sizeof(g_installPath));
    ImGui::SameLine();
    if (theme::primaryButton("安装", ImVec2(72.0f, 26.0f), g_installPath[0] != 0)) {
        std::string error;
        if (g_manager && g_manager->installFromFile(trim(std::string(g_installPath)), &error)) {
            theme::toast("插件安装成功，正在重载…");
            g_manager->reload();
            g_plugins = g_manager->list();
        } else {
            theme::toast(error.empty() ? "安装失败（见日志）" : ("安装失败: " + error), true);
        }
    }
    ImGui::SameLine();
    if (theme::ghostButton("选择文件…", ImVec2(100.0f, 26.0f))) {
        OPENFILENAMEW ofn = {};
        wchar_t file[1024] = {0};
        ofn.lStructSize = sizeof(ofn);
        ofn.lpstrFilter = L"Paperclip Plugin (*.pcplugin)\0*.pcplugin\0All files\0*.*\0";
        ofn.lpstrFile = file;
        ofn.nMaxFile = 1024;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
        if (GetOpenFileNameW(&ofn))
            snprintf(g_installPath, sizeof(g_installPath), "%s", wideToUtf8(file).c_str());
    }
    if (!g_status.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(g_status.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    ImGui::Separator();
    int valid = 0;
    for (const PluginInfo& plugin : g_plugins)
        if (plugin.valid) ++valid;
    ImGui::Text("已安装 %d 个插件（有效 %d）", (int)g_plugins.size(), valid);
    if (g_plugins.empty())
        ImGui::TextDisabled("没有找到插件。把插件目录放到 plugins\\ 下，或安装 .pcplugin。");
    for (const PluginInfo& plugin : g_plugins) drawPluginCard(app, plugin);
}

class PluginsPanelImpl : public StudioPanels {
public:
    const char* name() const override { return "Plugins"; }
    void draw(StudioApp& app) override {
        if (theme::ghostButton("打开完整设置 (Ctrl+,)", ImVec2(170.0f, 24.0f)))
            studioOpenSettingsModal(2);
        studioDrawPluginsContent(app);
    }
};



std::unique_ptr<StudioPanels> createPluginsPanel() {
    return std::make_unique<PluginsPanelImpl>();
}

}  // namespace pc
