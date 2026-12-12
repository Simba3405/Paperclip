// paperclip/src/studio/studio_util.cpp
// Shared Studio helpers: cross-panel UI state, colours, formatting, small
// widgets, engine wrappers (always serialised) and config serialisation.
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>

#include "imgui.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/vision/elements.h"
#include "paperclip/vision/engine.h"

#include "studio_backend.h"
#include "studio_ui.h"

namespace pc {

StudioUiState& studioUi() {
    static StudioUiState state;
    return state;
}

std::mutex& studioEngineMutex() {
    static std::mutex m;
    return m;
}

// ---------------------------------------------------------------- colours ----
ImU32 roleColor(Role role) {
    switch (role) {
        case Role::Button:
        case Role::ToggleButton:
        case Role::SplitButton:
            return IM_COL32(60, 235, 130, 255);
        case Role::Link:
            return IM_COL32(60, 210, 255, 255);
        case Role::Edit:
        case Role::ComboBox:
            return IM_COL32(70, 160, 255, 255);
        case Role::Text:
        case Role::Label:
        case Role::Heading:
        case Role::Document:
            return IM_COL32(180, 180, 190, 255);
        case Role::MenuBar:
        case Role::Menu:
        case Role::MenuItem:
            return IM_COL32(255, 170, 60, 255);
        case Role::Tab:
        case Role::TabItem:
            return IM_COL32(80, 225, 225, 255);
        case Role::Checkbox:
        case Role::Radio:
        case Role::ListItem:
            return IM_COL32(120, 220, 170, 255);
        case Role::TreeItem:
        case Role::List:
        case Role::Table:
        case Role::Cell:
        case Role::Header:
            return IM_COL32(150, 150, 255, 255);
        case Role::Slider:
        case Role::ScrollBar:
        case Role::ProgressBar:
        case Role::Spinner:
            return IM_COL32(255, 130, 210, 255);
        case Role::Window:
        case Role::Dialog:
        case Role::Pane:
        case Role::Group:
        case Role::Toolbar:
        case Role::StatusBar:
            return IM_COL32(110, 150, 175, 255);
        case Role::Icon:
        case Role::Image:
        case Role::Canvas:
            return IM_COL32(170, 235, 90, 255);
        default:
            return IM_COL32(210, 210, 215, 255);
    }
}

ImU32 sourceColor(ElementSource source) {
    switch (source) {
        case ElementSource::Uia: return IM_COL32(60, 235, 130, 255);
        case ElementSource::Win32: return IM_COL32(90, 190, 255, 255);
        case ElementSource::Ocr: return IM_COL32(200, 130, 255, 255);
        case ElementSource::Cv: return IM_COL32(255, 215, 60, 255);
        case ElementSource::Memory: return IM_COL32(255, 120, 150, 255);
        default: return IM_COL32(170, 170, 170, 255);
    }
}

ImU32 levelColor(LogLevel level) {
    switch (level) {
        case LogLevel::Trace: return IM_COL32(120, 120, 130, 255);
        case LogLevel::Debug: return IM_COL32(110, 200, 235, 255);
        case LogLevel::Info: return IM_COL32(225, 225, 230, 255);
        case LogLevel::Warn: return IM_COL32(255, 200, 70, 255);
        case LogLevel::Error: return IM_COL32(255, 95, 95, 255);
        default: return IM_COL32(160, 160, 160, 255);
    }
}

const char* roleCStr(Role role) { return roleName(role); }
const char* sourceCStr(ElementSource source) { return elementSourceName(source); }

// -------------------------------------------------------------- formatting ----
std::string formatRect(const RectI& r) {
    char buf[96];
    snprintf(buf, sizeof(buf), "(%d,%d) %dx%d", r.x, r.y, r.w, r.h);
    return buf;
}

std::string capsString(uint32_t caps) {
    std::string out;
    struct Entry { uint32_t bit; const char* name; };
    static const Entry kEntries[] = {
        {CapInvoke, "invoke"}, {CapSetValue, "setvalue"}, {CapText, "text"},
        {CapToggle, "toggle"}, {CapSelect, "select"},   {CapExpand, "expand"},
        {CapScroll, "scroll"}, {CapFocus, "focus"},     {CapRange, "range"},
    };
    for (const auto& e : kEntries) {
        if ((caps & e.bit) == 0) continue;
        if (!out.empty()) out += " ";
        out += e.name;
    }
    return out.empty() ? "-" : out;
}

std::string clockString(double epochMs) {
    if (epochMs <= 0) return "--:--:--";
    time_t secs = (time_t)(epochMs / 1000.0);
    int ms = (int)((long long)epochMs % 1000);
    struct tm lt {};
    localtime_s(&lt, &secs);
    char buf[32];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d", lt.tm_hour, lt.tm_min, lt.tm_sec, ms);
    return buf;
}

std::string truncateUtf8(const std::string& text, size_t maxChars) {
    if (text.size() <= maxChars) return text;
    size_t chars = 0;
    size_t i = 0;
    while (i < text.size() && chars < maxChars) {
        unsigned char c = (unsigned char)text[i];
        size_t step = 1;
        if ((c & 0x80) == 0) step = 1;
        else if ((c & 0xE0) == 0xC0) step = 2;
        else if ((c & 0xF0) == 0xE0) step = 3;
        else if ((c & 0xF8) == 0xF0) step = 4;
        if (i + step > text.size()) break;
        i += step;
        chars++;
    }
    return text.substr(0, i) + "...";
}

std::string yesNo(bool v) { return v ? "yes" : "no"; }

// ------------------------------------------------------------- small UI ----
void textColored(ImU32 color, const char* fmt, ...) {
    char buf[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::TextUnformatted(buf);
    ImGui::PopStyleColor();
}

void drawKeyValue(const char* key, const std::string& value) {
    ImGui::TextDisabled("%s", key);
    ImGui::SameLine(110.0f);
    ImGui::TextUnformatted(value.c_str());
}

void drawScoreBar(float score, float width) {
    score = std::max(0.0f, std::min(1.0f, score));
    ImVec2 pos = ImGui::GetCursorScreenPos();
    float h = ImGui::GetTextLineHeight() * 0.65f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + h), IM_COL32(50, 50, 58, 255), 2.0f);
    ImU32 col = score >= 0.6f ? IM_COL32(70, 220, 110, 255)
               : score >= 0.3f ? IM_COL32(240, 190, 60, 255)
                               : IM_COL32(230, 90, 90, 255);
    dl->AddRectFilled(pos, ImVec2(pos.x + width * score, pos.y + h), col, 2.0f);
    ImGui::Dummy(ImVec2(width, h));
}

bool sectionHeader(const char* label, bool open) {
    if (open) ImGui::SetNextItemOpen(true, ImGuiCond_Once);
    return ImGui::CollapsingHeader(label);
}

bool roleCombo(const char* label, Role& role, bool allowAll) {
    bool changed = false;
    int current = (int)role;
    const char* preview = allowAll && current == 0 ? "(全部角色)" : roleName(role);
    if (ImGui::BeginCombo(label, preview)) {
        if (allowAll) {
            if (ImGui::Selectable("(全部角色)", current == 0)) { role = Role::Unknown; changed = true; }
        }
        int last = (int)Role::Other;
        for (int i = 1; i <= last; ++i) {
            Role r = (Role)i;
            bool selected = current == i;
            if (ImGui::Selectable(roleName(r), selected)) { role = r; changed = true; }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

bool sourceCombo(const char* label, int& sourceIndex) {
    static const char* kNames[] = {"(全部来源)", "UIA", "Win32", "OCR", "CV", "Memory"};
    bool changed = false;
    sourceIndex = std::max(0, std::min(5, sourceIndex));
    if (ImGui::BeginCombo(label, kNames[sourceIndex])) {
        for (int i = 0; i < 6; ++i) {
            bool selected = sourceIndex == i;
            if (ImGui::Selectable(kNames[i], selected)) { sourceIndex = i; changed = true; }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

// ------------------------------------------------------- engine wrappers ----
StudioEngineStatus studioEngineStatus(StudioApp& app) {
    StudioEngineStatus status;
    VisionEngine* vision = app.visionOrNull();
    StudioBackend* backend = studioBackend();
    status.ready = vision != nullptr && backend != nullptr && backend->engineReady.load();
    if (backend) {
        std::lock_guard<std::mutex> lock(backend->pubMutex);
        status.uiaAvailable = backend->stats.uiaAvailable;
        status.ocrAvailable = backend->stats.ocrAvailable;
        status.captureBackend = backend->stats.captureBackend;
        status.ocrBackend = backend->stats.ocrBackend;
        status.error = backend->engineError;
    }
    if (status.captureBackend.empty()) status.captureBackend = "unknown";
    if (status.ocrBackend.empty()) status.ocrBackend = "unknown";
    return status;
}

static std::string describeElement(const Snapshot& snapshot, int elementId) {
    const Element* e = snapshot.element(elementId);
    if (!e) {
        char buf[64];
        snprintf(buf, sizeof(buf), "element #%d", elementId);
        return buf;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "#%d %s \"%s\" %s", e->id, roleName(e->role),
             truncateUtf8(e->text, 48).c_str(), formatRect(e->screenBounds).c_str());
    return buf;
}

StudioActionResult studioClickElement(StudioApp& app, int elementId, bool dryRun) {
    StudioActionResult out;
    out.dryRun = dryRun;
    VisionEngine* vision = app.visionOrNull();
    if (!vision || !vision->ready()) {
        out.message = "引擎未就绪，无法执行点击";
        return out;
    }
    std::string what = describeElement(app.snapshot(), elementId);
    if (dryRun) {
        out.ok = true;
        out.message = "[dry-run] 会点击 " + what + "（未注入真实输入）";
        PC_LOGI("studio", "%s", out.message.c_str());
        return out;
    }
    std::unique_lock<std::mutex> lock(studioEngineMutex(), std::try_to_lock);
    if (!lock.owns_lock()) {
        out.message = "引擎忙（正在感知），请稍后重试";
        return out;
    }
    ActionResult result = vision->clickElement(app.snapshot(), elementId);
    out.ok = result.ok;
    if (result.ok) {
        out.message = "已点击 " + what;
        if (result.verified) out.message += " (verified)";
        if (!result.observation.empty()) out.message += " | " + truncateUtf8(result.observation, 120);
    } else {
        out.message = "点击失败: " + result.error;
    }
    PC_LOGI("studio", "%s", out.message.c_str());
    return out;
}

StudioActionResult studioTypeInto(StudioApp& app, const std::string& target,
                                  const std::string& text, bool dryRun) {
    StudioActionResult out;
    out.dryRun = dryRun;
    VisionEngine* vision = app.visionOrNull();
    if (!vision || !vision->ready()) {
        out.message = "引擎未就绪，无法执行输入";
        return out;
    }
    if (text.empty()) {
        out.message = "输入文本为空";
        return out;
    }
    if (dryRun) {
        out.ok = true;
        out.message = "[dry-run] 会向 \"" + target + "\" 输入 \"" + truncateUtf8(text, 60) + "\"";
        PC_LOGI("studio", "%s", out.message.c_str());
        return out;
    }
    std::unique_lock<std::mutex> lock(studioEngineMutex(), std::try_to_lock);
    if (!lock.owns_lock()) {
        out.message = "引擎忙（正在感知），请稍后重试";
        return out;
    }
    ActionResult result = vision->typeText(target, text, true);
    out.ok = result.ok;
    out.message = result.ok ? ("已输入 \"" + truncateUtf8(text, 60) + "\"")
                            : ("输入失败: " + result.error);
    if (result.ok && !result.observation.empty())
        out.message += " | " + truncateUtf8(result.observation, 120);
    PC_LOGI("studio", "%s", out.message.c_str());
    return out;
}

bool studioRestartEngine(StudioApp& app, std::string* error) {
    StudioBackend* backend = studioBackend();
    if (!backend) {
        if (error) *error = "Studio 后端未初始化";
        return false;
    }
    backend->engineReady.store(false);
    backend->engineError.clear();
    backend->engineRestartRequested.store(true);
    PC_LOGI("studio", "engine restart requested (worker will re-initialize)");
    if (error) error->clear();
    return true;
}

// ------------------------------------------------------- config JSON ----
std::string studioConfigJson(const Config& config) {
    const VisionConfig& v = config.vision();
    const AgentConfig& a = config.agent();
    const StudioConfig& s = config.studio();
    char buf[2048];
    snprintf(buf, sizeof(buf),
             "{\n"
             "  \"vision\": {\n"
             "    \"enabled\": %s,\n"
             "    \"uia\": %s,\n"
             "    \"ocr\": %s,\n"
             "    \"cv\": %s,\n"
             "    \"cursor\": %s,\n"
             "    \"dxgi\": %s,\n"
             "    \"output_index\": %d,\n"
             "    \"ocr_max_width\": %d,\n"
             "    \"shot_width\": %d,\n"
             "    \"worker_threads\": %d,\n"
             "    \"ocr_on_demand\": %s,\n"
             "    \"capture_fps\": %.1f\n"
             "  },\n"
             "  \"agent\": {\n"
             "    \"max_steps\": %d,\n"
             "    \"dry_run\": %s,\n"
             "    \"auto_verify\": %s,\n"
             "    \"retries\": %d,\n"
             "    \"use_grounding\": %s,\n"
             "    \"use_local_vision\": %s,\n"
             "    \"history_token_budget\": %d\n"
             "  },\n"
             "  \"studio\": {\n"
             "    \"overlay\": %s,\n"
             "    \"width\": %d,\n"
             "    \"height\": %d,\n"
             "    \"hotkey_toggle\": \"%s\",\n"
             "    \"hotkey_record\": \"%s\"\n"
             "  }\n"
             "}\n",
             v.enabled ? "true" : "false", v.enableUia ? "true" : "false",
             v.enableOcr ? "true" : "false", v.enableCv ? "true" : "false",
             v.includeCursor ? "true" : "false", v.dxgi ? "true" : "false", v.outputIndex,
             v.ocrMaxWidth, v.agentShotWidth, v.workerThreads,
             v.ocrOnDemand ? "true" : "false", v.captureFps, a.maxSteps,
             a.dryRun ? "true" : "false", a.autoVerify ? "true" : "false", a.retriesPerAction,
             a.useGrounding ? "true" : "false", a.useLocalVision ? "true" : "false",
             a.historyTokenBudget, s.enableOverlay ? "true" : "false", s.windowW, s.windowH,
             s.hotkeyToggle.c_str(), s.hotkeyRecord.c_str());
    return buf;
}

bool studioSaveConfigJson(const Config& config, const std::string& path, std::string* error) {
    std::string dir = path;
    size_t slash = dir.find_last_of("/\\");
    if (slash != std::string::npos) dir = dir.substr(0, slash);
    if (!dir.empty() && !dirExists(dir) && !ensureDir(dir)) {
        if (error) *error = "无法创建目录 " + dir;
        return false;
    }
    std::string json = studioConfigJson(config);
    if (!writeTextFile(path, json)) {
        if (error) *error = "写入失败: " + path;
        return false;
    }
    PC_LOGI("studio", "config saved: %s (%llu bytes)", path.c_str(),
            (unsigned long long)json.size());
    return true;
}

}  // namespace pc
