// paperclip/src/studio/studio_settings.cpp
// Full settings panel (user request: "没有设置"): API providers + keys, per-tier
// model bindings, local vision model management, hot reload.
//
// Uses agent-core's settings backend (paperclip/agent/settings.h) so config.json
// is written atomically by ConfigStore and takes effect immediately.
#include <algorithm>
#include <windows.h>
#include <shellapi.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "imgui.h"
#include "paperclip/agent/settings.h"
#include "paperclip/core/config.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/net/http.h"
#include "paperclip/platform/process.h"
#include "paperclip/studio/app.h"

#include "studio_backend.h"
#include "studio_chat.h"
#include "studio_extras.h"
#include "studio_theme.h"
#include "studio_ui.h"

namespace pc {
namespace {

bool settingsEnvFlag(const char* name) {
    char buffer[16] = {0};
    if (GetEnvironmentVariableA(name, buffer, sizeof(buffer)) == 0) return false;
    return buffer[0] == '1';
}

// ------------------------------------------------------------ settings state
struct ProviderEdit {
    char baseUrl[512] = "";
    char apiKey[512] = "";
    char models[512] = "";
    bool showKey = false;
    bool userEdited = false;   // inline field touched: do not overwrite from config
    std::string testStatus;
    bool testing = false;
    double testedMs = 0;
};

struct SettingsState {
    bool loaded = false;
    bool dirty = false;
    std::unique_ptr<ConfigStore> store;
    std::map<std::string, ProviderEdit> edits;
    std::map<std::string, std::string> tierProvider;
    std::map<std::string, std::string> tierModel;

    // local vision model install/status
    std::thread localThread;
    std::atomic<bool> localBusy{false};
    std::mutex localMutex;
    std::vector<std::string> localLog;
    std::string localStatus;
    char customPath[512] = "";
    bool showJsonPreview = false;
    bool needsSync = true;            // re-read provider fields from config on next page draw
    bool apiAddOpen = false;          // "+ 添加" inline chooser
    bool showCustomForm = false;      // inline custom-API form (base_url required)
    // ---- web search (bottom section of the API page) ----
    bool webOpen = false;
    int webProvider = 0;              // auto|ddg|tavily|brave|serpapi
    char webKey[512] = {0};
    char webBaseUrl[512] = {0};
    bool webEnabled = true;
    bool webDdgFallback = true;
    bool webShowKey = false;
    int webMaxResults = 5;
    int webTimeoutMs = 8000;
    bool webBusy = false;
    std::string webTestStatus;
    std::thread webThread;
    std::mutex webMutex;
    bool showKnownPresets = false;    // known-API preset list inside the chooser
    bool localOpen = false;           // local model collapsible (default collapsed)

    // provider connection tests (background)
    std::thread testThread;
    std::atomic<int> testsLeft{0};
    std::mutex testMutex;

    bool initialized = false;

    ~SettingsState() {
        // Exit safety: joinable std::thread destructors call std::terminate.
        if (localThread.joinable()) localThread.detach();
        if (testThread.joinable()) testThread.detach();
    }
};
SettingsState g_settings;

const char* kTierNames[] = {"planner", "vision", "recon", "fighter", "synth", "chat"};
const char* kProviderKinds[] = {"language", "vision", "both"};
const char* kVisionTiers[] = {"builtin", "tiny", "balanced", "vl3b", "vl7b", "custom"};

void copyTo(char* dst, size_t size, const std::string& value) {
    snprintf(dst, size, "%s", value.c_str());
}

std::string makeModelsList(const Provider& provider) {
    std::string out;
    for (const std::string& model : provider.models) {
        if (!out.empty()) out += ",";
        out += model;
    }
    return out;
}

std::vector<std::string> splitModels(const std::string& text) {
    std::vector<std::string> models;
    for (std::string part : split(text, ',')) {
        part = trim(part);
        if (!part.empty()) models.push_back(part);
    }
    return models;
}

void syncEditsFromConfig(Config& config) {
    for (const auto& kv : config.providers()) {
        ProviderEdit& edit = g_settings.edits[kv.first];
        copyTo(edit.baseUrl, sizeof(edit.baseUrl), kv.second.baseUrl);
        copyTo(edit.apiKey, sizeof(edit.apiKey), kv.second.apiKey);
        copyTo(edit.models, sizeof(edit.models), makeModelsList(kv.second));
    }
    for (const char* tier : kTierNames) {
        const TierBinding* binding = nullptr;
        auto it = config.tiers().find(tier);
        if (it != config.tiers().end()) binding = &it->second;
        g_settings.tierProvider[tier] = binding ? binding->providerId : "";
        g_settings.tierModel[tier] = binding ? binding->model : "";
    }
    snprintf(g_settings.customPath, sizeof(g_settings.customPath), "%s",
             config.vision().localModelPath.c_str());
}

void initialize(StudioApp& app) {
    if (g_settings.initialized) return;
    g_settings.initialized = true;
    Http::globalInit();
    g_settings.store = std::make_unique<ConfigStore>(app.config());
    g_settings.store->load();
    // Seed the 8 provider templates on first run so the panel is never empty.
    if (app.config().providers().empty()) {
        for (const Provider& provider : defaultProviderTemplates()) app.config().setProvider(provider);
    }
    syncEditsFromConfig(app.config());
    if (settingsEnvFlag("PC_STUDIO_API_ADD")) g_settings.apiAddOpen = true;
    if (settingsEnvFlag("PC_STUDIO_API_KNOWN")) g_settings.showKnownPresets = true;
    if (settingsEnvFlag("PC_STUDIO_LOCAL_OPEN")) g_settings.localOpen = true;
    g_settings.loaded = true;
    PC_LOGI("studio", "settings panel ready (%d providers, config=%s)",
            (int)app.config().providers().size(), g_settings.store->path().c_str());
}

std::string normalizeBaseUrl(const std::string& raw) {
    std::string url = trim(raw);
    if (url.empty()) return url;
    while (!url.empty() && url.back() == '/') url.pop_back();
    if (url.size() > 7 && url.compare(url.size() - 7, 7, "/models") == 0)
        url = url.substr(0, url.size() - 7);
    const size_t dup = url.find("/v1/v1");
    if (dup != std::string::npos) url.replace(dup, 6, "/v1");
    const size_t scheme = url.find("://");
    if (scheme != std::string::npos && url.find('/', scheme + 3) == std::string::npos)
        url += "/v1";
    return url;
}

void refreshProviderEdits(StudioApp& app, bool force) {
    for (const auto& kv : app.config().providers()) {
        ProviderEdit& edit = g_settings.edits[kv.first];
        if (!force && edit.userEdited) continue;
        copyTo(edit.baseUrl, sizeof(edit.baseUrl), kv.second.baseUrl);
        copyTo(edit.apiKey, sizeof(edit.apiKey), kv.second.apiKey);
        copyTo(edit.models, sizeof(edit.models), makeModelsList(kv.second));
        edit.userEdited = false;
    }
}
void applyEditsToConfig(StudioApp& app) {
    for (auto& kv : g_settings.edits) {
        const Provider* existing = app.config().provider(kv.first);
        Provider provider = existing ? *existing : Provider();
        provider.id = kv.first;
        provider.baseUrl = normalizeBaseUrl(kv.second.baseUrl);
        provider.apiKey = trim(kv.second.apiKey);
        provider.models = splitModels(kv.second.models);
        app.config().setProvider(provider);
    }
    for (const char* tier : kTierNames) {
        const std::string& providerId = g_settings.tierProvider[tier];
        const std::string& model = g_settings.tierModel[tier];
        if (providerId.empty()) {
            app.config().setTier(tier, "", "");
        } else {
            app.config().setTier(tier, providerId, model);
        }
    }
    app.config().setVisionModelTier(app.config().visionModelTier(), g_settings.customPath);
}

void saveAll(StudioApp& app) {
    applyEditsToConfig(app);
    if (!g_settings.store) return;
    if (g_settings.store->save()) {
        theme::toast("设置已保存并热重载: " + g_settings.store->path());
        g_settings.dirty = false;
        refreshProviderEdits(app, true);
        g_settings.needsSync = true;
        PC_LOGI("studio", "settings saved (%s)", g_settings.store->path().c_str());
    } else {
        theme::toast("设置保存失败: " + g_settings.store->lastError(), true);
    }
}

void reloadAll(StudioApp& app) {
    if (!g_settings.store) return;
    g_settings.store->load();
    if (app.config().providers().empty()) {
        for (const Provider& provider : defaultProviderTemplates()) app.config().setProvider(provider);
    }
    syncEditsFromConfig(app.config());
    g_settings.dirty = false;
    g_settings.needsSync = true;
    theme::toast("设置已重新加载");
}

// -------------------------------------------------- provider connection test
std::string httpProbe(const std::string& baseUrl, const std::string& apiKey) {
    const std::string normalized = normalizeBaseUrl(baseUrl);
    if (normalized.empty()) return "请先填 base_url";
    std::string url = normalized;
    if (!endsWith(url, "/models")) url += "/models";
    std::vector<std::string> headers;
    if (!apiKey.empty()) headers.push_back("Authorization: Bearer " + apiKey);
    HttpResponse response = Http::get(url, headers, 10);
    char buffer[320];
    const std::string excerpt = truncateUtf8(response.body, 110);
    if (!response.error.empty()) {
        snprintf(buffer, sizeof(buffer), "连接失败: %s",
                 truncateUtf8(response.error, 100).c_str());
    } else if (response.status >= 200 && response.status < 300) {
        int modelCount = 0;
        size_t pos = 0;
        while ((pos = response.body.find("\"id\"", pos)) != std::string::npos) {
            ++modelCount;
            pos += 4;
        }
        snprintf(buffer, sizeof(buffer), "在线 http=%ld · %d models", response.status, modelCount);
    } else if (response.status == 401 || response.status == 403) {
        snprintf(buffer, sizeof(buffer), "HTTP %ld · Key 无效/无权限", response.status);
    } else {
        snprintf(buffer, sizeof(buffer), "HTTP %ld · %s", response.status, excerpt.c_str());
    }
    return buffer;
}

void startProviderTest(const std::string& providerId, const std::string& baseUrl,
                       const std::string& apiKey) {
    if (g_settings.testThread.joinable()) g_settings.testThread.join();
    g_settings.edits[providerId].testing = true;
    g_settings.testThread = std::thread([providerId, baseUrl, apiKey]() {
        double t0 = wallClockMs();
        std::string result = httpProbe(baseUrl, apiKey);
        char buffer[320];
        snprintf(buffer, sizeof(buffer), "%s  (%.0f ms)", result.c_str(), wallClockMs() - t0);
        std::lock_guard<std::mutex> lock(g_settings.testMutex);
        ProviderEdit& edit = g_settings.edits[providerId];
        edit.testStatus = buffer;
        edit.testing = false;
        PC_LOGI("studio", "provider test %s: %s", providerId.c_str(), buffer);
    });
}

// ---------------------------------------------------- local vision installer
void startLocalModelAction(StudioApp& app, const std::string& action,
                           const std::string& modelSet) {
    (void)app;
    if (g_settings.localBusy.load()) {
        theme::toast("本地模型任务正在运行", true);
        return;
    }
    if (g_settings.localThread.joinable()) g_settings.localThread.join();
    g_settings.localBusy.store(true);
    {
        std::lock_guard<std::mutex> lock(g_settings.localMutex);
        g_settings.localLog.clear();
        g_settings.localStatus = "运行中: local_model.ps1 -Action " + action + " -ModelSet " + modelSet;
    }
    std::string script = "scripts/local_model.ps1";
    if (!fileExists(script)) script = resolveAppPath("scripts/local_model.ps1");
    std::string command = "powershell -NoProfile -ExecutionPolicy Bypass -File \"" + script +
                          "\" -Action " + action + " -ModelSet " + modelSet + " 2>&1";
    PC_LOGI("studio", "local model: %s", command.c_str());
    g_settings.localThread = std::thread([command]() {
        platform::ProcessResult result = platform::runCommand(command, 30 * 60 * 1000, 512 * 1024);
        std::lock_guard<std::mutex> lock(g_settings.localMutex);
        std::string output = result.stdoutText;
        if (!result.stderrText.empty()) output += "\n" + result.stderrText;
        size_t start = 0;
        int lines = 0;
        while (start < output.size() && lines < 200) {
            size_t end = output.find('\n', start);
            if (end == std::string::npos) end = output.size();
            g_settings.localLog.push_back(output.substr(start, end - start));
            start = end + 1;
            ++lines;
        }
        char buffer[256];
        snprintf(buffer, sizeof(buffer), "%s (exit=%d, %.0fms)", result.exitCode == 0 ? "完成" : "失败",
                 result.exitCode, result.durationMs);
        g_settings.localStatus = buffer;
        g_settings.localBusy.store(false);
        PC_LOGI("studio", "local model finished: %s", g_settings.localStatus.c_str());
    });
}

// ------------------------------------------------------------- drawing bits
void drawProviderCard(StudioApp& app, const Provider& provider) {
    ProviderEdit& edit = g_settings.edits[provider.id];
    ImGui::PushID(provider.id.c_str());
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
    ImGui::BeginChild("##provider_card", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Border,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kText));
    ImGui::TextUnformatted(provider.label.empty() ? provider.id.c_str() : provider.label.c_str());
    ImGui::PopStyleColor();
    ImGui::SameLine();
    theme::pill(provider.id.c_str(), theme::kPrimary);
    ImGui::SameLine();
    theme::pill(provider.kind.c_str(),
                provider.kind == "vision" ? theme::kAccent
                                         : (provider.kind == "both" ? theme::kSuccess : theme::kTextFaint));
    if (provider.local) {
        ImGui::SameLine();
        theme::pill("local", theme::kWarn, "本地模型，无需 API Key");
    }
    // base url
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::InputTextWithHint("##base", "base_url（如 https://api.deepseek.com/v1）", edit.baseUrl,
                                 sizeof(edit.baseUrl)))
        g_settings.dirty = true;
    // api key (password + eye toggle), full width so it fits the 430px panel
    ImGuiInputTextFlags keyFlags = edit.showKey ? 0 : ImGuiInputTextFlags_Password;
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::InputTextWithHint("##key", "API Key（本地模型可留空）", edit.apiKey,
                                 sizeof(edit.apiKey), keyFlags))
        g_settings.dirty = true;
    ImGui::Checkbox("显示密钥", &edit.showKey);
    ImGui::SameLine();
    if (theme::ghostButton("测试连接", ImVec2(84.0f, 22.0f), !edit.testing)) {
        startProviderTest(provider.id, trim(edit.baseUrl), trim(edit.apiKey));
    }
    if (edit.testing) {
        ImGui::SameLine();
        ImGui::TextDisabled("测试中…");
    } else if (!edit.testStatus.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text,
                              ImGui::ColorConvertU32ToFloat4(
                                  edit.testStatus.rfind("OK", 0) == 0 ? theme::kSuccess
                                                                      : theme::kDanger));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(edit.testStatus.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    // models
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::InputTextWithHint("##models", "模型，逗号分隔（deepseek-chat,deepseek-reasoner）",
                                 edit.models, sizeof(edit.models)))
        g_settings.dirty = true;
    // quick actions
    if (provider.local) {
        if (theme::ghostButton("启动本地模型", ImVec2(120.0f, 22.0f))) {
            startLocalModelAction(app, "start", app.config().visionModelTier());
        }
        ImGui::SameLine();
        if (theme::ghostButton("状态", ImVec2(56.0f, 22.0f))) {
            startLocalModelAction(app, "status", app.config().visionModelTier());
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0.0f, 6.0f));
    ImGui::PopID();
}

std::string maskedKey(const std::string& key) {
    if (key.size() <= 8) return std::string(key.size(), '*');
    return key.substr(0, 4) + "…" + key.substr(key.size() - 4);
}

void openConsoleUrl(const std::string& url) {
    if (url.empty()) return;
    std::wstring wide = utf8ToWide(url);
    ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void saveProviderKey(StudioApp& app, const std::string& providerId, const std::string& key) {
    const Provider* existing = app.config().provider(providerId);
    if (existing == nullptr) return;
    Provider provider = *existing;
    provider.apiKey = key;
    app.config().setProvider(provider);
    ProviderEdit& edit = g_settings.edits[providerId];
    copyTo(edit.apiKey, sizeof(edit.apiKey), key);
    if (!g_settings.store) return;
    if (g_settings.store->save()) {
        theme::toast(key.empty() ? ("已退出登录: " + providerId)
                                 : ("已登录 " + providerId + "（" + maskedKey(key) + "）"));
    } else {
        theme::toast("登录状态保存失败: " + g_settings.store->lastError(), true);
    }
}

// "账号登录" is the first settings category: a real login page (official console /
// API-key login) rather than only a provider list. Persisted via ConfigStore.
void drawAccountLoginCategory(StudioApp& app) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(
        "DeepSeek / Kimi 官方未提供第三方 OAuth，请用官方控制台的 API Key 登录；也可跳过"
        "（纯本地 / 自备模型）。登录状态保存在本机 Public/config.json。");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::Dummy(ImVec2(0.0f, 4.0f));
    std::vector<Provider> providers;
    for (const auto& kv : app.config().providers()) providers.push_back(kv.second);
    std::sort(providers.begin(), providers.end(), [](const Provider& a, const Provider& b) {
        if (a.local != b.local) return !a.local;  // cloud accounts first
        return a.id < b.id;
    });
    if (providers.empty()) {
        ImGui::TextDisabled("没有 provider 模板（配置为空）。检查 Public/config.json 或点「重新加载」。");
        return;
    }
    const bool grid = ImGui::BeginTable("##login_grid", 2,
                                       ImGuiTableFlags_SizingStretchSame |
                                           ImGuiTableFlags_PadOuterX);
    for (const Provider& provider : providers) {
        if (grid) ImGui::TableNextColumn();
        ProviderEdit& edit = g_settings.edits[provider.id];
        ImGui::PushID(provider.id.c_str());
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
        ImGui::BeginChild("##login_card", ImVec2(0.0f, 132.0f), ImGuiChildFlags_Border,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kText));
        ImGui::TextUnformatted(provider.label.empty() ? provider.id.c_str() : provider.label.c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine();
        theme::pill(provider.id.c_str(), theme::kPrimary);
        ImGui::SameLine();
        const bool loggedIn = !provider.apiKey.empty();
        theme::pill(loggedIn ? "已登录" : "未登录",
                    loggedIn ? theme::kSuccess : theme::kTextFaint,
                    loggedIn ? maskedKey(provider.apiKey).c_str() : "还没有保存 API Key");
        if (provider.local) {
            ImGui::SameLine();
            theme::pill("本地运行", theme::kWarn, "本地模型无需登录");
        }
        // action row
        if (!provider.local && !provider.consoleUrl.empty()) {
            if (theme::ghostButton("前往官方控制台登录", ImVec2(150.0f, 24.0f)))
                openConsoleUrl(provider.consoleUrl);
            ImGui::SameLine();
        }
        if (provider.local) {
            if (theme::ghostButton("启动本地模型", ImVec2(120.0f, 24.0f)))
                startLocalModelAction(app, "start",
                                      app.config().visionModelTier() == "builtin"
                                          ? "vl3b"
                                          : app.config().visionModelTier());
            ImGui::SameLine();
            if (theme::ghostButton("状态", ImVec2(56.0f, 24.0f)))
                startLocalModelAction(app, "status", app.config().visionModelTier());
            ImGui::SameLine();
        }
        ImGui::Checkbox("显示密钥", &edit.showKey);
        // key input + login/logout
        ImGuiInputTextFlags flags = edit.showKey ? 0 : ImGuiInputTextFlags_Password;
        ImGui::SetNextItemWidth(-176.0f);
        if (ImGui::InputTextWithHint("##login_key", "API Key（粘贴后点「粘贴并登录」）", edit.apiKey,
                                     sizeof(edit.apiKey), flags)) {
            g_settings.dirty = true;
        }
        ImGui::SameLine();
        if (theme::primaryButton("粘贴并登录", ImVec2(96.0f, 24.0f), trim(edit.apiKey)[0] != 0)) {
            const std::string key = trim(edit.apiKey);
            saveProviderKey(app, provider.id, key);
            startProviderTest(provider.id, trim(edit.baseUrl), key);
        }
        ImGui::SameLine();
        if (theme::ghostButton("退出登录", ImVec2(76.0f, 24.0f), loggedIn)) {
            snprintf(edit.apiKey, sizeof(edit.apiKey), "%s", "");
            saveProviderKey(app, provider.id, "");
            edit.testStatus.clear();
        }
        if (edit.testing) {
            ImGui::TextDisabled("正在通过 GET /models 验证…");
        } else if (!edit.testStatus.empty()) {
            const bool ok = edit.testStatus.rfind("OK", 0) == 0;
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImGui::ColorConvertU32ToFloat4(ok ? theme::kSuccess
                                                                    : theme::kDanger));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::Text("验证结果: %s", edit.testStatus.c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        } else if (loggedIn) {
            ImGui::TextDisabled("已保存 Key（点「粘贴并登录」可重新验证）");
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0.0f, 6.0f));
        ImGui::PopID();
    }
    if (grid) ImGui::EndTable();
}

void drawTierSection(StudioApp& app) {
    theme::sectionTitle("分级模型（tiers）");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("planner=规划 / vision=视觉理解 / recon=侦察 / fighter=执行 / synth=整理 / chat=闲聊；"
                           "每级独立 provider+model，保存后立即生效。");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    std::vector<std::string> providerIds;
    for (const auto& kv : app.config().providers()) providerIds.push_back(kv.first);
    if (ImGui::BeginTable("##tiers", 4,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                              ImGuiTableFlags_SizingStretchProp,
                          ImVec2(0.0f, 0.0f))) {
        ImGui::TableSetupColumn("tier", ImGuiTableColumnFlags_WidthFixed, 90.0f);
        ImGui::TableSetupColumn("provider", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("model", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("生效", ImGuiTableColumnFlags_WidthFixed, 220.0f);
        ImGui::TableHeadersRow();
        for (const char* tier : kTierNames) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushFont(theme::fonts().mono);
            ImGui::TextUnformatted(tier);
            ImGui::PopFont();
            ImGui::TableNextColumn();
            std::string currentProvider = g_settings.tierProvider[tier];
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::BeginCombo(("##tp_" + std::string(tier)).c_str(),
                                  currentProvider.empty() ? "(未绑定)" : currentProvider.c_str())) {
                if (ImGui::Selectable("(未绑定)", currentProvider.empty())) {
                    g_settings.tierProvider[tier] = "";
                    g_settings.tierModel[tier] = "";
                    g_settings.dirty = true;
                }
                for (const std::string& id : providerIds) {
                    if (ImGui::Selectable(id.c_str(), currentProvider == id)) {
                        g_settings.tierProvider[tier] = id;
                        const Provider* provider = app.config().provider(id);
                        if (provider && !provider->models.empty())
                            g_settings.tierModel[tier] = provider->models.front();
                        else
                            g_settings.tierModel[tier] = "";
                        g_settings.dirty = true;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::TableNextColumn();
            std::string currentModel = g_settings.tierModel[tier];
            const Provider* provider =
                currentProvider.empty() ? nullptr : app.config().provider(currentProvider);
            std::string preview = currentModel.empty() ? "(未选择)" : currentModel;
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::BeginCombo(("##tm_" + std::string(tier)).c_str(), preview.c_str())) {
                if (provider != nullptr && !provider->models.empty()) {
                    for (const std::string& model : provider->models) {
                        if (ImGui::Selectable(model.c_str(), currentModel == model)) {
                            g_settings.tierModel[tier] = model;
                            g_settings.dirty = true;
                        }
                    }
                } else {
                    ImGui::TextDisabled("先选 provider（或手动输入）");
                }
                ImGui::EndCombo();
            }
            ImGui::TableNextColumn();
            const ModelConfig* routed = app.config().route(tier);
            if (routed != nullptr) {
                ImGui::TextDisabled("%s · %s", routed->name.c_str(), routed->model.c_str());
            } else {
                ImGui::TextDisabled("(未配置)");
            }
        }
        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
}

void drawLocalVisionSection(StudioApp& app) {
    theme::sectionTitle("视觉模型（本地）");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("内置 Qwen2.5-VL-3B 已随安装包提供（无需下载）；如需更高精度可选 vl7b/自定义。"
                           "下载/启动调用 scripts/local_model.ps1（后台执行，日志显示在下方）。");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    std::string currentTier = app.config().visionModelTier();
    ImGui::SetNextItemWidth(180.0f);
    if (ImGui::BeginCombo("##vision_tier", currentTier.c_str())) {
        for (const char* tier : kVisionTiers) {
            if (ImGui::Selectable(tier, currentTier == tier)) {
                app.config().setVisionModelTier(tier, g_settings.customPath);
                g_settings.dirty = true;
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (theme::ghostButton("下载 / 安装所选档位", ImVec2(170.0f, 26.0f),
                           !g_settings.localBusy.load() && g_settings.store != nullptr)) {
        startLocalModelAction(app, "setup", currentTier == "builtin" ? "vl3b" : currentTier);
        app.config().setVisionModelTier(currentTier, g_settings.customPath);
    }
    ImGui::SameLine();
    if (theme::ghostButton("启动本地视觉服务", ImVec2(150.0f, 26.0f), !g_settings.localBusy.load())) {
        startLocalModelAction(app, "start", currentTier == "builtin" ? "vl3b" : currentTier);
    }
    ImGui::SameLine();
    if (theme::ghostButton("状态", ImVec2(60.0f, 26.0f), !g_settings.localBusy.load())) {
        startLocalModelAction(app, "status", currentTier);
    }
    ImGui::SameLine();
    if (theme::ghostButton("可下载档位", ImVec2(110.0f, 26.0f), !g_settings.localBusy.load())) {
        startLocalModelAction(app, "list-models", currentTier == "builtin" ? "vl3b" : currentTier);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("列出 tiny/balanced/vl3b/vl7b/minicpm 档位、大小、建议内存与已下载状态");
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::InputTextWithHint("##custom_path", "自定义模型路径（tier=custom 时使用）",
                                 g_settings.customPath, sizeof(g_settings.customPath))) {
        g_settings.dirty = true;
    }
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
    ImGui::BeginChild("##local_log", ImVec2(0.0f, 130.0f), ImGuiChildFlags_Border);
    {
        std::lock_guard<std::mutex> lock(g_settings.localMutex);
        if (!g_settings.localStatus.empty()) {
            textColored(g_settings.localBusy.load() ? theme::kWarn : theme::kSuccess, "%s",
                        g_settings.localStatus.c_str());
        }
        ImGui::PushFont(theme::fonts().mono);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        for (const std::string& line : g_settings.localLog) ImGui::TextUnformatted(line.c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
        if (g_settings.localLog.empty() && g_settings.localStatus.empty())
            ImGui::TextDisabled("尚无本地模型任务日志");
        if (g_settings.localBusy.load()) ImGui::SetScrollHereY(1.0f);
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

void drawFooter(StudioApp& app) {
    ImGui::Separator();
    if (theme::primaryButton("保存并热重载", ImVec2(140.0f, 30.0f))) saveAll(app);
    ImGui::SameLine();
    if (theme::ghostButton("重新加载", ImVec2(100.0f, 30.0f))) reloadAll(app);
    ImGui::SameLine();
    if (theme::ghostButton("JSON 预览", ImVec2(100.0f, 30.0f))) g_settings.showJsonPreview = true;
    ImGui::SameLine();
    if (g_settings.dirty) {
        textColored(theme::kWarn, "有未保存的修改");
    } else {
        ImGui::TextDisabled("已保存 · 修改后点「保存并热重载」立即生效");
    }
    if (g_settings.showJsonPreview) ImGui::OpenPopup("##json_preview");
    if (ImGui::BeginPopupModal("##json_preview", &g_settings.showJsonPreview,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        std::string json = g_settings.store ? g_settings.store->exportJson() : std::string();
        ImGui::PushFont(theme::fonts().mono);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
        ImGui::BeginChild("##json", ImVec2(720.0f, 420.0f), ImGuiChildFlags_Border);
        ImGui::TextUnformatted(json.c_str());
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::PopFont();
        if (theme::ghostButton("关闭", ImVec2(80.0f, 26.0f))) g_settings.showJsonPreview = false;
        ImGui::EndPopup();
    }
    // generic agent switches (kept here so everything is in one place)
    if (sectionHeader("运行 / 安全", false)) {
        ImGui::Checkbox("dry-run（不注入真实输入）", &studioChat().dryRun);
        ImGui::SameLine();
        ImGui::Checkbox("动作后自动验证", &studioChat().autoVerify);
        ImGui::SameLine();
        bool cvEnabled = studioCvEnabled();
        if (ImGui::Checkbox("CV 检测", &cvEnabled)) studioSetCvEnabled(cvEnabled);
    }
}

class SettingsPanelImpl : public StudioPanels {
public:
    const char* name() const override { return "Settings"; }
    void draw(StudioApp& app) override {
        initialize(app);
        theme::sectionTitle("设置");
        ImGui::SameLine();
        ImGui::TextDisabled("供应商 / API Key / 分级模型 / 本地视觉模型");
        ImGui::SameLine(ImGui::GetContentRegionMax().x - 220.0f);
        if (g_settings.store) {
            theme::pill(truncateUtf8(g_settings.store->path(), 30).c_str(), theme::kTextFaint);
        }
        theme::separatorY(4.0f);
        if (sectionHeader("API 供应商 / 密钥", true)) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted("预置 DeepSeek / Kimi / OpenAI / Qwen / 智谱 / Ollama 等；填 Key 后点「测试连接」"
                                   "验证（GET /models）。所有密钥只保存在本机 Public/config.json。");
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            std::vector<Provider> providers;
            for (const auto& kv : app.config().providers()) providers.push_back(kv.second);
            std::sort(providers.begin(), providers.end(),
                      [](const Provider& a, const Provider& b) { return a.id < b.id; });
            for (const Provider& provider : providers) drawProviderCard(app, provider);
        }
        if (sectionHeader("分级模型（tiers）", true)) drawTierSection(app);
        if (sectionHeader("视觉模型（本地）", true)) drawLocalVisionSection(app);
        drawFooter(app);
    }
};

}  // namespace

std::unique_ptr<StudioPanels> createStudioSettingsPanel() {
    return std::make_unique<SettingsPanelImpl>();
}


// ---------------------------------------------------- settings pages (0.0.9) --
// Account: Paperclip local account + linked software integrations
// API: list-style API management with add/edit/delete + merged local models
// Basic: language / theme / window style / preview / animations / security
// Plugins: existing PluginManager content (studio_plugins.cpp)

std::string accountDisplayName(StudioApp& app) {
    const std::string name = app.config().optStr("account_name", "");
    return name.empty() ? "本机用户" : name;
}

std::string machineId() {
    char computer[256] = {0};
    DWORD size = sizeof(computer);
    GetComputerNameA(computer, &size);
    std::string id = computer;
    if (id.empty()) id = "paperclip-local";
    return id;
}

bool integrationConnected(StudioApp& app, const std::string& id) {
    return app.config().optBool("integration_" + id, false);
}

void setIntegration(StudioApp& app, const std::string& id, bool connected) {
    app.config().setOption("integration_" + id, connected ? "1" : "0");
    if (g_settings.store) g_settings.store->save();
    theme::toast(connected ? ("已连接 " + id) : ("已断开 " + id));
}

void drawPaperclipAccountCard(StudioApp& app) {
    theme::sectionTitle("Paperclip 账号");
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
    ImGui::BeginChild("##paperclip_account", ImVec2(0.0f, 108.0f), ImGuiChildFlags_Border,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    const std::string displayName = accountDisplayName(app);
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddCircleFilled(ImVec2(pos.x + 34.0f, pos.y + 44.0f), 28.0f,
                        theme::withAlpha(theme::kPrimary, 40));
    dl->AddCircle(ImVec2(pos.x + 34.0f, pos.y + 44.0f), 28.0f,
                  theme::withAlpha(theme::kPrimary, 160), 40, 1.5f);
    const char initial =
        (displayName.empty() || (unsigned char)displayName[0] >= 0x80) ? 'P' : displayName[0];
    ImFont* titleFont = theme::fonts().title;
    char initialText[2] = {initial, 0};
    ImVec2 initialSize = titleFont->CalcTextSizeA(22.0f, FLT_MAX, 0.0f, initialText);
    dl->AddText(titleFont, 22.0f,
                ImVec2(pos.x + 34.0f - initialSize.x * 0.5f, pos.y + 44.0f - initialSize.y * 0.5f),
                theme::kPrimary, initialText);
    ImGui::SetCursorScreenPos(ImVec2(pos.x + 76.0f, pos.y + 16.0f));
    ImGui::PushFont(theme::fonts().title);
    ImGui::TextUnformatted(displayName.c_str());
    ImGui::PopFont();
    ImGui::SetCursorScreenPos(ImVec2(pos.x + 76.0f, pos.y + 44.0f));
    ImGui::TextDisabled("本机标识: %s · 本地账号（不联网）", machineId().c_str());
    ImGui::SetCursorScreenPos(ImVec2(pos.x + 76.0f, pos.y + 66.0f));
    ImGui::TextDisabled("头像/昵称仅保存在本机 config.json");
    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - 88.0f);
    if (theme::ghostButton("编辑账号", ImVec2(80.0f, 24.0f))) ImGui::OpenPopup("##edit_account");
    ImGui::EndChild();
    ImGui::PopStyleColor();
    if (ImGui::BeginPopupModal("##edit_account", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        static char nameBuffer[96] = "";
        if (ImGui::IsWindowAppearing())
            snprintf(nameBuffer, sizeof(nameBuffer), "%s", accountDisplayName(app).c_str());
        ImGui::TextUnformatted("昵称");
        ImGui::SetNextItemWidth(320.0f);
        ImGui::InputText("##account_name", nameBuffer, sizeof(nameBuffer));
        ImGui::TextDisabled("头像使用昵称首字母生成（本地概念，不联网）");
        ImGui::Separator();
        if (theme::primaryButton("保存", ImVec2(88.0f, 26.0f))) {
            app.config().setOption("account_name", nameBuffer);
            app.config().setOption("account_local_id", machineId());
            if (g_settings.store) g_settings.store->save();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (theme::ghostButton("取消", ImVec2(76.0f, 26.0f))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

void drawLinkedAccounts(StudioApp& app) {
    theme::sectionTitle("已链接软件账号");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::TextWrapped("VS Code / GitHub / Cloudflare 等集成通过插件 manifest 的 integrations 提供；"
                       "这里管理连接状态（插件目录见 Plugins 页）。");
    ImGui::PopStyleColor();
    struct Integration {
        const char* id;
        const char* name;
        const char* detail;
    };
    const Integration list[] = {
        {"vscode", "VS Code", "打开文件、跳转、创建 PR（插件 devtools 提供）"},
        {"github", "GitHub", "GitHub CLI 集成：仓库 / PR / issue"},
        {"cloudflare", "Cloudflare", "Workers 部署（插件 devtools 提供）"},
        {"ollama", "Ollama（本地模型）", "127.0.0.1:11434 · 本地推理服务"},
    };
    for (const Integration& integration : list) {
        ImGui::PushID(integration.id);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
        ImGui::BeginChild("##linked_row", ImVec2(0.0f, 64.0f), ImGuiChildFlags_Border,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        const bool connected = integrationConnected(app, integration.id);
        ImGui::PushFont(theme::fonts().title);
        ImGui::TextUnformatted(integration.name);
        ImGui::PopFont();
        ImGui::SameLine();
        theme::pill(connected ? "已连接" : "未连接",
                    connected ? theme::kSuccess : theme::kTextFaint);
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - 92.0f);
        if (connected) {
            if (theme::ghostButton("断开", ImVec2(76.0f, 24.0f)))
                setIntegration(app, integration.id, false);
        } else {
            if (theme::primaryButton("连接", ImVec2(76.0f, 24.0f)))
                setIntegration(app, integration.id, true);
        }
        ImGui::TextDisabled("%s", integration.detail);
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::PopID();
    }
}

void drawAccountPage(StudioApp& app) {
    drawPaperclipAccountCard(app);
    drawLinkedAccounts(app);
}

// --------------------------------------------------------------- API page ----
std::string providerStatusText(StudioApp& app, const Provider& provider) {
    (void)app;
    if (provider.local) return "本地";
    if (provider.apiKey.empty()) return "未配置 Key";
    return "已配置";
}

void editProviderPopup(StudioApp& app, const std::string& providerId) {
    ProviderEdit& edit = g_settings.edits[providerId];
    const std::string popupId = "##edit_provider_" + providerId;
    // screenshot helper: open the editor directly inside the same ID/window scope
    static bool envEditOpened = false;
    if (!envEditOpened && settingsEnvFlag("PC_STUDIO_API_EDIT")) {
        envEditOpened = true;
        ImGui::OpenPopup(popupId.c_str());
    }
    if (ImGui::BeginPopupModal(popupId.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        static bool loggedOnce = false;
        if (!loggedOnce) { loggedOnce = true; PC_LOGI("studio", "provider edit popup is visible"); }
        const Provider* provider = app.config().provider(providerId);
        ImGui::PushFont(theme::fonts().title);
        ImGui::Text("编辑 %s", providerId.c_str());
        ImGui::PopFont();
        if (ImGui::IsWindowAppearing() && provider != nullptr) {
            copyTo(edit.baseUrl, sizeof(edit.baseUrl), provider->baseUrl);
            copyTo(edit.apiKey, sizeof(edit.apiKey), provider->apiKey);
            copyTo(edit.models, sizeof(edit.models), makeModelsList(*provider));
        }
        static char displayName[128] = "";
        if (ImGui::IsWindowAppearing() && provider != nullptr)
            snprintf(displayName, sizeof(displayName), "%s",
                     provider->label.empty() ? provider->id.c_str() : provider->label.c_str());
        ImGui::TextUnformatted("显示名（聊天栏显示）");
        ImGui::SetNextItemWidth(420.0f);
        ImGui::InputText("##api_display_name", displayName, sizeof(displayName));
        ImGui::TextUnformatted("base_url");
        ImGui::SetNextItemWidth(420.0f);
        ImGui::InputText("##api_base", edit.baseUrl, sizeof(edit.baseUrl));
        ImGui::TextUnformatted("API Key");
        ImGui::SetNextItemWidth(420.0f);
        ImGui::InputText("##api_key", edit.apiKey, sizeof(edit.apiKey), ImGuiInputTextFlags_Password);
        ImGui::TextUnformatted("模型（逗号分隔）");
        ImGui::SetNextItemWidth(420.0f);
        ImGui::InputText("##api_models", edit.models, sizeof(edit.models));
        ImGui::TextDisabled("综合评分 / 上下文窗口等基础信息可在模型列表里查看");
        if (!edit.testStatus.empty()) {
            textColored(edit.testStatus.rfind("OK", 0) == 0 ? theme::kSuccess : theme::kDanger, "%s",
                        edit.testStatus.c_str());
        }
        ImGui::Separator();
        if (theme::primaryButton("保存", ImVec2(84.0f, 26.0f))) {
            if (provider != nullptr) {
                Provider updated = *provider;
                updated.label = trim(displayName).empty() ? provider->id : trim(displayName);
                updated.baseUrl = normalizeBaseUrl(edit.baseUrl);
                updated.apiKey = trim(edit.apiKey);
                updated.models = splitModels(edit.models);
                app.config().setProvider(updated);
                if (g_settings.store) g_settings.store->save();
                copyTo(edit.baseUrl, sizeof(edit.baseUrl), updated.baseUrl);
                edit.userEdited = false;
                g_settings.needsSync = false;
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (theme::ghostButton("测试连接", ImVec2(90.0f, 26.0f), !edit.testing))
            startProviderTest(providerId, trim(edit.baseUrl), trim(edit.apiKey));
        ImGui::SameLine();
        if (theme::ghostButton("取消", ImVec2(76.0f, 26.0f))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

void addProviderPopup(StudioApp& app) {
    if (!ImGui::BeginPopupModal("##add_provider", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        return;
    ImGui::PushFont(theme::fonts().title);
    ImGui::TextUnformatted("添加 API");
    ImGui::PopFont();
    ImGui::TextDisabled("选择添加方式");
    ImGui::Separator();
    if (ImGui::Selectable("① 自定义 API（base_url / key / model / 名称）")) {
        Provider provider;
        provider.id = "custom-" + std::to_string((int)app.config().providers().size() + 1);
        provider.label = "自定义 API";
        provider.kind = "language";
        provider.models = {"gpt-4o-mini"};
        app.config().setProvider(provider);
        if (g_settings.store) g_settings.store->save();
        g_settings.edits[provider.id] = ProviderEdit();
        ImGui::CloseCurrentPopup();
    }
    if (ImGui::Selectable("② 已知 API（DeepSeek / OpenAI / Claude / Qwen / Kimi / 智谱 / OpenRouter…）")) {
        for (const Provider& preset : defaultProviderTemplates()) {
            if (app.config().provider(preset.id) != nullptr) continue;
            app.config().setProvider(preset);
            g_settings.edits[preset.id] = ProviderEdit();
        }
        if (g_settings.store) g_settings.store->save();
        theme::toast("已添加内置 API 模板（填 Key 即可用）");
        ImGui::CloseCurrentPopup();
    }
    if (ImGui::Selectable("③ 本地模型（跳转到本地模型管理）")) {
        Provider local;
        local.id = "paperclip-local";
        local.label = "Paperclip 本地模型（llama-server）";
        local.baseUrl = "http://127.0.0.1:8080/v1";
        local.kind = "language";
        local.local = true;
        local.models = {"qwen2.5-1.5b-instruct"};
        if (app.config().provider(local.id) == nullptr) app.config().setProvider(local);
        if (g_settings.store) g_settings.store->save();
        theme::toast("已添加本地模型 provider，下方可下载/启动");
        ImGui::CloseCurrentPopup();
    }
    ImGui::Separator();
    if (theme::ghostButton("取消", ImVec2(76.0f, 26.0f))) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}



void saveProviderRow(StudioApp& app, Provider& provider, ProviderEdit& edit) {
    provider.baseUrl = normalizeBaseUrl(edit.baseUrl);
    provider.apiKey = trim(edit.apiKey);
    if (!trim(edit.models).empty()) provider.models = splitModels(edit.models);
    copyTo(edit.baseUrl, sizeof(edit.baseUrl), provider.baseUrl);
    app.config().setProvider(provider);
    if (g_settings.store) g_settings.store->save();
    edit.userEdited = true;
    g_settings.dirty = false;
}

void testProviderRow(StudioApp& app, Provider& provider, ProviderEdit& edit) {
    const std::string base = normalizeBaseUrl(edit.baseUrl);
    if (base.empty()) {
        edit.testStatus = "请先填 base_url";
        return;
    }
    if (trim(edit.apiKey).empty() && !provider.local) {
        edit.testStatus = "请填 API Key";
        return;
    }
    saveProviderRow(app, provider, edit);
    startProviderTest(provider.id, provider.baseUrl, provider.apiKey);
}

// ---------------------------------------------------------- tier routing ----
// Clear routing table for planner / chat / coding / vision / recon / fighter /
// synth: purpose + provider + model (with text/vision badge) + effective state.
struct TierRouteDef {
    const char* id;
    const char* purpose;
    bool vision;
};

const TierRouteDef kRouteTiers[] = {
    {"planner", "规划决策（拆任务/选工具）", false},
    {"chat", "对话 / 快速反应", false},
    {"coding", "代码与命令", false},
    {"vision", "看图识别（截图/验证码）", true},
    {"recon", "侦察 / 信息收集", false},
    {"fighter", "执行动作（点击/输入）", false},
    {"synth", "总结 / 整理输出", false},
};

std::vector<std::string> configuredProviderIds(StudioApp& app) {
    std::vector<std::string> ids;
    for (const auto& kv : app.config().providers()) {
        if (!kv.second.apiKey.empty() || kv.second.local) ids.push_back(kv.first);
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

const char* providerKindBadge(const Provider& provider) {
    if (provider.kind == "vision") return "视觉";
    if (provider.kind == "both") return "多模态";
    return "文本";
}

bool providerFitsTier(const Provider& provider, bool visionTier) {
    if (visionTier) return provider.kind != "language";
    return provider.kind != "vision";
}

void persistTierRoute(StudioApp& app, const std::string& tier, const std::string& providerId,
                      const std::string& model) {
    app.config().setTier(tier, providerId, model);
    g_settings.tierProvider[tier] = providerId;
    g_settings.tierModel[tier] = model;
    if (g_settings.store) g_settings.store->save();
}

void autoAssignTiers(StudioApp& app) {
    const std::vector<std::string> ids = configuredProviderIds(app);
    auto pick = [&](std::initializer_list<const char*> preferred, bool visionTier,
                    std::string* outProvider, std::string* outModel) {
        auto findCandidate = [&](const std::string& id) -> const Provider* {
            if (std::find(ids.begin(), ids.end(), id) == ids.end()) return nullptr;
            const Provider* provider = app.config().provider(id);
            if (provider == nullptr || provider->models.empty()) return nullptr;
            if (!providerFitsTier(*provider, visionTier)) return nullptr;
            return provider;
        };
        for (const char* name : preferred) {
            if (const Provider* provider = findCandidate(name)) {
                *outProvider = provider->id;
                *outModel = provider->models.front();
                return true;
            }
        }
        for (const std::string& id : ids) {
            if (const Provider* provider = findCandidate(id)) {
                *outProvider = provider->id;
                *outModel = provider->models.front();
                return true;
            }
        }
        return false;
    };
    std::string visionProvider, visionModel;
    // Advanced tiers should use an OpenAI/GPT-class model when a configured
    // OpenRouter/OpenAI key exists; routine tiers remain on low-cost DeepSeek.
    std::string advancedProvider, advancedModel;
    const bool haveAdvanced = pick({"openrouter", "openai"}, false, &advancedProvider, &advancedModel);
    std::string routineProvider, routineModel;
    const bool haveRoutine = pick({"deepseek", "moonshot", "qwen", "zhipu"}, false,
                                   &routineProvider, &routineModel);
    std::string textProvider, textModel;
    const bool haveText = haveRoutine || haveAdvanced;
    if (haveRoutine) { textProvider = routineProvider; textModel = routineModel; }
    else if (haveAdvanced) { textProvider = advancedProvider; textModel = advancedModel; }
    const bool haveVision = pick({"zhipu", "qwen", "openai", "paperclip-local-vl", "ollama"}, true,
                                 &visionProvider, &visionModel);
    int assigned = 0;
    for (const TierRouteDef& def : kRouteTiers) {
        if (def.vision) {
            if (haveVision) {
                persistTierRoute(app, def.id, visionProvider, visionModel);
                ++assigned;
            }
        } else if (def.id == std::string("planner") || def.id == std::string("coding") ||
                   def.id == std::string("synth")) {
            if (haveAdvanced) {
                persistTierRoute(app, def.id, advancedProvider, advancedModel);
                ++assigned;
            } else if (haveText) {
                persistTierRoute(app, def.id, textProvider, textModel);
                ++assigned;
            }
        } else if (haveRoutine) {
            // Chat/fighter/recon are frequent, lower-cost work: prefer DeepSeek.
            persistTierRoute(app, def.id, routineProvider, routineModel);
            ++assigned;
        } else if (haveText) {
            persistTierRoute(app, def.id, textProvider, textModel);
            ++assigned;
        }
    }
    theme::toast("已按任务级别分配 " + std::to_string(assigned) + " 条路由（高级优先 GPT/ OpenRouter，常规优先 DeepSeek）");
    PC_LOGI("studio", "auto tier routing: advanced=%s/%s routine=%s/%s vision=%s/%s",
            advancedProvider.c_str(), advancedModel.c_str(), routineProvider.c_str(), routineModel.c_str(),
            visionProvider.c_str(), visionModel.c_str());
}

void drawTierRouting(StudioApp& app) {
    static bool autoTierDone = false;
    if (!autoTierDone && settingsEnvFlag("PC_STUDIO_TIER_AUTO")) {
        autoTierDone = true;
        autoAssignTiers(app);
    }
    if (settingsEnvFlag("PC_STUDIO_TIER_ROUTING")) ImGui::SetScrollHereY(0.35f);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(
        "每条路由决定该阶段使用的 provider/model（planner 规划 / chat 对话 / coding 代码 / "
        "vision 看图 / recon 侦察 / fighter 执行 / synth 总结）；修改立即写 config.json 并热重载。");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    if (theme::primaryButton("自动分配（按已配置 Key）", ImVec2(210.0f, 26.0f)))
        autoAssignTiers(app);
    ImGui::SameLine();
    if (theme::ghostButton("保存路由", ImVec2(90.0f, 26.0f))) {
        if (g_settings.store) g_settings.store->save();
        theme::toast("分级路由已保存并热重载");
    }
    ImGui::Separator();
    const std::vector<std::string> ids = configuredProviderIds(app);
    bool visionWarn = false;
    {
        auto visionBinding = app.config().tiers().find("vision");
        std::string visionProviderId =
            visionBinding != app.config().tiers().end() ? visionBinding->second.providerId : "";
        std::string visionModel =
            visionBinding != app.config().tiers().end() ? visionBinding->second.model : "";
        if (visionModel.empty()) {
            if (const ModelConfig* routed = app.config().route("vision")) {
                visionModel = routed->model;
                for (const auto& kv : app.config().providers()) {
                    for (const std::string& candidate : kv.second.models) {
                        if (candidate == routed->model) {
                            visionProviderId = kv.first;
                            break;
                        }
                    }
                    if (!visionProviderId.empty()) break;
                }
            }
        }
        const Provider* visionProvider =
            visionProviderId.empty() ? nullptr : app.config().provider(visionProviderId);
        const bool usable = visionProvider != nullptr && !visionModel.empty() &&
                            (visionProvider->local || !visionProvider->apiKey.empty()) &&
                            visionProvider->kind != "language";
        visionWarn = !usable;
    }
    if (visionWarn || settingsEnvFlag("PC_STUDIO_TIER_WARN")) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kWarn));
        ImGui::TextWrapped(
            "视觉模型未配置：看图 / 验证码 / 图像识别不可用，请在下方 vision 行选择视觉 provider 与模型。");
        ImGui::PopStyleColor();
    }
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(6.0f, 2.0f));
    if (ImGui::BeginTable("##tier_routes", 4,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingStretchProp,
                          ImVec2(0.0f, 0.0f))) {
        ImGui::TableSetupColumn("路由 / 作用", ImGuiTableColumnFlags_WidthStretch, 0.36f);
        ImGui::TableSetupColumn("provider", ImGuiTableColumnFlags_WidthStretch, 0.22f);
        ImGui::TableSetupColumn("model", ImGuiTableColumnFlags_WidthStretch, 0.22f);
        ImGui::TableSetupColumn("生效", ImGuiTableColumnFlags_WidthStretch, 0.20f);
        ImGui::TableHeadersRow();
        for (const TierRouteDef& def : kRouteTiers) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushFont(theme::fonts().mono);
            ImGui::TextUnformatted(def.id);
            ImGui::PopFont();
            ImGui::SameLine();
            ImGui::TextDisabled("%s", def.purpose);
            auto binding = app.config().tiers().find(def.id);
            std::string boundProvider =
                binding != app.config().tiers().end() ? binding->second.providerId : "";
            std::string boundModel =
                binding != app.config().tiers().end() ? binding->second.model : "";
            // Effective value: legacy route() may resolve a model even when no
            // explicit tier binding exists; show it so the table reflects reality.
            if (boundModel.empty()) {
                if (const ModelConfig* routed = app.config().route(def.id)) {
                    boundModel = routed->model;
                    if (boundProvider.empty()) {
                        for (const auto& kv : app.config().providers()) {
                            bool found = false;
                            for (const std::string& candidate : kv.second.models) {
                                if (candidate == routed->model) {
                                    boundProvider = kv.first;
                                    found = true;
                                    break;
                                }
                            }
                            if (found) break;
                        }
                    }
                }
            }
            // provider combo
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::BeginCombo(("##tier_provider_" + std::string(def.id)).c_str(),
                                  boundProvider.empty() ? "(未设置)" : boundProvider.c_str())) {
                if (ImGui::Selectable("(未设置)", boundProvider.empty()))
                    persistTierRoute(app, def.id, "", "");
                for (const std::string& id : ids) {
                    const Provider* provider = app.config().provider(id);
                    if (provider == nullptr || !providerFitsTier(*provider, def.vision)) continue;
                    const std::string label = id + " · " + providerKindBadge(*provider);
                    if (ImGui::Selectable(label.c_str(), id == boundProvider)) {
                        const std::string model =
                            provider->models.empty() ? "" : provider->models.front();
                        persistTierRoute(app, def.id, id, model);
                    }
                }
                ImGui::EndCombo();
            }
            // model combo
            ImGui::TableNextColumn();
            const Provider* bound = boundProvider.empty() ? nullptr
                                                          : app.config().provider(boundProvider);
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::BeginCombo(("##tier_model_" + std::string(def.id)).c_str(),
                                  boundModel.empty() ? "(未选择)" : boundModel.c_str())) {
                if (bound == nullptr) {
                    ImGui::TextDisabled("先选 provider");
                } else {
                    for (const std::string& model : bound->models) {
                        const std::string label = model + " · " + providerKindBadge(*bound);
                        if (ImGui::Selectable(label.c_str(), model == boundModel))
                            persistTierRoute(app, def.id, boundProvider, model);
                    }
                }
                ImGui::EndCombo();
            }
            // effective state
            ImGui::TableNextColumn();
            if (const ModelConfig* routed = app.config().route(def.id)) {
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImGui::ColorConvertU32ToFloat4(theme::kSuccess));
                ImGui::TextUnformatted(routed->model.c_str());
                ImGui::PopStyleColor();
            } else {
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImGui::ColorConvertU32ToFloat4(theme::kDanger));
                ImGui::TextUnformatted("未配置");
                ImGui::PopStyleColor();
            }
            if (def.vision) {
                const Provider* visionProvider = boundProvider.empty()
                                                     ? nullptr
                                                     : app.config().provider(boundProvider);
                const bool usable =
                    visionProvider != nullptr && !boundModel.empty() &&
                    (visionProvider->local || !visionProvider->apiKey.empty()) &&
                    visionProvider->kind != "language";
                if (!usable) visionWarn = true;
            }
        }
        ImGui::EndTable();
    }

}

const char* kWebProviders[] = {"auto", "bing", "ddg", "tavily", "brave", "serpapi"};
const char* kWebProviderLabels[] = {"自动（先 Bing RSS，再匿名 DDG；当前网络可能限速）",
                                    "Bing RSS（无需 Key）", "匿名 DuckDuckGo（无需 Key）", "Tavily",
                                    "Brave Search", "SerpAPI"};

int countOccurrences(const std::string& haystack, const std::string& needle) {
    int count = 0;
    size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

std::string webSearchProbe(const std::string& provider, const std::string& key,
                           const std::string& baseUrl, int maxResults, int timeoutMs) {
    char buf[360];
    const int timeoutSec = std::max(3, timeoutMs / 1000);
    std::string effective = provider;
    if (effective == "auto") {
        if (!key.empty()) {
            effective = "tavily";
        } else {
            // auto without a key: Bing RSS first, then the caller shows the DDG
            // anonymous fallback — never pretend the network succeeded.
            effective = "bing";
        }
    }
    const std::string base = trim(baseUrl);
    const std::string query = "Paperclip test";
    auto needKey = [&](const char* name) {
        snprintf(buf, sizeof(buf), "%s 需要 API Key（到本区填入后测试）", name);
        return std::string(buf);
    };
    if (effective == "bing") {
        std::string url = base.empty() ? "https://www.bing.com/search" : base;
        url += (url.find('?') == std::string::npos ? "?" : "&") +
               std::string("format=rss&q=Paperclip+web+search+test&count=") +
               std::to_string(maxResults);
        HttpResponse resp =
            Http::get(url, {"User-Agent: Mozilla/5.0 (Windows NT 10.0) Paperclip/1.0",
                            "Accept: application/rss+xml,application/xml,text/xml"},
                      timeoutSec);
        if (!resp.error.empty())
            snprintf(buf, sizeof(buf), "Bing RSS 请求失败（可能被限速/拦截）: %s",
                     truncateUtf8(resp.error, 80).c_str());
        else if (resp.status < 200 || resp.status >= 300)
            snprintf(buf, sizeof(buf), "Bing RSS HTTP %ld · %s", resp.status,
                     truncateUtf8(resp.body, 70).c_str());
        else {
            const int items = countOccurrences(resp.body, "<item");
            if (items > 0)
                snprintf(buf, sizeof(buf), "Bing RSS · http=%ld · %d 条结果", resp.status, items);
            else
                snprintf(buf, sizeof(buf), "Bing RSS 无结果（可能被 WAF/限速）· http=%ld",
                         resp.status);
        }
        return buf;
    }
    if (effective == "ddg") {
        std::string url = base.empty() ? "https://api.duckduckgo.com/?q=Paperclip+test&format=json&no_html=1"
                                       : base + (base.find('?') == std::string::npos ? "?" : "&") +
                                             "q=Paperclip+test&format=json&no_html=1";
        HttpResponse resp = Http::get(url, {"User-Agent: Paperclip/1.0"}, timeoutSec);
        if (!resp.error.empty())
            snprintf(buf, sizeof(buf), "DDG 匿名搜索失败（可能超时/被网络阻断）: %s",
                     truncateUtf8(resp.error, 90).c_str());
        else if (resp.status < 200 || resp.status >= 300)
            snprintf(buf, sizeof(buf), "DDG 返回 HTTP %ld · %s", resp.status,
                     truncateUtf8(resp.body, 80).c_str());
        else
            snprintf(buf, sizeof(buf), "匿名 DDG · http=%ld · %d 条结果（无需 Key，可能超时）",
                     resp.status, countOccurrences(resp.body, "\"FirstURL\""));
        return buf;
    }
    if (effective == "tavily") {
        if (trim(key).empty()) return needKey("Tavily");
        std::string url = base.empty() ? "https://api.tavily.com/search" : base;
        std::string body = "{\"api_key\":\"" + trim(key) + "\",\"query\":\"" + query +
                           "\",\"max_results\":" + std::to_string(maxResults) +
                           ",\"include_answer\":false}";
        HttpResponse resp = Http::postJson(url, body, {"Content-Type: application/json"}, timeoutSec);
        if (!resp.error.empty())
            snprintf(buf, sizeof(buf), "Tavily 请求失败: %s", truncateUtf8(resp.error, 90).c_str());
        else if (resp.status < 200 || resp.status >= 300)
            snprintf(buf, sizeof(buf), "Tavily HTTP %ld · %s", resp.status,
                     truncateUtf8(resp.body, 80).c_str());
        else
            snprintf(buf, sizeof(buf), "Tavily · http=%ld · %d 条结果", resp.status,
                     countOccurrences(resp.body, "\"url\""));
        return buf;
    }
    if (effective == "brave") {
        if (trim(key).empty()) return needKey("Brave Search");
        std::string url = base.empty() ? "https://api.search.brave.com/res/v1/web/search" : base;
        url += (url.find('?') == std::string::npos ? "?" : "&") + std::string("q=Paperclip+test&count=") +
               std::to_string(maxResults);
        HttpResponse resp =
            Http::get(url, {"Accept: application/json", "X-Subscription-Token: " + trim(key)},
                      timeoutSec);
        if (!resp.error.empty())
            snprintf(buf, sizeof(buf), "Brave 请求失败: %s", truncateUtf8(resp.error, 90).c_str());
        else if (resp.status < 200 || resp.status >= 300)
            snprintf(buf, sizeof(buf), "Brave HTTP %ld · %s", resp.status,
                     truncateUtf8(resp.body, 80).c_str());
        else
            snprintf(buf, sizeof(buf), "Brave · http=%ld · %d 条结果", resp.status,
                     countOccurrences(resp.body, "\"url\""));
        return buf;
    }
    if (effective == "serpapi") {
        if (trim(key).empty()) return needKey("SerpAPI");
        std::string url = base.empty() ? "https://serpapi.com/search.json" : base;
        url += (url.find('?') == std::string::npos ? "?" : "&") +
               std::string("engine=google&q=Paperclip+test&num=") + std::to_string(maxResults) +
               "&api_key=" + trim(key);
        HttpResponse resp = Http::get(url, {"User-Agent: Paperclip/1.0"}, timeoutSec);
        if (!resp.error.empty())
            snprintf(buf, sizeof(buf), "SerpAPI 请求失败: %s", truncateUtf8(resp.error, 90).c_str());
        else if (resp.status < 200 || resp.status >= 300)
            snprintf(buf, sizeof(buf), "SerpAPI HTTP %ld · %s", resp.status,
                     truncateUtf8(resp.body, 80).c_str());
        else
            snprintf(buf, sizeof(buf), "SerpAPI · http=%ld · %d 条结果", resp.status,
                     countOccurrences(resp.body, "\"link\""));
        return buf;
    }
    return "未知 provider";
}

void startWebSearchTest() {
    if (g_settings.webThread.joinable()) g_settings.webThread.join();
    {
        std::lock_guard<std::mutex> lock(g_settings.webMutex);
        g_settings.webBusy = true;
        g_settings.webTestStatus = "测试中…";
    }
    const std::string provider = kWebProviders[g_settings.webProvider];
    const std::string key = trim(g_settings.webKey);
    const std::string base = trim(g_settings.webBaseUrl);
    const int maxResults = g_settings.webMaxResults;
    const int timeoutMs = g_settings.webTimeoutMs;
    g_settings.webThread = std::thread([provider, key, base, maxResults, timeoutMs]() {
        const double t0 = wallClockMs();
        std::string result = webSearchProbe(provider, key, base, maxResults, timeoutMs);
        char buffer[420];
        snprintf(buffer, sizeof(buffer), "%s  (%.0f ms)", result.c_str(), wallClockMs() - t0);
        std::lock_guard<std::mutex> lock(g_settings.webMutex);
        g_settings.webBusy = false;
        g_settings.webTestStatus = buffer;
        PC_LOGI("studio", "web search test %s: %s", provider.c_str(), buffer);
    });
}

void drawApiPage(StudioApp& app) {
    if (g_settings.needsSync) {
        refreshProviderEdits(app, true);
        const WebSearchConfig& ws = app.config().webSearch();
        g_settings.webProvider = 0;
        for (int i = 0; i < (int)(sizeof(kWebProviders) / sizeof(kWebProviders[0])); ++i)
            if (ws.provider == kWebProviders[i]) g_settings.webProvider = i;
        copyTo(g_settings.webKey, sizeof(g_settings.webKey), ws.apiKey);
        copyTo(g_settings.webBaseUrl, sizeof(g_settings.webBaseUrl), ws.baseUrl);
        g_settings.webEnabled = ws.enabled;
        g_settings.webDdgFallback = ws.ddgFallback;
        g_settings.webMaxResults = ws.maxResults;
        g_settings.webTimeoutMs = ws.timeoutMs;
        g_settings.needsSync = false;
    }
    static bool autoTestDone = false;
    if (!autoTestDone && settingsEnvFlag("PC_STUDIO_API_TEST")) {
        autoTestDone = true;
        std::vector<Provider> ordered;
        for (const auto& kv : app.config().providers()) {
            if (!kv.second.apiKey.empty()) ordered.push_back(kv.second);
        }
        if (!ordered.empty()) {
            const Provider& target = ordered.front();
            ProviderEdit& edit = g_settings.edits[target.id];
            copyTo(edit.baseUrl, sizeof(edit.baseUrl), target.baseUrl);
            copyTo(edit.apiKey, sizeof(edit.apiKey), target.apiKey);
            startProviderTest(target.id, normalizeBaseUrl(target.baseUrl), target.apiKey);
        }
    }
    static bool autoEditDone = false;
    static bool autoEditRequested = false;
    if (!autoEditDone && settingsEnvFlag("PC_STUDIO_API_EDIT")) {
        autoEditDone = true;
        autoEditRequested = true;
    }
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(
        "已在 config.txt 中的 DeepSeek 等 key 会自动显示为「已配置」；只有配置了 Key 的模型会出现在"
        "输入框的模型选择器里。视觉模型不能当聊天模型，请在下方「分级路由」为 vision 选择看图模型。"
        "每行可直接填 Key 并点「测试」验证（GET /models）。");
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    if (theme::primaryButton("+ 添加", ImVec2(96.0f, 26.0f))) {
        g_settings.apiAddOpen = !g_settings.apiAddOpen;
        if (!g_settings.apiAddOpen) g_settings.showKnownPresets = false;
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%d 个 provider", (int)app.config().providers().size());
    // ---- inline add chooser: custom / known preset list / local models ----
    if (g_settings.apiAddOpen) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
        ImGui::BeginChild("##api_add_chooser", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Border |
                                                                     ImGuiChildFlags_AutoResizeY);
        ImGui::TextDisabled("选择添加方式：");
        if (theme::primaryButton("自定义 API", ImVec2(132.0f, 26.0f))) {
            g_settings.showCustomForm = !g_settings.showCustomForm;
        }
        if (settingsEnvFlag("PC_STUDIO_API_ADD_FORM")) g_settings.showCustomForm = true;
        if (g_settings.showCustomForm) {
            static char customName[128] = "自定义 API";
            static char customBase[512] = "";
            static char customKey[512] = "";
            static char customModels[256] = "gpt-4o-mini";
            ImGui::Separator();
            ImGui::TextDisabled("填充字段后点「添加」（base_url 必填）：");
            ImGui::SetNextItemWidth(180.0f);
            ImGui::InputTextWithHint("##custom_name", "显示名", customName, sizeof(customName));
            ImGui::SameLine();
            ImGui::SetNextItemWidth(300.0f);
            ImGui::InputTextWithHint("##custom_base", "base_url 必填，如 https://api.deepseek.com",
                                     customBase, sizeof(customBase));
            ImGui::SameLine();
            ImGui::SetNextItemWidth(240.0f);
            ImGui::InputTextWithHint("##custom_key", "API Key", customKey, sizeof(customKey),
                                     ImGuiInputTextFlags_Password);
            ImGui::SetNextItemWidth(300.0f);
            ImGui::InputTextWithHint("##custom_models", "models（逗号分隔）", customModels,
                                     sizeof(customModels));
            ImGui::SameLine();
            const bool valid = !trim(std::string(customBase)).empty();
            if (theme::primaryButton("添加", ImVec2(80.0f, 24.0f), valid)) {
                Provider provider;
                provider.id = "custom-" + std::to_string((int)app.config().providers().size() + 1);
                provider.label = trim(customName).empty() ? "自定义 API" : trim(customName);
                provider.baseUrl = normalizeBaseUrl(customBase);
                provider.apiKey = trim(customKey);
                provider.kind = "language";
                provider.models = splitModels(customModels);
                if (provider.models.empty()) provider.models = {"gpt-4o-mini"};
                app.config().setProvider(provider);
                if (g_settings.store) g_settings.store->save();
                ProviderEdit fresh;
                copyTo(fresh.baseUrl, sizeof(fresh.baseUrl), provider.baseUrl);
                copyTo(fresh.apiKey, sizeof(fresh.apiKey), provider.apiKey);
                copyTo(fresh.models, sizeof(fresh.models), makeModelsList(provider));
                g_settings.edits[provider.id] = fresh;
                g_settings.showCustomForm = false;
                g_settings.apiAddOpen = false;
                theme::toast("已添加 " + provider.id + "，点「测试」验证连通性");
            }
            if (!valid) {
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImGui::ColorConvertU32ToFloat4(theme::kDanger));
                ImGui::TextUnformatted("base_url 不能为空");
                ImGui::PopStyleColor();
            }
            ImGui::SameLine();
            if (theme::ghostButton("取消", ImVec2(70.0f, 24.0f))) g_settings.showCustomForm = false;
        }
        ImGui::SameLine();
        if (theme::ghostButton("已知 API 预设", ImVec2(132.0f, 26.0f))) {
            g_settings.showKnownPresets = !g_settings.showKnownPresets;
        }
        ImGui::SameLine();
        if (theme::ghostButton("本地模型", ImVec2(120.0f, 26.0f))) {
            Provider local;
            local.id = "paperclip-local";
            local.label = "Paperclip 本地模型（llama-server）";
            local.baseUrl = "http://127.0.0.1:8080/v1";
            local.kind = "language";
            local.local = true;
            local.models = {"qwen2.5-1.5b-instruct"};
            if (app.config().provider(local.id) == nullptr) app.config().setProvider(local);
            if (g_settings.store) g_settings.store->save();
            g_settings.localOpen = true;
            g_settings.apiAddOpen = false;
            theme::toast("已添加本地模型 provider（下方展开可下载/启动）");
        }
        if (g_settings.showKnownPresets) {
            ImGui::Separator();
            ImGui::TextDisabled("选择内置预设（加入列表后填 Key 即可）：");
            int added = 0;
            for (const Provider& preset : defaultProviderTemplates()) {
                if (app.config().provider(preset.id) != nullptr) continue;
                ImGui::PushID(preset.id.c_str());
                if (theme::ghostButton((preset.label.empty() ? preset.id : preset.label).c_str(),
                                       ImVec2(180.0f, 24.0f))) {
                    app.config().setProvider(preset);
                    if (g_settings.store) g_settings.store->save();
                    g_settings.edits[preset.id] = ProviderEdit();
                    theme::toast("已添加 " + preset.id + "，填 Key 后测试");
                    ++added;
                }
                ImGui::SameLine();
                ImGui::TextDisabled("%s · %s", preset.kind.c_str(),
                                    preset.local ? "本地" : preset.baseUrl.c_str());
                ImGui::PopID();
                if (added > 0) break;
            }
            if (added == 0 &&
                (int)app.config().providers().size() >= (int)defaultProviderTemplates().size()) {
                ImGui::TextDisabled("内置预设都已添加");
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }
    ImGui::Separator();
    // ---- provider rows: status + inline key + test, no "add" detour needed ----
    std::vector<Provider> providers;
    for (const auto& kv : app.config().providers()) providers.push_back(kv.second);
    std::sort(providers.begin(), providers.end(),
              [](const Provider& a, const Provider& b) { return a.id < b.id; });
    if (providers.empty()) {
        ImGui::TextDisabled("还没有 API。点「+ 添加」创建自定义 / 已知预设 / 本地模型。");
    }
    for (const Provider& provider : providers) {
        // make sure the edit buffer exists for providers added at runtime
        if (g_settings.edits.find(provider.id) == g_settings.edits.end()) {
            ProviderEdit fresh;
            copyTo(fresh.baseUrl, sizeof(fresh.baseUrl), provider.baseUrl);
            copyTo(fresh.apiKey, sizeof(fresh.apiKey), provider.apiKey);
            copyTo(fresh.models, sizeof(fresh.models), makeModelsList(provider));
            g_settings.edits[provider.id] = fresh;
        }
        ProviderEdit& edit = g_settings.edits[provider.id];
        ImGui::PushID(provider.id.c_str());
        bool openEditRequested = autoEditRequested;
        if (autoEditRequested) autoEditRequested = false;
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kCard));
        ImGui::BeginChild("##api_row", ImVec2(0.0f, 0.0f),
                          ImGuiChildFlags_Border | ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollWithMouse);
        // line 1: display name + provider + type + status + actions
        ImGui::PushFont(theme::fonts().title);
        ImGui::TextUnformatted(provider.label.empty() ? provider.id.c_str() : provider.label.c_str());
        ImGui::PopFont();
        ImGui::SameLine();
        theme::pill(provider.id.c_str(), theme::kPrimary);
        ImGui::SameLine();
        theme::pill(provider.kind.c_str(),
                    provider.kind == "vision" ? theme::kAccent
                                              : (provider.kind == "both" ? theme::kSuccess
                                                                         : theme::kTextFaint));
        ImGui::SameLine();
        const bool enabled = app.config().optBool("provider_enabled_" + provider.id, true);
        const bool configured = !provider.apiKey.empty() || provider.local;
        ImU32 statusColor = provider.local ? theme::kAccent
                             : !enabled ? theme::kTextFaint
                             : configured ? theme::kSuccess
                                         : theme::kWarn;
        theme::pill(provider.local ? "本地" : (configured ? "已配置" : "未配置 Key"), statusColor);
        if (!edit.testing && !edit.testStatus.empty()) {
            const bool ok = edit.testStatus.rfind("OK", 0) == 0;
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImGui::ColorConvertU32ToFloat4(ok ? theme::kSuccess
                                                                    : theme::kDanger));
            ImGui::TextUnformatted(truncateUtf8(edit.testStatus, 42).c_str());
            ImGui::PopStyleColor();
        }
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - 230.0f);
        bool enabledToggle = enabled;
        if (ImGui::Checkbox("启用", &enabledToggle)) {
            app.config().setOption("provider_enabled_" + provider.id, enabledToggle ? "1" : "0");
            if (g_settings.store) g_settings.store->save();
        }
        ImGui::SameLine();
        if (theme::ghostButton("编辑", ImVec2(52.0f, 22.0f))) openEditRequested = true;
        ImGui::SameLine();
        if (theme::ghostButton("删除", ImVec2(52.0f, 22.0f))) {
            app.config().removeProvider(provider.id);
            g_settings.edits.erase(provider.id);
            if (g_settings.store) g_settings.store->save();
            theme::toast("已删除 " + provider.id);
            ImGui::EndChild();
            ImGui::PopStyleColor();
            ImGui::PopID();
            break;
        }
        // line 2: inline base_url + model list (editable without opening 编辑)
        ImGui::SetNextItemWidth(330.0f);
        if (ImGui::InputTextWithHint("##api_inline_base", "base_url（如 https://api.deepseek.com）",
                                     edit.baseUrl, sizeof(edit.baseUrl))) {
            g_settings.dirty = true;
            edit.userEdited = true;
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(220.0f);
        if (ImGui::InputTextWithHint("##api_inline_models", "models（逗号分隔）", edit.models,
                                     sizeof(edit.models))) {
            g_settings.dirty = true;
            edit.userEdited = true;
        }
        ImGui::SameLine();
        if (theme::ghostButton("保存行", ImVec2(70.0f, 24.0f))) {
            Provider updated = provider;
            saveProviderRow(app, updated, edit);
            theme::toast("已保存 " + provider.id);
        }
        // line 3: key + show + test (validation happens before the request)
        ImGui::SetNextItemWidth(260.0f);
        ImGuiInputTextFlags keyFlags = edit.showKey ? 0 : ImGuiInputTextFlags_Password;
        if (ImGui::InputTextWithHint("##api_inline_key", "粘贴 API Key（本地可留空）", edit.apiKey,
                                     sizeof(edit.apiKey), keyFlags)) {
            g_settings.dirty = true;
            edit.userEdited = true;
        }
        ImGui::SameLine();
        if (theme::ghostButton("显示", ImVec2(48.0f, 24.0f))) edit.showKey = !edit.showKey;
        ImGui::SameLine();
        if (theme::primaryButton(edit.testing ? "测试中…" : "测试",
                                 ImVec2(72.0f, 24.0f), !edit.testing)) {
            Provider updated = provider;
            testProviderRow(app, updated, edit);
        }
        ImGui::SameLine();
        if (edit.testing) {
            ImGui::TextDisabled("正在 GET /models …");
        } else if (!edit.testStatus.empty()) {
            const bool ok = edit.testStatus.rfind("OK", 0) == 0 ||
                            edit.testStatus.rfind("在线", 0) == 0;
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImGui::ColorConvertU32ToFloat4(ok ? theme::kSuccess
                                                                    : theme::kDanger));
            ImGui::TextUnformatted(edit.testStatus.c_str());
            ImGui::PopStyleColor();
        } else {
            ImGui::TextDisabled("未测试");
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        if (openEditRequested) ImGui::OpenPopup(("##edit_provider_" + provider.id).c_str());
        editProviderPopup(app, provider.id);
        ImGui::PopID();
    }
    // ---- tier routing table ----------------------------------------------
    ImGui::Separator();
    theme::sectionTitle("分级路由（tiers）");
    drawTierRouting(app);
    ImGui::Separator();
    // ---- local models: collapsible, collapsed by default -------------------
    ImGui::Separator();
    { char localEnv[8] = {0}; if (GetEnvironmentVariableA("PC_STUDIO_LOCAL_OPEN", localEnv, sizeof(localEnv)) > 0) g_settings.localOpen = true; }
    if (ImGui::CollapsingHeader("本地模型（可选，下载/启动）##api_local_section")) {
        drawLocalVisionSection(app);
    } else {
        ImGui::TextDisabled("折叠中：内置 Qwen2.5-VL-3B / 本地语言模型下载、启动、状态与日志");
    }
    // ---- web search: the Agent's web_search tool configuration ---------------
    ImGui::Separator();
    if (settingsEnvFlag("PC_STUDIO_WEB_OPEN")) {
        ImGui::SetNextItemOpen(true, ImGuiCond_Always);
        g_settings.webOpen = true;
    }
    if (ImGui::CollapsingHeader("联网搜索（Web Search）##api_websearch_section")) {
        g_settings.webOpen = true;
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextWrapped(
            "Agent 的 web_search 工具使用这里的配置。默认 auto 会先尝试 Bing RSS → 匿名 DuckDuckGo；"
            "当前网络下 Bing/DDG 可能被限速或阻断，配置 Tavily / Brave / SerpAPI 的 Key 最可靠。"
            "没有 Key 时不要指望稳定联网（测试结果会如实显示失败/超时，不会显示虚假的“联网成功”）");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::SetNextItemWidth(300.0f);
        ImGui::Combo("##web_provider", &g_settings.webProvider, kWebProviderLabels,
                     (int)(sizeof(kWebProviderLabels) / sizeof(kWebProviderLabels[0])));
        ImGui::SameLine();
        ImGui::Checkbox("启用联网搜索", &g_settings.webEnabled);
        ImGui::SetNextItemWidth(340.0f);
        ImGuiInputTextFlags keyFlags = g_settings.webShowKey ? 0 : ImGuiInputTextFlags_Password;
        ImGui::InputTextWithHint("##web_key", "Tavily / Brave / SerpAPI API Key（ddg 可留空）",
                                 g_settings.webKey, sizeof(g_settings.webKey), keyFlags);
        ImGui::SameLine();
        if (theme::ghostButton("显示", ImVec2(48.0f, 24.0f))) g_settings.webShowKey = !g_settings.webShowKey;
        ImGui::SetNextItemWidth(340.0f);
        ImGui::InputTextWithHint("##web_base", "base_url（可选：自建代理 / 测试端点）",
                                 g_settings.webBaseUrl, sizeof(g_settings.webBaseUrl));
        ImGui::SetNextItemWidth(150.0f);
        ImGui::SliderInt("最多结果", &g_settings.webMaxResults, 1, 10);
        if (theme::primaryButton("保存联网配置", ImVec2(140.0f, 26.0f))) {
            WebSearchConfig ws = app.config().webSearch();
            ws.provider = kWebProviders[g_settings.webProvider];
            ws.apiKey = trim(g_settings.webKey);
            ws.baseUrl = trim(g_settings.webBaseUrl);
            ws.enabled = g_settings.webEnabled;
            ws.ddgFallback = g_settings.webDdgFallback;
            ws.maxResults = g_settings.webMaxResults;
            ws.timeoutMs = g_settings.webTimeoutMs;
            app.config().setWebSearch(ws);
            if (g_settings.store) g_settings.store->save();
            theme::toast("联网搜索配置已保存并热重载");
        }
        ImGui::SameLine();
        if (theme::ghostButton(g_settings.webBusy ? "测试中…" : "测试搜索",
                               ImVec2(100.0f, 26.0f), !g_settings.webBusy)) {
            startWebSearchTest();
        }
        ImGui::SameLine();
        {
            std::lock_guard<std::mutex> lock(g_settings.webMutex);
            if (!g_settings.webTestStatus.empty()) {
                const std::string& status = g_settings.webTestStatus;
                const bool ok = status.find("http=2") != std::string::npos;
                ImGui::PushStyleColor(
                    ImGuiCol_Text,
                    ImGui::ColorConvertU32ToFloat4(ok ? theme::kSuccess : theme::kWarn));
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextWrapped("%s", status.c_str());
                ImGui::PopTextWrapPos();
                ImGui::PopStyleColor();
            } else {
                ImGui::TextDisabled("未测试（query = Paperclip test）");
            }
        }
        {
            const std::string provider = kWebProviders[g_settings.webProvider];
            const bool needsKey = provider == "tavily" || provider == "brave" || provider == "serpapi";
            if (needsKey && trim(g_settings.webKey).empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kWarn));
                ImGui::TextUnformatted("所选 provider 需要 API Key；没有 Key 时 Web Search 会失败或只走匿名 DDG。");
                ImGui::PopStyleColor();
            } else if (provider == "ddg" || provider == "bing" ||
                       (provider == "auto" && trim(g_settings.webKey).empty())) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kWarn));
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextWrapped("尝试 Bing RSS → 匿名 DDG；当前网络可能限速，配置 Tavily/Brave 最可靠。");
                ImGui::PopTextWrapPos();
                ImGui::PopStyleColor();
            }
        }
        if (settingsEnvFlag("PC_STUDIO_WEB_TEST")) {
            static bool webTestStarted = false;
            if (!webTestStarted) {
                webTestStarted = true;
                startWebSearchTest();
            }
        }
    } else {
        ImGui::TextDisabled("折叠中：配置联网搜索 provider / API Key；未配置时匿名 DDG 可能超时");
    }
}

// -------------------------------------------------------------- Basic page ---
void drawBasicPage(StudioApp& app) {
    theme::sectionTitle("外观");
    const theme::ThemeMode mode = theme::themeMode();
    if (ImGui::BeginCombo("主题##basic_theme", theme::themeModeName(mode))) {
        for (int m = 0; m < 3; ++m) {
            const theme::ThemeMode candidate = (theme::ThemeMode)m;
            if (ImGui::Selectable(theme::themeModeName(candidate), candidate == mode)) {
                theme::setThemeMode(candidate);
                app.config().setOption("studio_theme",
                                       candidate == theme::ThemeMode::Light
                                           ? "light"
                                           : (candidate == theme::ThemeMode::Dark ? "dark"
                                                                                  : "system"));
                if (g_settings.store) g_settings.store->save();
            }
        }
        ImGui::EndCombo();
    }
    static int language = 0;
    ImGui::SetNextItemWidth(180.0f);
    if (ImGui::Combo("语言##basic_language", &language, "中文\0English（占位）\0")) {
        app.config().setOption("ui_language", language == 0 ? "zh" : "en");
        if (g_settings.store) g_settings.store->save();
    }
    static int windowStyle = 0;
    ImGui::SetNextItemWidth(180.0f);
    if (ImGui::Combo("窗口风格##basic_style", &windowStyle, "标准\0紧凑\0"))
        app.config().setOption("ui_compact", windowStyle == 1 ? "1" : "0");
    ImGui::Checkbox("UI 识别预览（实时画面）", &studioUi().showVisionLive);
    static bool animations = true;
    if (ImGui::Checkbox("启用界面动画", &animations))
        app.config().setOption("ui_animations", animations ? "1" : "0");
    ImGui::Separator();
    ImGui::Separator();
    theme::sectionTitle("浏览器自动化");
    {
        const bool enabledState = app.config().optBool("browser_automation", false);
        ImGui::SameLine();
        theme::pill(enabledState ? "已开启" : "已关闭",
                    enabledState ? theme::kSuccess : theme::kTextFaint);
    }
    {
        bool browserEnabled = app.config().optBool("browser_automation", false);
        // Hand-drawn switch (the themed checkbox frame is nearly invisible in the
        // light palette; a switch makes the on/off state obvious).
        bool toggled = false;
        {
            const float switchW = 42.0f;
            const float switchH = 20.0f;
            const ImVec2 togglePos = ImGui::GetCursorScreenPos();
            toggled = ImGui::InvisibleButton("##browser_toggle", ImVec2(switchW, switchH));
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImU32 track = browserEnabled ? theme::kSuccess : theme::kBorder;
            dl->AddRectFilled(togglePos, ImVec2(togglePos.x + switchW, togglePos.y + switchH),
                              track, switchH * 0.5f);
            const float knobX = browserEnabled ? togglePos.x + switchW - switchH * 0.5f
                                               : togglePos.x + switchH * 0.5f;
            dl->AddCircleFilled(ImVec2(knobX, togglePos.y + switchH * 0.5f), switchH * 0.5f - 3.0f,
                                IM_COL32(255, 255, 255, 245), 20);
            ImGui::SameLine();
            ImGui::TextUnformatted(browserEnabled ? "浏览器自动化：已启用"
                                                   : "浏览器自动化：已关闭（点击开启）");
        }
        if (toggled) {
            browserEnabled = !browserEnabled;
            app.config().setOption("browser_automation", browserEnabled ? "1" : "0");
            if (g_settings.store) g_settings.store->save();
            theme::toast(browserEnabled
                             ? "浏览器自动化已开启：任务需要网页操作时由 Agent 启动隔离 headless 浏览器"
                             : "浏览器自动化已关闭：Agent 不会启动浏览器");
        }
        ImGui::PushStyleColor(ImGuiCol_Text,
                              ImGui::ColorConvertU32ToFloat4(browserEnabled ? theme::kSuccess
                                                                            : theme::kTextFaint));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextWrapped(browserEnabled
                               ? "运行状态：已授权 · 任务需要网页操作时启动隔离 headless Edge/Chrome"
                                 "（不弹窗，不共享你的登录态）"
                               : "运行状态：关闭 · 网页操作类工具（navigate/snapshot/click/type）不可用");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text,
                              ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextWrapped("默认关闭，仅在任务确实需要网页操作时使用；其余任务不会启动浏览器。"
                           "开关会写入 config.json（option browser_automation），重启后保留。");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    ImGui::Separator();
    theme::sectionTitle("安全与权限");
    ImGui::Checkbox("dry-run（不注入真实输入）", &studioChat().dryRun);
    ImGui::Checkbox("动作后自动验证", &studioChat().autoVerify);
    ImGui::Checkbox("允许 UI 操作", &studioChat().permissions.policy.allowUi);
    ImGui::SameLine();
    ImGui::Checkbox("允许 shell", &studioChat().permissions.policy.allowShell);
    ImGui::SameLine();
    ImGui::Checkbox("允许写文件", &studioChat().permissions.policy.allowFileWrite);
    if (theme::primaryButton("保存权限", ImVec2(100.0f, 26.0f))) {
        std::string error;
        studioPermissionsSave(&error);
        if (!error.empty()) theme::toast(error, true);
        else theme::toast("权限已保存");
    }
    ImGui::SameLine();
    if (theme::ghostButton("打开 Permissions 面板", ImVec2(170.0f, 26.0f))) {
        studioChat().pendingRightTab = "Permissions";
        studioCloseSettingsModal();
    }
}

namespace {

bool g_modalOpen = false;
bool g_modalFocusRequested = true;
int g_modalTab = 0;
const char* kSettingsTabNames[] = {"账号", "API", "插件", "基础"};
constexpr int kSettingsTabCount = 4;

void drawSettingsCategory(StudioApp& app, int tab) {
    switch (tab) {
        case 0:
            drawAccountPage(app);
            break;
        case 1:
            drawApiPage(app);
            break;
        case 2:
            studioDrawPluginsContent(app);
            break;
        case 3:
            drawBasicPage(app);
            break;
        default:
            break;
    }
}

}  // namespace

void studioCloseSettingsModal() {
    g_modalOpen = false;
    g_modalFocusRequested = true;
}

void studioOpenSettingsModal(int tab) {
    g_modalOpen = true;
    g_modalFocusRequested = true;
    g_settings.needsSync = true;
    if (tab >= 0 && tab < kSettingsTabCount) g_modalTab = tab;
}

bool studioSettingsModalOpen() { return g_modalOpen; }

void studioDrawSettingsModal(StudioApp& app) {
    if (!g_modalOpen) return;
    initialize(app);
    ImGuiIO& io = ImGui::GetIO();
    // Dim the workbench BEHIND every window (the background draw list renders
    // before all windows), so the settings modal and its buttons stay on top.
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize,
                                                  IM_COL32(4, 5, 8, 130));
    const ImVec2 size(1000.0f, 680.0f);
    ImGui::SetNextWindowSize(size, ImGuiCond_Appearing);
    ImGui::SetNextWindowPos(
        ImVec2((io.DisplaySize.x - size.x) * 0.5f, (io.DisplaySize.y - size.y) * 0.5f - 10.0f),
        ImGuiCond_Appearing);
    if (g_modalFocusRequested) {
        ImGui::SetNextWindowFocus();
        g_modalFocusRequested = false;
    }
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(theme::kBorder));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 12.0f));
    if (ImGui::Begin("##full_settings", &g_modalOpen,
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoTitleBar)) {
        ImGui::PushFont(theme::fonts().title);
        ImGui::TextUnformatted("设置");
        ImGui::PopFont();
        ImGui::SameLine();
        ImGui::TextDisabled("账号 / API / 插件 / 基础 · 单页滚动 · 保存后热重载");
        ImGui::SameLine(ImGui::GetContentRegionMax().x - 150.0f);
        if (theme::ghostButton("关闭 (Esc)", ImVec2(92.0f, 24.0f))) g_modalOpen = false;
        theme::separatorY(2.0f);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
        ImGui::BeginChild("##settings_cats", ImVec2(208.0f, -58.0f), ImGuiChildFlags_None);
        for (int i = 0; i < kSettingsTabCount; ++i) {
            if (theme::sidebarItem(kSettingsTabNames[i], g_modalTab == i)) g_modalTab = i;
        }
        ImGui::Dummy(ImVec2(0.0f, 8.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted("Ctrl+, 打开/关闭 · 设置写入 Public/config.json 并热重载");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::SameLine(0.0f, 10.0f);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kBg));
        // swallow downward wheel at the bottom of the page (prevents layout bounce)
        {
            static ImVec2 detailMin(0.0f, 0.0f);
            static ImVec2 detailSize(0.0f, 0.0f);
            static float detailScrollY = 0.0f;
            static float detailScrollMax = 0.0f;
            ImGuiIO& io = ImGui::GetIO();
            if (io.MouseWheel < 0.0f && detailSize.x > 0.0f &&
                ImGui::IsMouseHoveringRect(
                    detailMin, ImVec2(detailMin.x + detailSize.x, detailMin.y + detailSize.y)) &&
                detailScrollY >= detailScrollMax - 1.0f) {
                io.MouseWheel = 0.0f;
            }
        }
        ImGui::BeginChild("##settings_detail", ImVec2(0.0f, -58.0f), ImGuiChildFlags_None,
                          ImGuiWindowFlags_AlwaysVerticalScrollbar);
        drawSettingsCategory(app, g_modalTab);
        // probe/screenshot helper: force the detail area to its bottom
        if (settingsEnvFlag("PC_STUDIO_SETTINGS_SCROLL_BOTTOM")) ImGui::SetScrollHereY(1.0f);
        {
            static ImVec2 detailMin(0.0f, 0.0f);
            static ImVec2 detailSize(0.0f, 0.0f);
            static float detailScrollY = 0.0f;
            static float detailScrollMax = 0.0f;
            detailScrollY = ImGui::GetScrollY();
            detailScrollMax = ImGui::GetScrollMaxY();
            detailMin = ImGui::GetWindowPos();
            detailSize = ImGui::GetWindowSize();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
        // ---- fixed footer (never scrolls with the page content) ----
        theme::separatorY(2.0f);
        if (theme::primaryButton("保存并热重载", ImVec2(140.0f, 28.0f))) saveAll(app);
        ImGui::SameLine();
        if (theme::ghostButton("重新加载", ImVec2(96.0f, 28.0f))) reloadAll(app);
        ImGui::SameLine();
        if (g_settings.dirty) {
            textColored(theme::kWarn, "有未保存的修改");
        } else {
            ImGui::TextDisabled("修改后点「保存并热重载」，配置写入 Public/config.json");
        }
        ImGui::SameLine(ImGui::GetContentRegionMax().x - 92.0f);
        if (theme::ghostButton("关闭 (Esc)", ImVec2(92.0f, 28.0f))) g_modalOpen = false;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) g_modalOpen = false;
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

}  // namespace pc
