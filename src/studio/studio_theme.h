// paperclip/src/studio/studio_theme.h
// Studio visual language: dark/light themes, fonts (body/title/mono), pill
// badges, sidebar rows, buttons and toasts. Colours are opaque ABGR ImU32.
#pragma once

#include <string>

#include "imgui.h"

namespace pc {
namespace theme {

// -------------------------------------------------------------- design scale
// One 4px rhythm for the whole workbench: every panel gap, card padding and
// control height should come from these tokens so the UI keeps a consistent
// visual density instead of hand-tuned one-off offsets.
constexpr float kSpace1 = 4.0f;
constexpr float kSpace2 = 8.0f;
constexpr float kSpace3 = 12.0f;
constexpr float kSpace4 = 16.0f;
constexpr float kSpace5 = 24.0f;
constexpr float kRadiusSm = 6.0f;
constexpr float kRadiusMd = 8.0f;
constexpr float kRadiusLg = 12.0f;
constexpr float kRadiusPill = 999.0f;
// Type ramp: body/title fonts are fixed (16/20px); these are the ratios used
// for secondary text so labels, captions and hints share one scale.
constexpr float kScaleCaption = 0.78f;
constexpr float kScaleSmall = 0.86f;
constexpr float kScaleBody = 1.0f;
// Standard interactive row heights (used by sidebar/toolbar-style rows).
constexpr float kRowCompact = 28.0f;
constexpr float kRowNormal = 32.0f;
constexpr float kRowTall = 44.0f;

// ------------------------------------------------------------------- themes
enum class ThemeMode : int { System = 0, Dark = 1, Light = 2 };
ThemeMode themeMode();
const char* themeModeName(ThemeMode mode);
// Recolour the palette + rebuild the ImGui style; light follows the OS setting
// when mode == System.
void setThemeMode(ThemeMode mode);
bool isLight();
// Current accent/tone helper for surfaces that are painted by hand (HUD window).
ImU32 surfaceBg();
ImU32 hudSurface();

// ------------------------------------------------------------------ palette
extern ImU32 kBg;
extern ImU32 kPanel;
extern ImU32 kCard;
extern ImU32 kCardHover;
extern ImU32 kBorder;
extern ImU32 kPrimary;
extern ImU32 kPrimaryDim;
extern ImU32 kAccent;
extern ImU32 kSuccess;
extern ImU32 kWarn;
extern ImU32 kDanger;
extern ImU32 kText;
extern ImU32 kTextDim;
extern ImU32 kTextFaint;
extern ImU32 kUserBubble;
// Depth / interaction extras (additive - existing call sites keep working).
extern ImU32 kCardElevated;  // one step above kCard (popovers, floating bars)
extern ImU32 kScrim;         // modal backdrop
extern ImU32 kFocus;         // focus ring / selected outline
extern ImU32 kTrack;         // unfilled progress / meter track

// ------------------------------------------------------------------- fonts
struct Fonts {
    ImFont* body = nullptr;   // 16px CJK
    ImFont* title = nullptr;  // 20px CJK (headings / top bar)
    ImFont* mono = nullptr;   // 14px Consolas (paths/code/tool output)
};
Fonts& fonts();
void loadFonts(ImGuiIO& io);   // call before ImGui backend init
void applyStyle();             // ImGuiStyle colours + spacing/rounding

// ------------------------------------------------------------------ helpers
ImU32 withAlpha(ImU32 color, int alpha);
void textColored(ImU32 color, const char* fmt, ...);
void textDim(const char* text);
// Wrapped secondary explanation in the dim colour (card/section captions).
void hintText(const char* text);
void separatorY(float pad = 6.0f);

// pill badge: rounded capsule with coloured text; advances the cursor.
void pill(const char* text, ImU32 color, const char* tooltip = nullptr);
// sidebar row: 30px tall rounded hover/selected highlight.
bool sidebarItem(const char* label, bool selected, const char* sub = nullptr,
                 const char* right = nullptr);
// primary (filled) / ghost (outline) buttons.
bool primaryButton(const char* label, ImVec2 size = ImVec2(0, 0), bool enabled = true);
bool ghostButton(const char* label, ImVec2 size = ImVec2(0, 0), bool enabled = true);
// section title with primary left bar.
void sectionTitle(const char* text);
// toast notifications (bottom-right, stacked, auto fade)
void toast(const std::string& message, bool error = false);
void drawToasts();

}  // namespace theme
}  // namespace pc
