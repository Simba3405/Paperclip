// paperclip/src/studio/panels.cpp
// Panels: Grounding playground, Elements table, OCR lines, live Log.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "imgui.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/studio/app.h"
#include "paperclip/vision/elements.h"
#include "paperclip/vision/resolver.h"

#include "studio_theme.h"
#include "studio_ui.h"

namespace pc {
namespace {

double panelNowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// =========================================================== Grounding =====
class GroundingPanel : public StudioPanels {
public:
    const char* name() const override { return "Grounding"; }

    void draw(StudioApp& app) override {
        StudioUiState& ui = studioUi();
        // Mirror a query coming from the app (probe env / another panel).
        if (query_[0] == '\0' && !app.groundQuery().empty() &&
            app.groundQuery().size() < sizeof(query_)) {
            std::snprintf(query_, sizeof(query_), "%s", app.groundQuery().c_str());
        }
        const float panelWidth = ImGui::GetContentRegionAvail().x;
        const bool narrow = panelWidth < 430.0f;
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextWrapped("自然语言 -> 本地元素排序（UIA + OCR + CV + 记忆融合）");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        bool submitted = false;
        if (narrow) {
            ImGui::SetNextItemWidth(-1.0f);
            submitted = ImGui::InputText("##ground_query", query_, sizeof(query_),
                                         ImGuiInputTextFlags_EnterReturnsTrue);
            if (ImGui::Button("Find", ImVec2(-1.0f, 24.0f)) || submitted) find(app);
        } else {
            ImGui::SetNextItemWidth(-96.0f);
            submitted = ImGui::InputText("##ground_query", query_, sizeof(query_),
                                         ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine();
            if (ImGui::Button("Find", ImVec2(84.0f, 0.0f)) || submitted) find(app);
        }
        if (std::strlen(query_) == 0) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextWrapped("试试：\"保存\"、\"确定按钮\"、\"用户名输入框\"、\"设置\"");
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }

        if (sectionHeader("查询选项", false)) {
            const float optionWidth = narrow ? -1.0f : 150.0f;
            ImGui::SetNextItemWidth(optionWidth);
            roleCombo("角色提示", roleHint_, true);
            ImGui::SetNextItemWidth(optionWidth);
            ImGui::SliderInt("最多候选", &maxResults_, 1, 24);
            ImGui::SetNextItemWidth(optionWidth);
            ImGui::SliderFloat("最低分", &minScore_, 0.0f, 0.9f, "%.2f");
            if (narrow) {
                ImGui::Checkbox("包含 OCR", &includeOcr_);
                ImGui::Checkbox("包含 CV", &includeCv_);
            } else {
                ImGui::Checkbox("包含 OCR", &includeOcr_);
                ImGui::SameLine();
                ImGui::Checkbox("包含 CV", &includeCv_);
            }
            ImGui::Checkbox("只找输入框", &wantTextInput_);
        }
        // Publish the options for the app-side grounding pass (see computeGrounding).
        ui.groundRoleHint = roleHint_;
        ui.groundMaxResults = maxResults_;
        ui.groundMinScore = minScore_;
        ui.groundIncludeOcr = includeOcr_;
        ui.groundIncludeCv = includeCv_;
        ui.groundWantTextInput = wantTextInput_;

        GroundResult& result = app.groundResult();
        if (result.found || !result.candidates.empty() || !result.explanation.empty()) {
            ImGui::Separator();
            ImU32 color = result.found ? IM_COL32(90, 230, 120, 255) : IM_COL32(240, 190, 70, 255);
            textColored(color, "found=%s  confidence=%.2f  candidates=%d",
                        result.found ? "true" : "false", result.confidence,
                        (int)result.candidates.size());
            if (!result.explanation.empty()) {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextDisabled("%s", truncateUtf8(result.explanation, 300).c_str());
                ImGui::PopTextWrapPos();
            }
            const float listHeight = std::max(140.0f, ImGui::GetContentRegionAvail().y - 178.0f);
            ImGui::BeginChild("##ground_candidates", ImVec2(0, listHeight), true);
            int rank = 1;
            for (const Candidate& candidate : result.candidates) {
                ImGui::PushID(rank);
                const Element& element = candidate.element;
                bool selected = element.id == ui.selectedElementId;
                char label[320];
                snprintf(label, sizeof(label), "G%d  %.3f  %s  #%d  %s", rank, candidate.score,
                         roleName(element.role), element.id,
                         truncateUtf8(element.text, 34).c_str());
                if (ImGui::Selectable(label, selected)) {
                    ui.selectedElementId = element.id;
                    ui.selectedOcrLine = -1;
                    ui.focusElementId = element.id;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::BeginTooltip();
                    ImGui::Text("reason: %s", candidate.reason.c_str());
                    ImGui::Text("bounds: %s   source: %s", formatRect(element.bounds).c_str(),
                                elementSourceName(element.source));
                    if (!candidate.boosts.empty()) {
                        std::string boosts = join(candidate.boosts, ", ");
                        ImGui::Text("boosts: %s", truncateUtf8(boosts, 200).c_str());
                    }
                    ImGui::EndTooltip();
                }
                if (selected) {
                    // Detail line for the highlighted candidate.
                    ImGui::TextDisabled("  %s  %s  score %.3f", formatRect(element.bounds).c_str(),
                                        elementSourceName(element.source), candidate.score);
                    ImGui::SameLine();
                    drawScoreBar(candidate.score, 90.0f);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.62f, 0.66f, 0.72f, 1.0f));
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextWrapped("%s", candidate.reason.c_str());
                    ImGui::PopTextWrapPos();
                    ImGui::PopStyleColor();
                }
                ImGui::PopID();
                ++rank;
            }
            if (result.candidates.empty()) ImGui::TextDisabled("没有候选（试试降低最低分或换个词）");
            ImGui::EndChild();
        } else if (std::strlen(query_) > 0) {
            ImGui::Separator();
            if (studioGroundingPending(app)) {
                ImGui::TextDisabled("查询中…（引擎感知中时会用快照本地打分）");
            } else {
                ImGui::TextDisabled("输入查询后按 Find / Enter");
            }
        }

        ImGui::Separator();
        // ---- actions (dry-run unless explicitly enabled) ----
        ImGui::Checkbox("真实执行（否则 dry-run）", &ui.allowRealInput);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("默认 dry-run：只记录“将要做什么”，不会向桌面注入任何输入。");
        bool hasSelection = ui.selectedElementId >= 0;
        ImGui::BeginDisabled(!hasSelection);
        if (ImGui::Button("执行点击", ImVec2(narrow ? -1.0f : 90.0f, 24.0f))) {
            StudioActionResult action = studioClickElement(app, ui.selectedElementId,
                                                           !ui.allowRealInput);
            lastAction_ = action.message;
            lastActionOk_ = action.ok;
        }
        ImGui::EndDisabled();
        if (!narrow) ImGui::SameLine();
        if (ImGui::IsItemHovered() && !hasSelection)
            ImGui::SetTooltip("先在候选列表/画布中选中一个元素");
        ImGui::SetNextItemWidth(narrow ? -1.0f : 130.0f);
        ImGui::InputTextWithHint("##ground_type", "要输入的文本", typeText_, sizeof(typeText_));
        if (!narrow) ImGui::SameLine();
        if (ImGui::Button("执行输入", ImVec2(narrow ? -1.0f : 90.0f, 24.0f))) {
            StudioActionResult action =
                studioTypeInto(app, std::string(query_), typeText_, !ui.allowRealInput);
            lastAction_ = action.message;
            lastActionOk_ = action.ok;
        }
        if (!lastAction_.empty()) {
            ImGui::PushTextWrapPos(0.0f);
            textColored(lastActionOk_ ? IM_COL32(140, 220, 255, 255) : IM_COL32(255, 120, 120, 255),
                        "%s", lastAction_.c_str());
            ImGui::PopTextWrapPos();
        }
    }

private:
    void find(StudioApp& app) {
        if (std::strlen(query_) == 0) return;
        app.setGroundQuery(query_);
        app.requestPerception(false);  // refresh UIA for the next ranking pass
        PC_LOGI("studio", "grounding find: %s", query_);
    }

    char query_[256] = "";
    char typeText_[256] = "";
    Role roleHint_ = Role::Unknown;
    int maxResults_ = 10;
    float minScore_ = 0.18f;
    bool includeOcr_ = true;
    bool includeCv_ = true;
    bool wantTextInput_ = false;
    std::string lastAction_;
    bool lastActionOk_ = false;
};

// ============================================================ Elements =====
class ElementsPanel : public StudioPanels {
public:
    const char* name() const override { return "Elements"; }

    void draw(StudioApp& app) override {
        ImGui::TextDisabled("UIA / Win32 / 记忆元素表（来源 + 角色过滤、定位到画布）");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##element_search", "搜索 id / role / text / automationId",
                                 search_, sizeof(search_));
        ImGui::SetNextItemWidth(120.0f);
        sourceCombo("来源", sourceFilter_);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150.0f);
        roleCombo("角色", roleFilter_, true);
        ImGui::SameLine();
        ImGui::Checkbox("可点击", &clickableOnly_);

        const Snapshot& snapshot = app.snapshot();
        filtered_.clear();
        filtered_.reserve(snapshot.elements.size());
        for (const Element& element : snapshot.elements) {
            if (element.bounds.empty() && element.offscreen) continue;
            if (sourceFilter_ != 0 && (int)element.source != sourceFilter_) continue;
            if (roleFilter_ != Role::Unknown && element.role != roleFilter_) continue;
            if (clickableOnly_ && !element.clickable()) continue;
            if (!matches(element, search_)) continue;
            filtered_.push_back(&element);
        }
        ImGui::Text("元素 %d / %d   选中 #%d", (int)filtered_.size(),
                    (int)snapshot.elements.size(), studioUi().selectedElementId);

        float tableHeight = std::max(160.0f, ImGui::GetContentRegionAvail().y - 34.0f);
        ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp |
                                ImGuiTableFlags_Resizable;
        if (ImGui::BeginTable("##elements_table", 5, flags, ImVec2(0, tableHeight))) {
            ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 44.0f);
            ImGui::TableSetupColumn("role", ImGuiTableColumnFlags_WidthFixed, 82.0f);
            ImGui::TableSetupColumn("text", ImGuiTableColumnFlags_WidthStretch, 3.0f);
            ImGui::TableSetupColumn("bounds", ImGuiTableColumnFlags_WidthFixed, 110.0f);
            ImGui::TableSetupColumn("caps", ImGuiTableColumnFlags_WidthStretch, 1.6f);
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableHeadersRow();
            ImGuiListClipper clipper;
            clipper.Begin((int)filtered_.size());
            while (clipper.Step()) {
                for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                    const Element* element = filtered_[(size_t)row];
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    char idText[16];
                    snprintf(idText, sizeof(idText), "%d", element->id);
                    bool selected = element->id == studioUi().selectedElementId;
                    ImGui::PushStyleColor(ImGuiCol_Text, roleColor(element->role));
                    if (ImGui::Selectable(idText, selected,
                                          ImGuiSelectableFlags_SpanAllColumns |
                                              ImGuiSelectableFlags_AllowOverlap)) {
                        studioUi().selectedElementId = element->id;
                        studioUi().selectedOcrLine = -1;
                        studioUi().focusElementId = element->id;
                    }
                    ImGui::PopStyleColor();
                    if (ImGui::IsItemHovered()) {
                        ImGui::BeginTooltip();
                        ImGui::Text("#%d %s [%s]", element->id, roleName(element->role),
                                    elementSourceName(element->source));
                        if (!element->text.empty())
                            ImGui::TextWrapped("text: %s", element->text.c_str());
                        ImGui::Text("bounds: %s", formatRect(element->bounds).c_str());
                        ImGui::Text("screen: %s", formatRect(element->screenBounds).c_str());
                        ImGui::Text("caps: %s", capsString(element->caps).c_str());
                        ImGui::EndTooltip();
                    }
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(roleName(element->role));
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(truncateUtf8(element->text, 60).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(formatRect(element->bounds).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("%s", capsString(element->caps).c_str());
                }
            }
            ImGui::EndTable();
        }
    }

private:
    static bool matches(const Element& element, const char* search) {
        if (search == nullptr || search[0] == '\0') return true;
        std::string needle(search);
        return containsIgnoreCase(element.text, needle) ||
               containsIgnoreCase(element.value, needle) ||
               containsIgnoreCase(element.role == Role::Unknown ? "" : roleName(element.role), needle) ||
               containsIgnoreCase(element.automationId, needle) ||
               containsIgnoreCase(element.className, needle);
    }

    char search_[128] = "";
    int sourceFilter_ = 0;
    Role roleFilter_ = Role::Unknown;
    bool clickableOnly_ = false;
    std::vector<const Element*> filtered_;
};

// ================================================================= OCR =====
class OcrPanel : public StudioPanels {
public:
    const char* name() const override { return "OCR"; }

    void draw(StudioApp& app) override {
        const Snapshot& snapshot = app.snapshot();
        StudioUiState& ui = studioUi();
        ImGui::TextDisabled("Windows.Media.Ocr 文本行（紫色框，点击定位）");
        ImGui::Text("行数 %d   OCR 耗时 %.1f ms   后端 %s", (int)snapshot.ocrLines.size(),
                    snapshot.ocrMs, studioEngineStatus(app).ocrBackend.c_str());
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##ocr_search", "过滤文本", search_, sizeof(search_));
        ImGui::SetNextItemWidth(180.0f);
        ImGui::SliderFloat("最低置信度", &minConfidence_, 0.0f, 1.0f, "%.2f");
        ImGui::SameLine();
        if (ImGui::Button("重新感知 F5")) app.requestPerception(true);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("完整感知才会跑 OCR（后台线程执行，不阻塞 UI）");

        if (snapshot.ocrLines.empty()) {
            ImGui::Separator();
            ImGui::TextDisabled("暂无 OCR 行。");
            ImGui::TextDisabled("· 后台每 1.5s 做一次完整感知（UIA + OCR）");
            ImGui::TextDisabled("· 若刚启动，首次 OCR 预热约 0.7s，请稍等或按 F5");
            return;
        }
        ImGui::Separator();
        float listHeight = std::max(140.0f, ImGui::GetContentRegionAvail().y - 24.0f);
        ImGui::BeginChild("##ocr_lines", ImVec2(0, listHeight), true);
        int shown = 0;
        for (int i = 0; i < (int)snapshot.ocrLines.size(); ++i) {
            const OcrLine& line = snapshot.ocrLines[(size_t)i];
            if (line.confidence < minConfidence_) continue;
            if (search_[0] != '\0' && !containsIgnoreCase(line.text, std::string(search_))) continue;
            ImGui::PushID(i);
            bool selected = ui.selectedOcrLine == i;
            char label[320];
            snprintf(label, sizeof(label), "#%d  %.2f  %s", i, line.confidence,
                     truncateUtf8(line.text, 64).c_str());
            if (ImGui::Selectable(label, selected)) {
                ui.selectedOcrLine = i;
                ui.selectedElementId = -1;
                ui.focusRect = line.bounds;
                ui.hasFocusRect = true;
                ui.flashUntilMs = ImGui::GetTime() * 1000.0 + 1200.0;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::TextWrapped("%s", line.text.c_str());
                ImGui::Text("bounds: %s   words: %d", formatRect(line.bounds).c_str(),
                            (int)line.words.size());
                for (size_t w = 0; w < line.words.size() && w < 8; ++w) {
                    const OcrWord& word = line.words[w];
                    ImGui::TextDisabled("  %s  %.2f  %s", word.text.c_str(), word.confidence,
                                        formatRect(word.bounds).c_str());
                }
                ImGui::EndTooltip();
            }
            ++shown;
            ImGui::PopID();
        }
        if (shown == 0) ImGui::TextDisabled("没有匹配的 OCR 行");
        ImGui::EndChild();
    }

private:
    char search_[128] = "";
    float minConfidence_ = 0.0f;
};

// ================================================================= Log =====
class LogPanel : public StudioPanels {
public:
    const char* name() const override { return "Log"; }

    void draw(StudioApp& app) override {
        (void)app;
        static const char* kLevels[] = {"Trace", "Debug", "Info", "Warn", "Error"};
        ImGui::SetNextItemWidth(100.0f);
        int levelIndex = std::max(0, std::min(4, (int)levelFilter_ - 1));
        if (ImGui::Combo("##log_level", &levelIndex, kLevels, 5)) levelFilter_ = levelIndex + 1;
        ImGui::SameLine();
        ImGui::Checkbox("自动滚动", &autoScroll_);
        ImGui::SameLine();
        if (ImGui::Button("清空")) {
            Logger::instance().clearRecent();
            records_.clear();
        }
        ImGui::SameLine();
        if (ImGui::Button("刷新")) refresh();
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##log_filter", "过滤 tag / 文本", filter_, sizeof(filter_));

        double now = panelNowMs();
        if (now - lastRefreshMs_ > 250.0) refresh();
        ImGui::Text("显示 %d 条日志（内存环缓冲）", (int)records_.size());
        float listHeight = std::max(140.0f, ImGui::GetContentRegionAvail().y - 22.0f);
        ImGui::BeginChild("##log_lines", ImVec2(0, listHeight), true,
                          ImGuiWindowFlags_HorizontalScrollbar);
        int shown = 0;
        for (const LogRecord& record : records_) {
            if ((int)record.level < levelFilter_) continue;
            if (filter_[0] != '\0' && !containsIgnoreCase(record.text, std::string(filter_)) &&
                !containsIgnoreCase(record.tag, std::string(filter_)))
                continue;
            ImGui::PushStyleColor(ImGuiCol_Text, levelColor(record.level));
            ImGui::TextUnformatted(clockString(record.timestampMs).c_str());
            ImGui::SameLine();
            ImGui::Text("[%s]", record.tag.c_str());
            ImGui::SameLine();
            ImGui::TextUnformatted(record.text.c_str());
            ImGui::PopStyleColor();
            ++shown;
        }
        if (shown == 0) ImGui::TextDisabled("没有匹配的日志");
        if (autoScroll_ && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4.0f)
            ImGui::SetScrollHereY(1.0f);
        ImGui::EndChild();
    }

private:
    void refresh() {
        records_ = Logger::instance().recent(800);
        lastRefreshMs_ = panelNowMs();
    }

    std::vector<LogRecord> records_;
    double lastRefreshMs_ = 0.0;
    int levelFilter_ = (int)LogLevel::Debug;
    bool autoScroll_ = true;
    char filter_[96] = "";
};

}  // namespace

std::unique_ptr<StudioPanels> createGroundingPanel() { return std::make_unique<GroundingPanel>(); }
std::unique_ptr<StudioPanels> createElementsPanel() { return std::make_unique<ElementsPanel>(); }
std::unique_ptr<StudioPanels> createOcrPanel() { return std::make_unique<OcrPanel>(); }
std::unique_ptr<StudioPanels> createLogPanel() { return std::make_unique<LogPanel>(); }

}  // namespace pc
