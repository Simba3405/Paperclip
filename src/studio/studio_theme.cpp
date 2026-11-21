// paperclip/src/studio/studio_theme.cpp
// DSH-style dark theme: ImGui style, CJK/mono fonts, pills, sidebar rows,
// buttons and toasts. Kept deliberately small so every pixel can be tuned here.
#include "studio_theme.h"

#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <string>

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"

#include "studio_backend.h"
#include "studio_ui.h"

namespace pc {
namespace theme {

// ------------------------------------------------------------------ palette
// Dark defaults; setThemeMode() reassigns these for the light theme so every
// hand-painted studio surface follows the active theme.
ImU32 kBg = IM_COL32(13, 15, 19, 255);
ImU32 kPanel = IM_COL32(19, 23, 29, 255);
ImU32 kCard = IM_COL32(26, 31, 39, 255);
ImU32 kCardHover = IM_COL32(34, 40, 50, 255);
ImU32 kBorder = IM_COL32(40, 46, 56, 255);
ImU32 kPrimary = IM_COL32(86, 146, 250, 255);
ImU32 kPrimaryDim = IM_COL32(46, 84, 150, 255);
ImU32 kAccent = IM_COL32(56, 189, 248, 255);
ImU32 kSuccess = IM_COL32(52, 211, 153, 255);
ImU32 kWarn = IM_COL32(245, 180, 60, 255);
ImU32 kDanger = IM_COL32(244, 114, 114, 255);
ImU32 kText = IM_COL32(232, 235, 241, 255);
ImU32 kTextDim = IM_COL32(158, 166, 178, 255);
ImU32 kTextFaint = IM_COL32(110, 118, 132, 255);
ImU32 kUserBubble = IM_COL32(43, 84, 158, 255);
ImU32 kCardElevated = IM_COL32(33, 39, 49, 255);
ImU32 kScrim = IM_COL32(8, 10, 14, 168);
ImU32 kFocus = IM_COL32(120, 170, 255, 255);
ImU32 kTrack = IM_COL32(49, 56, 68, 255);

namespace {
ThemeMode g_themeMode = ThemeMode::Dark;
bool g_light = false;

bool osPrefersLight() {
    DWORD value = 0;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER,
                     L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &size) ==
        ERROR_SUCCESS)
        return value != 0;
    return false;
}
}  // namespace

ThemeMode themeMode() { return g_themeMode; }
bool isLight() { return g_light; }
ImU32 surfaceBg() { return kBg; }

const char* themeModeName(ThemeMode mode) {
    switch (mode) {
        case ThemeMode::Light: return "浅色";
        case ThemeMode::Dark: return "深色";
        default: return "跟随系统";
    }
}

ImU32 hudSurface() {
    return g_light ? IM_COL32(255, 255, 255, 236) : IM_COL32(18, 21, 28, 238);
}

void setThemeMode(ThemeMode mode) {
    g_themeMode = mode;
    g_light = mode == ThemeMode::Light ||
              (mode == ThemeMode::System && osPrefersLight());
    if (g_light) {
        kBg = IM_COL32(246, 247, 249, 255);
        kPanel = IM_COL32(255, 255, 255, 255);
        kCard = IM_COL32(255, 255, 255, 255);
        kCardHover = IM_COL32(242, 245, 249, 255);
        kBorder = IM_COL32(226, 230, 236, 255);
        kPrimary = IM_COL32(37, 99, 235, 255);
        kPrimaryDim = IM_COL32(29, 78, 216, 255);
        kAccent = IM_COL32(12, 116, 144, 255);
        kSuccess = IM_COL32(21, 160, 73, 255);
        kWarn = IM_COL32(180, 95, 6, 255);
        kDanger = IM_COL32(200, 35, 35, 255);
        kText = IM_COL32(26, 32, 44, 255);
        kTextDim = IM_COL32(79, 87, 100, 255);
        kTextFaint = IM_COL32(112, 120, 134, 255);
        kUserBubble = IM_COL32(37, 99, 235, 255);
        kCardElevated = IM_COL32(255, 255, 255, 255);
        kScrim = IM_COL32(16, 18, 24, 120);
        kFocus = IM_COL32(37, 99, 235, 255);
        kTrack = IM_COL32(232, 236, 242, 255);
    } else {
        kBg = IM_COL32(13, 15, 19, 255);
        kPanel = IM_COL32(19, 23, 29, 255);
        kCard = IM_COL32(26, 31, 39, 255);
        kCardHover = IM_COL32(34, 40, 50, 255);
        kBorder = IM_COL32(40, 46, 56, 255);
        kPrimary = IM_COL32(86, 146, 250, 255);
        kPrimaryDim = IM_COL32(46, 84, 150, 255);
        kAccent = IM_COL32(56, 189, 248, 255);
        kSuccess = IM_COL32(52, 211, 153, 255);
        kWarn = IM_COL32(245, 180, 60, 255);
        kDanger = IM_COL32(244, 114, 114, 255);
        kText = IM_COL32(232, 235, 241, 255);
        kTextDim = IM_COL32(158, 166, 178, 255);
        kTextFaint = IM_COL32(110, 118, 132, 255);
        kUserBubble = IM_COL32(43, 84, 158, 255);
        kCardElevated = IM_COL32(33, 39, 49, 255);
        kScrim = IM_COL32(8, 10, 14, 168);
        kFocus = IM_COL32(120, 170, 255, 255);
        kTrack = IM_COL32(49, 56, 68, 255);
    }
    applyStyle();
}

namespace {

Fonts g_fonts;

struct ToastEntry {
    std::string text;
    bool error = false;
    double untilMs = 0;
};
std::deque<ToastEntry> g_toasts;

ImU32 blendColor(ImU32 a, ImU32 b, float t) {
    int aa = (int)((a >> 24) & 0xFF), ar = (int)((a >> 16) & 0xFF), ag = (int)((a >> 8) & 0xFF),
        ab = (int)(a & 0xFF);
    int ba = (int)((b >> 24) & 0xFF), br = (int)((b >> 16) & 0xFF), bg = (int)((b >> 8) & 0xFF),
        bb = (int)(b & 0xFF);
    return IM_COL32((int)(ar + (br - ar) * t), (int)(ag + (bg - ag) * t),
                    (int)(ab + (bb - ab) * t), (int)(aa + (ba - aa) * t));
}

}  // namespace

Fonts& fonts() { return g_fonts; }

void loadFonts(ImGuiIO& io) {
    // Base atlas: FULL simplified CJK (covers rare BMP characters like 帧/幕/阈
    // as well as uncommon names), not just the "common" subset.
    static ImVector<ImWchar> glyphRanges;
    ImFontGlyphRangesBuilder builder;
    builder.AddRanges(io.Fonts->GetGlyphRangesChineseFull());
    builder.AddText("帧幕屏率候缩放录回宏验阈值置信度倍轮询勾选截屏重置焦点"
                    "暂挂载引擎叠加层裁剪平移拖拽滚轮定位候选操场"
                    "会话权限标签工具调用思考折叠发送停止统计目录预览插画"
                    "折叠展开气泡胶囊圆角外观主题深色");
    builder.BuildRanges(&glyphRanges);
    // Mono/inline-code font: only common CJK (a full-range 14px merge would blow
    // up the atlas; code blocks are ASCII 99% of the time).
    static ImVector<ImWchar> monoGlyphRanges;
    ImFontGlyphRangesBuilder monoBuilder;
    monoBuilder.AddRanges(io.Fonts->GetGlyphRangesChineseSimplifiedCommon());
    monoBuilder.AddText("设置取消保存输入输出执行失败成功状态目标步骤区域点击工具结果");
    monoBuilder.BuildRanges(&monoGlyphRanges);
    // Full CJK at 16px needs more atlas width than ImGui's default 4096 heuristics
    // would pick for 21k glyphs; build it once at startup (not on the first frame).
    io.Fonts->TexDesiredWidth = 4096;

    const char* cjkCandidates[] = {
        "C:\\Windows\\Fonts\\msyh.ttc", "C:\\Windows\\Fonts\\msyhbd.ttc",
        "C:\\Windows\\Fonts\\Deng.ttf", "C:\\Windows\\Fonts\\simhei.ttf",
        "C:\\Windows\\Fonts\\simsun.ttc",
    };
    ImFontConfig bodyConfig;
    bodyConfig.OversampleH = 2;
    bodyConfig.OversampleV = 1;
    bodyConfig.PixelSnapH = true;
    const char* cjkPath = nullptr;
    for (const char* path : cjkCandidates) {
        if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) continue;
        g_fonts.body = io.Fonts->AddFontFromFileTTF(path, 16.0f, &bodyConfig, glyphRanges.Data);
        if (g_fonts.body != nullptr) {
            cjkPath = path;
            PC_LOGI("studio", "CJK font loaded: %s (16px, full range)", path);
            break;
        }
    }
    if (g_fonts.body == nullptr) {
        g_fonts.body = io.Fonts->AddFontDefault();
        PC_LOGW("studio", "no CJK font found - using ImGui default font");
    }
    // msyh misses some GB18030/rare BMP glyphs (龘/䶮…): merge SimSun as a
    // fallback while the body font is still the last loaded font.
    const char* simsunPath = "C:\\Windows\\Fonts\\simsun.ttc";
    if (g_fonts.body != nullptr && GetFileAttributesA(simsunPath) != INVALID_FILE_ATTRIBUTES) {
        ImFontConfig fallback;
        fallback.MergeMode = true;
        fallback.OversampleH = 1;
        fallback.OversampleV = 1;
        io.Fonts->AddFontFromFileTTF(simsunPath, 16.0f, &fallback, glyphRanges.Data);
        PC_LOGI("studio", "CJK fallback merged: %s", simsunPath);
    }
# if defined(IMGUI_USE_WCHAR32)
    // CJK Extension B+ (e.g. 𠮷 U+20BB7): merge SimSun-ExtB into the body font
    // while it is still the last loaded font. Only the characters the UI is
    // likely to see are added -- the whole ExtB plane would blow up the atlas.
    const char* extPath = "C:\\Windows\\Fonts\\simsunb.ttf";
    if (g_fonts.body != nullptr && GetFileAttributesA(extPath) != INVALID_FILE_ATTRIBUTES) {
        static ImVector<ImWchar> extRanges;
        if (extRanges.empty()) {
            ImFontGlyphRangesBuilder extBuilder;
            extBuilder.AddText("𠮷𪚥𠀀𠮬𪛔𠮶𡈽𡌛𡐓𡒉𡕷𡙡");  // ExtB chars seen in tests/names
            extBuilder.BuildRanges(&extRanges);
        }
        ImFontConfig extConfig;
        extConfig.MergeMode = true;
        extConfig.OversampleH = 1;
        extConfig.OversampleV = 1;
        io.Fonts->AddFontFromFileTTF(extPath, 16.0f, &extConfig, extRanges.Data);
        PC_LOGI("studio", "CJK Ext-B font merged: %s", extPath);
    }
# endif
    if (cjkPath != nullptr) {
        ImFontConfig titleConfig = bodyConfig;
        g_fonts.title = io.Fonts->AddFontFromFileTTF(cjkPath, 20.0f, &titleConfig,
                                                     glyphRanges.Data);
    }
    if (g_fonts.title == nullptr) g_fonts.title = g_fonts.body;
    const char* monoCandidates[] = {
        "C:\\Windows\\Fonts\\consola.ttf", "C:\\Windows\\Fonts\\cour.ttf",
        "C:\\Windows\\Fonts\\lucon.ttf",
    };
    ImFontConfig monoConfig;
    monoConfig.OversampleH = 1;
    monoConfig.OversampleV = 1;
    for (const char* path : monoCandidates) {
        if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) continue;
        ImFont* mono = io.Fonts->AddFontFromFileTTF(path, 14.0f, &monoConfig);
        if (mono == nullptr) continue;
        g_fonts.mono = mono;
        PC_LOGI("studio", "mono font loaded: %s (14px)", path);
        break;
    }
    if (g_fonts.mono == nullptr) g_fonts.mono = g_fonts.body;
    // Merge the CJK glyphs into the mono font so `设置` inside inline code or a
    // tool-card argument keeps rendering while ASCII stays monospaced.
    if (cjkPath != nullptr && g_fonts.mono != g_fonts.body) {
        ImFontConfig mergeConfig;
        mergeConfig.MergeMode = true;
        mergeConfig.OversampleH = 1;
        mergeConfig.OversampleV = 1;
        mergeConfig.PixelSnapH = true;
        mergeConfig.GlyphOffset = ImVec2(0.0f, 0.0f);
        io.Fonts->AddFontFromFileTTF(cjkPath, 14.0f, &mergeConfig, monoGlyphRanges.Data);
        PC_LOGI("studio", "mono font merged with CJK fallback (%s)", cjkPath);
    }
    io.FontDefault = g_fonts.body;
    // Build the glyph atlas now (before the first frame) so the first NewFrame
    // does not stutter while packing ~21k CJK glyphs.
    io.Fonts->Build();
}

void applyStyle() {
    ImGuiStyle& style = ImGui::GetStyle();
    // ---- density -----------------------------------------------------------
    // A calm 4px rhythm: compact controls (28-32px) for toolbars and lists,
    // 12px page padding, 8px between controls, 12px between cards/sections.
    style.WindowPadding = ImVec2(kSpace3 + 2.0f, kSpace3);  // 14 x 12
    style.FramePadding = ImVec2(kSpace2 + 1.0f, 5.0f);       // 9 x 5
    style.CellPadding = ImVec2(kSpace2, 5.0f);
    style.ItemSpacing = ImVec2(kSpace2, kSpace2 - 2.0f);     // 8 x 6
    style.ItemInnerSpacing = ImVec2(kSpace1 + 1.0f, kSpace1);
    style.TouchExtraPadding = ImVec2(0.0f, 0.0f);
    style.ScrollbarSize = 9.0f;
    style.GrabMinSize = 9.0f;
    style.DisabledAlpha = 0.42f;
    // ---- shape -------------------------------------------------------------
    style.WindowRounding = kRadiusLg;
    style.ChildRounding = kRadiusMd;
    style.FrameRounding = kRadiusSm + 1.0f;
    style.PopupRounding = kRadiusLg;
    style.ScrollbarRounding = kRadiusSm;
    style.GrabRounding = kRadiusSm;
    style.TabRounding = kRadiusSm + 1.0f;
    style.WindowBorderSize = 0.0f;
    style.ChildBorderSize = 1.0f;
    style.PopupBorderSize = 1.0f;
    style.FrameBorderSize = 0.0f;
    style.TabBarBorderSize = 1.0f;
    style.SeparatorTextBorderSize = 1.0f;
    style.SeparatorTextAlign = ImVec2(0.0f, 0.5f);
    style.SeparatorTextPadding = ImVec2(kSpace4, 3.0f);
    style.WindowTitleAlign = ImVec2(0.0f, 0.5f);

    const bool light = isLight();
    ImVec4* c = style.Colors;
    auto col = [](ImU32 v) { return ImGui::ColorConvertU32ToFloat4(v); };
    auto rgb = [](int r, int g, int b, int a = 255) {
        return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
    };
    c[ImGuiCol_Text] = col(kText);
    c[ImGuiCol_TextDisabled] = col(kTextFaint);
    c[ImGuiCol_WindowBg] = col(kBg);
    c[ImGuiCol_ChildBg] = col(kPanel);
    c[ImGuiCol_PopupBg] = col(kCardElevated);
    c[ImGuiCol_Border] = col(kBorder);
    c[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg] = col(kCard);
    c[ImGuiCol_FrameBgHovered] = col(kCardHover);
    c[ImGuiCol_FrameBgActive] = light ? rgb(226, 232, 242) : rgb(42, 49, 62);
    c[ImGuiCol_TitleBg] = col(kPanel);
    c[ImGuiCol_TitleBgActive] = col(kPanel);
    c[ImGuiCol_TitleBgCollapsed] = col(kPanel);
    c[ImGuiCol_MenuBarBg] = col(kPanel);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = light ? rgb(203, 213, 225) : rgb(56, 64, 78);
    c[ImGuiCol_ScrollbarGrabHovered] = light ? rgb(148, 163, 184) : rgb(76, 84, 102);
    c[ImGuiCol_ScrollbarGrabActive] = col(kPrimary);
    c[ImGuiCol_CheckMark] = col(kPrimary);
    c[ImGuiCol_SliderGrab] = col(kPrimary);
    c[ImGuiCol_SliderGrabActive] = col(kAccent);
    c[ImGuiCol_Button] = light ? rgb(241, 245, 249) : rgb(35, 41, 51);
    c[ImGuiCol_ButtonHovered] = light ? rgb(226, 232, 240) : rgb(46, 53, 66);
    c[ImGuiCol_ButtonActive] = col(kPrimaryDim);
    c[ImGuiCol_Header] = light ? rgb(238, 242, 247) : rgb(40, 47, 59);
    c[ImGuiCol_HeaderHovered] = light ? rgb(226, 232, 240) : rgb(50, 58, 73);
    c[ImGuiCol_HeaderActive] = col(kPrimaryDim);
    c[ImGuiCol_Separator] = col(withAlpha(kBorder, light ? 220 : 200));
    c[ImGuiCol_SeparatorHovered] = col(kPrimary);
    c[ImGuiCol_SeparatorActive] = col(kPrimary);
    c[ImGuiCol_ResizeGrip] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_Tab] = light ? rgb(243, 244, 246) : rgb(23, 28, 35);
    c[ImGuiCol_TabHovered] = light ? rgb(226, 232, 240) : rgb(36, 43, 54);
    c[ImGuiCol_TabActive] = light ? rgb(255, 255, 255) : rgb(33, 40, 50);
    c[ImGuiCol_TabUnfocused] = light ? rgb(249, 250, 251) : rgb(21, 26, 33);
    c[ImGuiCol_TabUnfocusedActive] = light ? rgb(255, 255, 255) : rgb(29, 35, 44);
    c[ImGuiCol_TextSelectedBg] = ImVec4(col(kPrimary).x, col(kPrimary).y, col(kPrimary).z, 0.28f);
    c[ImGuiCol_NavHighlight] = col(kFocus);
    c[ImGuiCol_TableHeaderBg] = light ? rgb(243, 244, 246) : rgb(23, 28, 35);
    c[ImGuiCol_TableBorderStrong] = col(kBorder);
    c[ImGuiCol_TableBorderLight] = light ? rgb(236, 240, 245) : rgb(30, 36, 44);
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = light ? ImVec4(0, 0, 0, 0.02f) : ImVec4(1, 1, 1, 0.02f);
}

ImU32 withAlpha(ImU32 color, int alpha) {
    return (color & 0x00FFFFFFu) | (((ImU32)alpha & 0xFFu) << 24);
}

void textColored(ImU32 color, const char* fmt, ...) {
    char buf[2048];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(color));
    ImGui::TextUnformatted(buf);
    ImGui::PopStyleColor();
}

void textDim(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kTextDim));
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
}

void hintText(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kTextDim));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(kSpace2, kSpace1));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

void separatorY(float pad) {
    ImGui::Dummy(ImVec2(0.0f, pad));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float width = ImGui::GetContentRegionAvail().x;
    dl->AddLine(p, ImVec2(p.x + width, p.y), withAlpha(kBorder, isLight() ? 220 : 190), 1.0f);
    ImGui::Dummy(ImVec2(0.0f, pad + 1.0f));
}

void pill(const char* text, ImU32 color, const char* tooltip) {
    ImFont* font = fonts().body;
    const float fontSize = ImGui::GetFontSize() * kScaleSmall;
    ImVec2 textSize = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text);
    const ImVec2 pad(8.0f, 3.0f);
    const ImVec2 size(textSize.x + pad.x * 2.0f, textSize.y + pad.y * 2.0f);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float rounding = size.y * 0.5f;
    dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y),
                      withAlpha(color, isLight() ? 24 : 36), rounding);
    dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y),
                withAlpha(color, isLight() ? 105 : 120), rounding);
    dl->AddText(font, fontSize,
                ImVec2(pos.x + pad.x, pos.y + (size.y - textSize.y) * 0.5f - 1.0f), color, text);
    ImGui::Dummy(size);
    if (tooltip && ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tooltip);
}

bool sidebarItem(const char* label, bool selected, const char* sub, const char* right) {
    ImGui::PushID(label);
    const float height = sub ? kRowTall + 2.0f : kRowNormal + 2.0f;
    ImVec2 size(ImGui::GetContentRegionAvail().x, height);
    ImVec2 pos = ImGui::GetCursorScreenPos();
    bool clicked = ImGui::InvisibleButton("##sidebar_row", size);
    bool hovered = ImGui::IsItemHovered();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImU32 bg = selected ? withAlpha(kPrimary, isLight() ? 26 : 48)
                        : (hovered ? withAlpha(kCardHover, isLight() ? 210 : 255)
                                   : IM_COL32(0, 0, 0, 0));
    if (selected || hovered) {
        dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + height), bg, kRadiusSm);
    }
    if (selected) {
        // 2px accent rail keeps the active row readable in both themes.
        dl->AddRectFilled(ImVec2(pos.x + 1.0f, pos.y + 7.0f),
                          ImVec2(pos.x + 3.0f, pos.y + height - 7.0f), kPrimary,
                          kRadiusPill);
    }
    ImFont* font = fonts().body;
    float fontSize = ImGui::GetFontSize();
    if (sub) {
        dl->AddText(font, fontSize, ImVec2(pos.x + kSpace3, pos.y + 6.0f),
                    selected ? kText : kTextDim, label);
        dl->AddText(font, fontSize * kScaleCaption, ImVec2(pos.x + kSpace3, pos.y + 26.0f),
                    selected ? withAlpha(kTextDim, 235) : kTextFaint, sub);
    } else {
        dl->AddText(font, fontSize,
                    ImVec2(pos.x + kSpace3, pos.y + (height - fontSize) * 0.5f),
                    selected ? kText : kTextDim, label);
    }
    if (right != nullptr) {
        float rightWidth = font->CalcTextSizeA(fontSize * kScaleCaption, FLT_MAX, 0.0f, right).x;
        dl->AddText(font, fontSize * kScaleCaption,
                    ImVec2(pos.x + size.x - rightWidth - kSpace2,
                           pos.y + (height - fontSize * kScaleCaption) * 0.5f),
                    kTextFaint, right);
    }
    ImGui::PopID();
    return clicked;
}

bool primaryButton(const char* label, ImVec2 size, bool enabled) {
    if (!enabled) ImGui::BeginDisabled();
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(kPrimary));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                          ImGui::ColorConvertU32ToFloat4(
                              blendColor(kPrimary, IM_COL32(255, 255, 255, 255), 0.14f)));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,
                          ImGui::ColorConvertU32ToFloat4(
                              blendColor(kPrimary, IM_COL32(0, 0, 0, 255), 0.18f)));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
    bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(4);
    if (!enabled) ImGui::EndDisabled();
    return clicked && enabled;
}

bool ghostButton(const char* label, ImVec2 size, bool enabled) {
    if (!enabled) ImGui::BeginDisabled();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                          ImGui::ColorConvertU32ToFloat4(kCardHover));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive,
                          ImGui::ColorConvertU32ToFloat4(kCard));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kTextDim));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Border,
                          ImGui::ColorConvertU32ToFloat4(withAlpha(kBorder, 190)));
    bool clicked = ImGui::Button(label, size);
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar();
    if (!enabled) ImGui::EndDisabled();
    return clicked && enabled;
}

void sectionTitle(const char* text) {
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    float fontSize = ImGui::GetFontSize() * 0.95f;
    float barHeight = fontSize - 2.0f;
    dl->AddRectFilled(ImVec2(pos.x, pos.y + 1.0f),
                      ImVec2(pos.x + 2.0f, pos.y + 1.0f + barHeight), kPrimary,
                      kRadiusPill);
    ImGui::SetCursorScreenPos(ImVec2(pos.x + kSpace2 + 2.0f, pos.y));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kText));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, kSpace2));
    ImGui::TextUnformatted(text);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

void toast(const std::string& message, bool error) {
    ToastEntry entry;
    entry.text = message;
    entry.error = error;
    entry.untilMs = ImGui::GetTime() * 1000.0 + 4200.0;
    g_toasts.push_back(entry);
    while (g_toasts.size() > 5) g_toasts.pop_front();
}

void drawToasts() {
    ImGuiIO& io = ImGui::GetIO();
    const double now = ImGui::GetTime() * 1000.0;
    while (!g_toasts.empty() && g_toasts.front().untilMs < now) g_toasts.pop_front();
    if (g_toasts.empty()) return;
    float y = io.DisplaySize.y - 52.0f;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImFont* font = fonts().body;
    float fontSize = ImGui::GetFontSize() * kScaleSmall;
    const float maxWidth = std::min(440.0f, io.DisplaySize.x - 32.0f);
    for (auto it = g_toasts.rbegin(); it != g_toasts.rend(); ++it) {
        float textWidth = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, it->text.c_str()).x;
        float width = std::min(maxWidth, textWidth + kSpace5 + 14.0f);
        ImVec2 pos(io.DisplaySize.x - width - kSpace3, y - 34.0f);
        ImVec2 end(pos.x + width, pos.y + 34.0f);
        dl->AddRectFilled(pos, end, kCardElevated, kRadiusMd);
        dl->AddRect(pos, end, withAlpha(it->error ? kDanger : kBorder, 210), kRadiusMd);
        dl->AddCircleFilled(ImVec2(pos.x + 15.0f, pos.y + 17.0f), 4.0f,
                            it->error ? kDanger : kAccent);
        dl->PushClipRect(ImVec2(pos.x + 26.0f, pos.y + 4.0f),
                         ImVec2(end.x - 10.0f, end.y - 4.0f), true);
        dl->AddText(font, fontSize, ImVec2(pos.x + 26.0f, pos.y + (34.0f - fontSize) * 0.5f),
                    kText, it->text.c_str());
        dl->PopClipRect();
        y -= 40.0f;
    }
}

}  // namespace theme
}  // namespace pc
