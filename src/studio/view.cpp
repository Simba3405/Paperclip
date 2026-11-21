// paperclip/src/studio/view.cpp
// Live screen view. The desktop image is a cached DX11 texture (only uploaded
// when this view is enabled and a new snapshot arrives, ~2-10fps); overlays are
// rebuilt into a small primitive cache at <=10fps and replayed every frame so
// the 60fps UI never pays for thousands of rectangle/label measurements while
// the user scrolls or types.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "imgui.h"
#include "paperclip/core/log.h"
#include "paperclip/studio/app.h"
#include "paperclip/vision/elements.h"

#include "studio_backend.h"
#include "studio_chat.h"
#include "studio_theme.h"
#include "studio_ui.h"

namespace pc {
namespace {

constexpr float kMinZoom = 0.10f;
constexpr float kMaxZoom = 2.00f;
constexpr double kOverlayRefreshMs = 100.0;  // 10fps overlay rebuild

double uiTimeMs() { return ImGui::GetTime() * 1000.0; }

double monoNowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

void drawLabel(ImDrawList* dl, ImVec2 pos, ImU32 color, const char* text) {
    ImFont* font = ImGui::GetFont();
    const float size = ImGui::GetFontSize() * theme::kScaleSmall;
    ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    ImVec2 p0 = ImVec2(pos.x, pos.y - 2.0f);
    ImVec2 p1 = ImVec2(pos.x + ts.x + theme::kSpace2 + 2.0f, pos.y + ts.y + 2.0f);
    const bool light = theme::isLight();
    dl->AddRectFilled(p0, p1, light ? IM_COL32(255, 255, 255, 232) : IM_COL32(14, 17, 22, 214),
                      theme::kRadiusSm - 2.0f);
    dl->AddRect(p0, p1, (color & 0x00FFFFFFu) | (light ? 0x50000000u : 0x70000000u),
                theme::kRadiusSm - 2.0f);
    dl->AddText(font, size, ImVec2(pos.x + theme::kSpace1 + 1.0f, pos.y), color, text);
}

// The live canvas is usually collapsed; instead of leaving a large decorative
// blank, draw one compact, self-explanatory card that explains what this view is
// for and offers the single action (enable / capture).
bool drawCanvasEmptyCard(ImDrawList* dl, ImVec2 origin, ImVec2 avail, const char* title,
                         const char* desc, const char* buttonLabel, const char* hint,
                         const char* badge) {
    const float margin = theme::kSpace3;
    const float cardW = std::min(std::max(avail.x - margin * 2.0f, 120.0f), 470.0f);
    const bool compactH = cardW < 340.0f;
    const bool tinyH = avail.y < 150.0f;  // split panels can be very short
    const float padX = compactH ? theme::kSpace3 : theme::kSpace5;
    const float padY = tinyH ? theme::kSpace2 : (compactH ? theme::kSpace3 : theme::kSpace4);
    ImFont* body = theme::fonts().body;
    const float titleSize = ImGui::GetFontSize();
    const float descSize = ImGui::GetFontSize() * theme::kScaleSmall;
    const float hintSize = ImGui::GetFontSize() * theme::kScaleCaption;
    const float wrapW = cardW - padX * 2.0f;
    const char* descText = tinyH ? "" : desc;
    const char* hintText = tinyH ? nullptr : hint;
    ImVec2 descTs = body->CalcTextSizeA(descSize, FLT_MAX, wrapW, descText);
    float badgeSize = tinyH ? 0.0f : (compactH ? 28.0f : 36.0f);
    float cardH = padY * 2.0f + badgeSize + (badgeSize > 0.0f ? theme::kSpace2 : 0.0f) +
                  titleSize + theme::kSpace1 + descTs.y + theme::kSpace4 + 30.0f;
    if (hintText != nullptr) cardH += theme::kSpace2 + hintSize + 2.0f;
    cardH = std::min(cardH, avail.y - theme::kSpace2 * 2.0f);
    ImVec2 cardPos(origin.x + (avail.x - cardW) * 0.5f,
                   origin.y + (avail.y - cardH) * 0.5f);
    cardPos.x = std::max(cardPos.x, origin.x + 4.0f);
    cardPos.y = std::max(cardPos.y, origin.y + 4.0f);
    ImVec2 cardEnd(cardPos.x + cardW, cardPos.y + cardH);

    // panel background + inset border (also serves as the canvas frame)
    dl->AddRectFilled(origin, ImVec2(origin.x + avail.x, origin.y + avail.y),
                      theme::kPanel);
    dl->AddRect(ImVec2(origin.x + 0.5f, origin.y + 0.5f),
                ImVec2(origin.x + avail.x - 0.5f, origin.y + avail.y - 0.5f),
                theme::withAlpha(theme::kBorder, 150));
    dl->AddRectFilled(cardPos, cardEnd, theme::kCard, theme::kRadiusLg);
    dl->AddRect(cardPos, cardEnd, theme::withAlpha(theme::kBorder, 220), theme::kRadiusLg);

    float y = cardPos.y + padY;
    // small monitor glyph in an accent badge (no icon font dependency)
    ImVec2 badgePos(cardPos.x + (cardW - badgeSize) * 0.5f, y);
    if (badgeSize > 0.0f) {
        dl->AddRectFilled(badgePos, ImVec2(badgePos.x + badgeSize, badgePos.y + badgeSize),
                          theme::withAlpha(theme::kPrimary, 30), theme::kRadiusMd);
        dl->AddRect(badgePos, ImVec2(badgePos.x + badgeSize, badgePos.y + badgeSize),
                    theme::withAlpha(theme::kPrimary, 110), theme::kRadiusMd);
        const float gx = badgePos.x + badgeSize * 0.24f;
        const float gy = badgePos.y + badgeSize * 0.30f;
        const float gw = badgeSize * 0.52f;
        const float gh = badgeSize * 0.36f;
        dl->AddRect(ImVec2(gx, gy), ImVec2(gx + gw, gy + gh),
                    theme::withAlpha(theme::kPrimary, 235), 2.0f, 0, 1.4f);
        dl->AddLine(ImVec2(badgePos.x + badgeSize * 0.5f, gy + gh),
                    ImVec2(badgePos.x + badgeSize * 0.5f, gy + gh + 3.0f),
                    theme::withAlpha(theme::kPrimary, 235), 1.4f);
        dl->AddLine(ImVec2(badgePos.x + badgeSize * 0.36f, gy + gh + 3.0f),
                    ImVec2(badgePos.x + badgeSize * 0.64f, gy + gh + 3.0f),
                    theme::withAlpha(theme::kPrimary, 235), 1.4f);
        if (badge != nullptr && badge[0] != 0) {
            // badge caption sits at the card's top-right corner, like a status tag
            const float padSize = theme::kSpace4;
            ImVec2 tagTs = body->CalcTextSizeA(padSize, FLT_MAX, 0.0f, badge);
            dl->AddText(body, padSize,
                        ImVec2(cardPos.x + cardW - theme::kSpace3 - tagTs.x,
                               cardPos.y + padY * 0.5f),
                        theme::withAlpha(theme::kTextFaint, 220), badge);
        }
    }
    if (badgeSize > 0.0f) {
        y += badgeSize + theme::kSpace2;
    }
    // title
    ImVec2 titleTs = body->CalcTextSizeA(titleSize, FLT_MAX, 0.0f, title);
    dl->AddText(body, titleSize, ImVec2(cardPos.x + (cardW - titleTs.x) * 0.5f, y),
                theme::kText, title);
    y += titleSize + theme::kSpace1;
    // description (centered wrapped block)
    dl->AddText(body, descSize, ImVec2(cardPos.x + padX, y), theme::kTextDim, descText, nullptr,
                wrapW);
    y += descTs.y + theme::kSpace4;
    // primary action (single, centered) + optional dim hint below
    bool clicked = false;
    const ImVec2 buttonSize(compactH ? 150.0f : 168.0f, 30.0f);
    ImGui::SetCursorScreenPos(ImVec2(cardPos.x + (cardW - buttonSize.x) * 0.5f, y));
    if (theme::primaryButton(buttonLabel, buttonSize)) clicked = true;
    y += buttonSize.y + theme::kSpace2;
    if (hintText != nullptr) {
        ImVec2 hintTs = body->CalcTextSizeA(hintSize, FLT_MAX, wrapW, hintText);
        dl->AddText(body, hintSize, ImVec2(cardPos.x + (cardW - hintTs.x) * 0.5f, y),
                    theme::kTextFaint, hintText, nullptr, wrapW);
    }
    return clicked;
}

// Dashed rectangle: ImGui has no dashed stroke, so emit short line segments.
void addDashedRect(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 color, float thickness,
                   float dash = 5.0f, float gap = 4.0f) {
    float step = dash + gap;
    for (float x = a.x; x < b.x; x += step) {
        float x2 = std::min(x + dash, b.x);
        dl->AddLine(ImVec2(x, a.y), ImVec2(x2, a.y), color, thickness);
        dl->AddLine(ImVec2(x, b.y), ImVec2(x2, b.y), color, thickness);
    }
    for (float y = a.y; y < b.y; y += step) {
        float y2 = std::min(y + dash, b.y);
        dl->AddLine(ImVec2(a.x, y), ImVec2(a.x, y2), color, thickness);
        dl->AddLine(ImVec2(b.x, y), ImVec2(b.x, y2), color, thickness);
    }
}

bool rectsOverlap(const ImVec2& a, const ImVec2& b, const ImVec2& clipA, const ImVec2& clipB) {
    return a.x < clipB.x && b.x > clipA.x && a.y < clipB.y && b.y > clipA.y;
}

// Topmost / most specific element under an image-space point.
const Element* pickElementAt(const Snapshot& snapshot, const PointI& p, bool wantCv, bool wantOcr) {
    const Element* best = nullptr;
    long long bestScore = std::numeric_limits<long long>::max();
    for (const Element& e : snapshot.elements) {
        if (e.bounds.empty() || !e.bounds.contains(p)) continue;
        if (e.source == ElementSource::Cv && !wantCv) continue;
        if (e.source == ElementSource::Ocr && !wantOcr) continue;
        if (e.source == ElementSource::Uia && !e.visible) continue;
        int weight = e.source == ElementSource::Uia ? 0
                   : e.source == ElementSource::Win32 ? 1
                   : e.source == ElementSource::Memory ? 2
                   : e.source == ElementSource::Ocr ? 3 : 4;
        long long score = (long long)weight * 100000000LL + (long long)e.bounds.area();
        if (score < bestScore) {
            bestScore = score;
            best = &e;
        }
    }
    return best;
}

int pickOcrLineAt(const Snapshot& snapshot, const PointI& p) {
    int best = -1;
    int bestArea = std::numeric_limits<int>::max();
    for (int i = 0; i < (int)snapshot.ocrLines.size(); ++i) {
        const OcrLine& line = snapshot.ocrLines[(size_t)i];
        if (line.bounds.empty() || !line.bounds.contains(p)) continue;
        if (line.bounds.area() < bestArea) {
            bestArea = line.bounds.area();
            best = i;
        }
    }
    return best;
}

// ------------------------------------------------------------ overlay cache ---
struct OverlayPrim {
    enum Kind { Rect, FilledRect, DashedRect, Line, Label } kind = Rect;
    ImVec2 a{0, 0};
    ImVec2 b{0, 0};
    ImU32 color = 0;
    float thickness = 1.0f;
    float rounding = 0.0f;
    bool selected = false;
    std::string text;
};

struct OverlayCache {
    std::vector<OverlayPrim> prims;
    uint64_t seq = 0;
    float zoom = -1.0f;
    ImVec2 pan{0, 0};
    ImVec2 origin{0, 0};
    ImVec2 avail{0, 0};
    int selectedId = -2;
    int hoveredId = -2;
    int selectedOcr = -2;
    int hoveredOcr = -2;
    bool uia = true, cv = true, ocr = true, grounding = true;
    size_t groundingCount = 0;
    double builtMs = 0;
    bool valid = false;
};

OverlayCache g_overlay;

// Bottom-left status rail. Segments are dropped one by one when the canvas gets
// narrow, so the rail never overflows the chat column or wraps to a second line.
void drawCanvasHud(ImDrawList* dl, ImVec2 origin, ImVec2 avail, float zoom, int fw, int fh,
                   size_t elements, size_t ocrLines, double ageMs, float perceptionMs) {
    struct Seg {
        const char* label;
        std::string value;
        ImU32 valueColor;
        ImU32 dot;
    };
    std::vector<Seg> segs;
    char buf[64];
    snprintf(buf, sizeof(buf), "%.2fx", zoom);
    segs.push_back({"缩放", buf, theme::kText, 0});
    snprintf(buf, sizeof(buf), "%dx%d", fw, fh);
    segs.push_back({"画面", buf, theme::kText, 0});
    ImU32 ageColor = theme::kTextDim;
    ImU32 dot = theme::kTextFaint;
    std::string ageText;
    if (ageMs >= 0.0) {
        dot = ageMs < 1500 ? theme::kSuccess : (ageMs < 4000 ? theme::kWarn : theme::kDanger);
        ageColor = dot;
        if (ageMs < 1000.0) {
            snprintf(buf, sizeof(buf), "%.0fms 前", ageMs);
        } else {
            snprintf(buf, sizeof(buf), "%.1fs 前", ageMs / 1000.0);
        }
        ageText = buf;
    } else {
        ageText = "等待首帧";
    }
    segs.push_back({"快照", ageText, ageColor, dot});
    segs.push_back({"元素", std::to_string(elements), theme::kTextDim, 0});
    segs.push_back({"OCR", std::to_string(ocrLines), theme::kTextDim, 0});
    if (perceptionMs > 0.0f) {
        snprintf(buf, sizeof(buf), "%.0fms", perceptionMs);
        segs.push_back({"感知", buf, theme::kTextDim, 0});
    }
    ImFont* body = theme::fonts().body;
    ImFont* mono = theme::fonts().mono;
    const float labelSize = ImGui::GetFontSize() * theme::kScaleCaption;
    const float valueSize = std::min(ImGui::GetFontSize() * 0.82f, 13.0f);
    const float gap = theme::kSpace2 + 2.0f;
    const float padX = theme::kSpace3;
    const float height = 26.0f;
    auto segWidth = [&](const Seg& s) {
        float w = body->CalcTextSizeA(labelSize, FLT_MAX, 0.0f, s.label).x + 4.0f +
                  mono->CalcTextSizeA(valueSize, FLT_MAX, 0.0f, s.value.c_str()).x;
        if (s.dot != 0) w += 9.0f;
        return w;
    };
    auto totalWidth = [&]() {
        float total = padX * 2.0f;
        for (size_t i = 0; i < segs.size(); ++i)
            total += segWidth(segs[i]) + (i ? gap : 0.0f);
        return total;
    };
    while (segs.size() > 3 && totalWidth() > avail.x - theme::kSpace4)
        segs.pop_back();
    const float width = std::min(totalWidth(), avail.x - theme::kSpace2 * 2.0f);
    ImVec2 p(origin.x + theme::kSpace2, origin.y + avail.y - height - theme::kSpace2);
    ImVec2 e(p.x + width, p.y + height);
    dl->AddRectFilled(p, e, theme::withAlpha(theme::kCardElevated, 236), theme::kRadiusMd);
    dl->AddRect(p, e, theme::withAlpha(theme::kBorder, 210), theme::kRadiusMd);
    float x = p.x + padX;
    for (size_t i = 0; i < segs.size(); ++i) {
        if (i > 0)
            dl->AddLine(ImVec2(x - gap * 0.5f, p.y + 7.0f),
                        ImVec2(x - gap * 0.5f, p.y + height - 7.0f),
                        theme::withAlpha(theme::kBorder, 140));
        if (segs[i].dot != 0) {
            dl->AddCircleFilled(ImVec2(x + 3.0f, p.y + height * 0.5f), 3.0f, segs[i].dot);
            x += 9.0f;
        }
        dl->AddText(body, labelSize, ImVec2(x, p.y + (height - labelSize) * 0.5f - 1.0f),
                    theme::kTextFaint, segs[i].label);
        x += body->CalcTextSizeA(labelSize, FLT_MAX, 0.0f, segs[i].label).x + 4.0f;
        dl->AddText(mono, valueSize, ImVec2(x, p.y + (height - valueSize) * 0.5f),
                    segs[i].valueColor, segs[i].value.c_str());
        x += mono->CalcTextSizeA(valueSize, FLT_MAX, 0.0f, segs[i].value.c_str()).x + gap;
    }
}

void drawPrims(ImDrawList* dl) {
    for (const OverlayPrim& prim : g_overlay.prims) {
        switch (prim.kind) {
            case OverlayPrim::Rect:
                dl->AddRect(prim.a, prim.b, prim.color, prim.rounding, 0, prim.thickness);
                break;
            case OverlayPrim::FilledRect:
                dl->AddRectFilled(prim.a, prim.b, prim.color, prim.rounding);
                break;
            case OverlayPrim::DashedRect:
                addDashedRect(dl, prim.a, prim.b, prim.color, prim.thickness, 4.0f, 3.0f);
                break;
            case OverlayPrim::Line:
                dl->AddLine(prim.a, prim.b, prim.color, prim.thickness);
                break;
            case OverlayPrim::Label:
                drawLabel(dl, prim.a, prim.color, prim.text.c_str());
                break;
        }
    }
}

}  // namespace

void studioFitView(StudioApp& app) {
    StudioUiState& ui = studioUi();
    const Snapshot& snapshot = app.snapshot();
    int w = snapshot.frame.width();
    int h = snapshot.frame.height();
    if (w <= 0 || h <= 0 || ui.canvasW < 8.0f || ui.canvasH < 8.0f) {
        ui.zoom = 0.5f;
        return;
    }
    float fitX = (ui.canvasW - 24.0f) / (float)w;
    float fitY = (ui.canvasH - 24.0f) / (float)h;
    ui.zoom = std::max(0.01f, std::min(fitX, fitY));
    ui.pan.x = (ui.canvasW - w * ui.zoom) * 0.5f;
    ui.pan.y = (ui.canvasH - h * ui.zoom) * 0.5f;
    ui.viewInitialized = true;
}

void StudioApp::drawScreenView(bool showUia, bool showCv, bool showOcr, float zoom) {
    const double startMs = monoNowMs();
    StudioUiState& ui = studioUi();
    StudioBackend* backend = studioBackend();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 avail = ImGui::GetContentRegionAvail();
    avail.x = std::max(avail.x, 32.0f);
    avail.y = std::max(avail.y, 32.0f);
    ImVec2 origin = ImGui::GetCursorScreenPos();
    ui.canvasW = avail.x;
    ui.canvasH = avail.y;
    ui.canvasOrigin = origin;
    const Snapshot& snapshot = snapshot_;
    const Image& frame = snapshot.frame;

    // ---- disabled: the live view is collapsed by default (perception runs at
    // 2-10fps, showing it costs GPU uploads and overlay rebuilds).
    if (!ui.showVisionLive) {
        ImGui::InvisibleButton("##canvas_off", avail);
        if (drawCanvasEmptyCard(
                dl, origin, avail, "实时画面已折叠",
                "默认关闭以保持界面流畅。开启后以约 10fps 刷新桌面画面，并叠加 UIA / OCR / "
                "CV 元素框；拖动可平移，滚轮缩放。",
                "启用实时画面", "顶部栏「实时画面」勾选项可随时开关", "OFF")) {
            ui.showVisionLive = true;
            ui.viewInitialized = false;
            requestPerception(false);
        }
        return;
    }

    // Live view enabled: make sure a texture exists (uploads itself reactively,
    // only on a new snapshot sequence and at most ~15fps).
    studioMaybeUploadFrame(*this);
    bool hasImage = !frame.empty() && backend != nullptr && backend->frameSrv != nullptr;
    if (hasImage) {
        ImGui::InvisibleButton("##canvas", avail,
                               ImGuiButtonFlags_MouseButtonLeft |
                                   ImGuiButtonFlags_MouseButtonRight |
                                   ImGuiButtonFlags_MouseButtonMiddle);
    } else {
        ImGui::InvisibleButton("##canvas_wait", avail);
    }
    if (!hasImage) {
        if (drawCanvasEmptyCard(
                dl, origin, avail, "等待首个感知快照",
                "感知引擎启动后会自动显示桌面画面。若长时间没有画面，可手动采集一次；"
                "首次截图需要初始化 OCR / UIA，通常需要 1-3 秒。",
                "立即采集", "快捷键 F5 可随时重新采集", "SYNC")) {
            requestPerception(true);
        }
        return;
    }

    const int fw = frame.width();
    const int fh = frame.height();
    float z = std::max(kMinZoom, std::min(kMaxZoom, zoom));
    if (!ui.viewInitialized) {
        studioFitView(*this);
        z = std::max(kMinZoom, std::min(kMaxZoom, ui.zoom));
    }
    ui.zoom = z;

    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();
    ImGuiIO& io = ImGui::GetIO();
    ImVec2 mouse = io.MousePos;

    // scroll wheel = zoom around the cursor
    if (hovered && io.MouseWheel != 0.0f) {
        float oldZoom = z;
        float newZoom = std::max(kMinZoom, std::min(kMaxZoom, oldZoom * powf(1.15f, io.MouseWheel)));
        if (newZoom != oldZoom) {
            ImVec2 imgPt((mouse.x - (origin.x + ui.pan.x)) / oldZoom,
                         (mouse.y - (origin.y + ui.pan.y)) / oldZoom);
            ui.pan.x = mouse.x - origin.x - imgPt.x * newZoom;
            ui.pan.y = mouse.y - origin.y - imgPt.y * newZoom;
            z = newZoom;
            ui.zoom = z;
        }
    }
    if (active && (ImGui::IsMouseDragging(ImGuiMouseButton_Left) ||
                   ImGui::IsMouseDragging(ImGuiMouseButton_Middle) ||
                   ImGui::IsMouseDragging(ImGuiMouseButton_Right))) {
        ui.pan.x += io.MouseDelta.x;
        ui.pan.y += io.MouseDelta.y;
    }
    if (ui.focusElementId >= 0) {
        if (const Element* e = snapshot.element(ui.focusElementId)) {
            ui.selectedElementId = ui.focusElementId;
            ui.selectedOcrLine = -1;
            ui.focusRect = e->bounds;
            ui.hasFocusRect = true;
            ui.flashUntilMs = uiTimeMs() + 1200.0;
        }
        ui.focusElementId = -1;
    }
    if (ui.hasFocusRect && !ui.focusRect.empty()) {
        float cx = ui.focusRect.x + ui.focusRect.w * 0.5f;
        float cy = ui.focusRect.y + ui.focusRect.h * 0.5f;
        ui.pan.x = avail.x * 0.5f - cx * z;
        ui.pan.y = avail.y * 0.5f - cy * z;
        ui.hasFocusRect = false;
    }

    ImVec2 imgTopLeft(origin.x + ui.pan.x, origin.y + ui.pan.y);
    ImVec2 imgBottomRight(imgTopLeft.x + fw * z, imgTopLeft.y + fh * z);
    ImVec2 mouseImg((mouse.x - imgTopLeft.x) / z, (mouse.y - imgTopLeft.y) / z);
    const bool mouseInImage = mouse.x >= imgTopLeft.x && mouse.x < imgBottomRight.x &&
                              mouse.y >= imgTopLeft.y && mouse.y < imgBottomRight.y;
    PointI hitPos((int)floorf(mouseImg.x), (int)floorf(mouseImg.y));
    const Element* hitElement =
        (hovered && mouseInImage) ? pickElementAt(snapshot, hitPos, showCv, showOcr) : nullptr;
    int hitOcr = (hovered && mouseInImage) ? pickOcrLineAt(snapshot, hitPos) : -1;
    ui.hoveredElementId = hitElement ? hitElement->id : -1;
    ui.hoveredOcrLine = hitOcr;
    if (ImGui::IsItemActivated() && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && mouseInImage) {
        if (hitElement) {
            ui.selectedElementId = hitElement->id;
            ui.selectedOcrLine = -1;
        } else if (hitOcr >= 0) {
            ui.selectedOcrLine = hitOcr;
            ui.selectedElementId = -1;
        } else {
            ui.selectedElementId = -1;
            ui.selectedOcrLine = -1;
        }
    }

    // ---- draw: desktop image (single quad, uploaded snapshot texture) ----
    dl->AddImage((ImTextureID)(intptr_t)backend->frameSrv, imgTopLeft, imgBottomRight);
    dl->AddRect(imgTopLeft, imgBottomRight, IM_COL32(80, 84, 100, 255));

    auto toScreen = [&](const RectI& r) {
        return std::pair<ImVec2, ImVec2>(
            ImVec2(imgTopLeft.x + r.x * z, imgTopLeft.y + r.y * z),
            ImVec2(imgTopLeft.x + (r.x + r.w) * z, imgTopLeft.y + (r.y + r.h) * z));
    };
    auto visible = [&](const ImVec2& a, const ImVec2& b) {
        return rectsOverlap(a, b, origin, ImVec2(origin.x + avail.x, origin.y + avail.y));
    };

    // ---- overlay primitives: rebuild at most every kOverlayRefreshMs, or when
    // the view/selection changed. Replayed via draw list in O(prims) each frame.
    OverlayCache& cache = g_overlay;
    const size_t groundingCount = groundResult_.candidates.size();
    const bool cacheStale =
        !cache.valid || cache.seq != snapshot.screenSeq || cache.zoom != z ||
        cache.pan.x != ui.pan.x || cache.pan.y != ui.pan.y || cache.origin.x != origin.x ||
        cache.origin.y != origin.y || cache.avail.x != avail.x || cache.avail.y != avail.y ||
        cache.selectedId != ui.selectedElementId || cache.hoveredId != ui.hoveredElementId ||
        cache.selectedOcr != ui.selectedOcrLine || cache.hoveredOcr != ui.hoveredOcrLine ||
        cache.uia != showUia || cache.cv != showCv || cache.ocr != showOcr ||
        cache.grounding != ui.overlayGrounding || cache.groundingCount != groundingCount ||
        monoNowMs() - cache.builtMs > kOverlayRefreshMs;
    if (cacheStale) {
        cache.prims.clear();
        cache.seq = snapshot.screenSeq;
        cache.zoom = z;
        cache.pan = ui.pan;
        cache.origin = origin;
        cache.avail = avail;
        cache.selectedId = ui.selectedElementId;
        cache.hoveredId = ui.hoveredElementId;
        cache.selectedOcr = ui.selectedOcrLine;
        cache.hoveredOcr = ui.hoveredOcrLine;
        cache.uia = showUia;
        cache.cv = showCv;
        cache.ocr = showOcr;
        cache.grounding = ui.overlayGrounding;
        cache.groundingCount = groundingCount;
        cache.builtMs = monoNowMs();
        cache.valid = true;

        auto pushRect = [&](ImVec2 a, ImVec2 b, ImU32 color, float thickness, float rounding,
                            bool filled, bool dashed, bool selected) {
            OverlayPrim prim;
            prim.kind = dashed ? OverlayPrim::DashedRect
                               : (filled ? OverlayPrim::FilledRect : OverlayPrim::Rect);
            prim.a = a;
            prim.b = b;
            prim.color = color;
            prim.thickness = thickness;
            prim.rounding = rounding;
            prim.selected = selected;
            cache.prims.push_back(std::move(prim));
        };
        auto pushLabel = [&](ImVec2 pos, ImU32 color, const std::string& text) {
            OverlayPrim prim;
            prim.kind = OverlayPrim::Label;
            prim.a = pos;
            prim.color = color;
            prim.text = text;
            cache.prims.push_back(std::move(prim));
        };
        const bool labelsOn = ui.overlayLabels && z >= 0.55f;
        std::vector<ImVec2> labelRanges;
        labelRanges.reserve(128);
        int labelCount = 0;
        std::vector<OverlayPrim> labels;  // drawn after rects
        int drawn = 0;
        for (const Element& e : snapshot.elements) {
            if (e.bounds.empty()) continue;
            if (e.source == ElementSource::Ocr) continue;
            bool isCv = e.source == ElementSource::Cv;
            if (isCv && !showCv) continue;
            if (!isCv && !showUia) continue;
            auto [a, b] = toScreen(e.bounds);
            if (!visible(a, b)) continue;
            if (b.x - a.x < 2.0f && b.y - a.y < 2.0f) continue;
            const bool selected = e.id == ui.selectedElementId;
            const bool hover = e.id == ui.hoveredElementId;
            ImU32 color = isCv ? sourceColor(ElementSource::Cv) : roleColor(e.role);
            if (isCv) {
                pushRect(a, b, (color & 0x00FFFFFFu) | 0xB0000000u, 1.0f, 2.0f, false, true,
                         selected);
            } else {
                pushRect(a, b, (color & 0x00FFFFFFu) | 0xCC000000u, selected ? 3.0f : 1.4f,
                         2.0f, false, false, selected);
            }
            if (selected) {
                pushRect(a, b, (color & 0x00FFFFFFu) | 0x33000000u, 1.0f, 2.0f, true, false,
                         true);
                pushRect(ImVec2(a.x - 2, a.y - 2), ImVec2(b.x + 2, b.y + 2),
                         IM_COL32(255, 255, 255, 235), 2.0f, 2.0f, false, false, true);
            } else if (hover) {
                pushRect(a, b, (color & 0x00FFFFFFu) | 0x22000000u, 1.0f, 2.0f, true, false,
                         false);
            }
            if (labelsOn || selected || hover) {
                ImVec2 labelPos(a.x + 2.0f, a.y - ImGui::GetFontSize() * 0.82f - 4.0f);
                if (labelPos.y < origin.y + 2.0f) labelPos.y = a.y + 2.0f;
                bool allow = selected || hover;
                if (!allow && labelsOn && labelCount < 160) {
                    allow = true;
                    for (const ImVec2& range : labelRanges) {
                        if (labelPos.y >= range.x - 1.0f && labelPos.y <= range.y) {
                            allow = false;
                            break;
                        }
                    }
                }
                if (allow) {
                    char label[192];
                    if (e.text.empty())
                        snprintf(label, sizeof(label), "#%d %s", e.id, roleName(e.role));
                    else
                        snprintf(label, sizeof(label), "#%d %s %s", e.id, roleName(e.role),
                                 truncateUtf8(e.text, 36).c_str());
                    OverlayPrim prim;
                    prim.kind = OverlayPrim::Label;
                    prim.a = labelPos;
                    prim.color = color;
                    prim.text = label;
                    labels.push_back(std::move(prim));
                    labelRanges.push_back(ImVec2(labelPos.y,
                                                 labelPos.y + ImGui::GetFontSize() * 0.82f + 2.0f));
                    ++labelCount;
                }
            }
            if (++drawn > 3000) break;
        }
        if (showOcr) {
            for (int i = 0; i < (int)snapshot.ocrLines.size(); ++i) {
                const OcrLine& line = snapshot.ocrLines[(size_t)i];
                if (line.bounds.empty()) continue;
                auto [a, b] = toScreen(line.bounds);
                if (!visible(a, b)) continue;
                ImU32 color = sourceColor(ElementSource::Ocr);
                const bool selected = i == ui.selectedOcrLine;
                pushRect(a, b, (color & 0x00FFFFFFu) | 0xB0000000u, selected ? 2.5f : 1.0f, 1.0f,
                         false, false, selected);
                if (selected)
                    pushRect(a, b, (color & 0x00FFFFFFu) | 0x30000000u, 1.0f, 1.0f, true, false,
                             true);
                if (selected || i == ui.hoveredOcrLine) {
                    OverlayPrim prim;
                    prim.kind = OverlayPrim::Label;
                    prim.a = ImVec2(a.x + 2.0f, b.y + 1.0f);
                    prim.color = color;
                    prim.text = truncateUtf8(line.text, 40);
                    labels.push_back(std::move(prim));
                }
            }
        }
        if (ui.overlayGrounding && !groundResult_.candidates.empty()) {
            int rank = 1;
            for (const Candidate& c : groundResult_.candidates) {
                if (c.element.bounds.empty()) continue;
                auto [a, b] = toScreen(c.element.bounds);
                if (!visible(a, b)) continue;
                ImU32 red = IM_COL32(255, 66, 66, 255);
                pushRect(ImVec2(a.x - 1, a.y - 1), ImVec2(b.x + 1, b.y + 1), red, 2.2f, 2.0f,
                         false, false, false);
                char label[96];
                snprintf(label, sizeof(label), "G%d  %.2f", rank, c.score);
                OverlayPrim prim;
                prim.kind = OverlayPrim::Label;
                prim.a = ImVec2(a.x + 2.0f, b.y + 2.0f);
                prim.color = red;
                prim.text = label;
                labels.push_back(std::move(prim));
                ++rank;
            }
        }
        for (OverlayPrim& label : labels) cache.prims.push_back(std::move(label));
    }
    drawPrims(dl);
    studioDrawAgentPointer(dl, imgTopLeft, z,
                           PointI(snapshot.screenOrigin.x, snapshot.screenOrigin.y), fw, fh);

    // ---- dynamic bits (cheap): cursor crosshair + focus pulse ----
    if (ui.showCrosshair && snapshot.cursorVisible) {
        PointI imageCursor(snapshot.cursor.x - snapshot.screenOrigin.x,
                           snapshot.cursor.y - snapshot.screenOrigin.y);
        if (imageCursor.x >= 0 && imageCursor.y >= 0 && imageCursor.x < fw && imageCursor.y < fh) {
            ImVec2 c(imgTopLeft.x + imageCursor.x * z, imgTopLeft.y + imageCursor.y * z);
            // two-pass stroke: a dark halo keeps the crosshair readable on any
            // desktop wallpaper, the thin white core stays unobtrusive.
            const ImU32 halo = IM_COL32(0, 0, 0, 70);
            const ImU32 ink = IM_COL32(255, 255, 255, 205);
            dl->AddLine(ImVec2(c.x, origin.y), ImVec2(c.x, origin.y + avail.y), halo, 3.0f);
            dl->AddLine(ImVec2(c.x, origin.y), ImVec2(c.x, origin.y + avail.y), ink, 1.0f);
            dl->AddLine(ImVec2(origin.x, c.y), ImVec2(origin.x + avail.x, c.y), halo, 3.0f);
            dl->AddLine(ImVec2(origin.x, c.y), ImVec2(origin.x + avail.x, c.y), ink, 1.0f);
            dl->AddCircle(c, 11.0f, halo, 20, 3.0f);
            dl->AddCircle(c, 11.0f, theme::withAlpha(theme::kFocus, 230), 20, 1.5f);
            char label[64];
            snprintf(label, sizeof(label), "%d,%d", snapshot.cursor.x, snapshot.cursor.y);
            drawLabel(dl, ImVec2(c.x + 14.0f, c.y + 11.0f), IM_COL32(255, 255, 255, 235), label);
        }
    }
    if (uiTimeMs() < ui.flashUntilMs) {
        const Element* e = snapshot.element(ui.selectedElementId);
        if (e) {
            auto [a, b] = toScreen(e->bounds);
            float alpha = 0.5f + 0.5f * sinf((float)uiTimeMs() * 0.012f);
            dl->AddRect(ImVec2(a.x - 4, a.y - 4), ImVec2(b.x + 4, b.y + 4),
                        theme::withAlpha(theme::kWarn, (int)(90 + 150 * alpha)),
                        theme::kRadiusSm, 0, 2.5f);
        }
    }

    // ---- HUD: zoom / sizes / snapshot freshness (makes "2fps" explainable) ----
    {
        const double ageMs = backend->lastSnapAtMs > 0 ? monoNowMs() - backend->lastSnapAtMs : -1;
        drawCanvasHud(dl, origin, avail, z, fw, fh, snapshot.elements.size(),
                      snapshot.ocrLines.size(), ageMs, backend->lastTotalMs);
    }

    // ---- tooltips ----
    if (hovered && hitElement) {
        ImGui::SetNextWindowSizeConstraints(ImVec2(300.0f, 0.0f), ImVec2(460.0f, FLT_MAX));
        ImGui::BeginTooltip();
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                            ImVec2(theme::kSpace3, theme::kSpace2 + 2.0f));
        theme::textColored(roleColor(hitElement->role), "#%d  %s", hitElement->id,
                           roleName(hitElement->role));
        ImGui::SameLine();
        theme::pill(elementSourceName(hitElement->source),
                    sourceColor(hitElement->source));
        if (!hitElement->text.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImGui::ColorConvertU32ToFloat4(theme::kText));
            ImGui::TextWrapped("%s", hitElement->text.c_str());
            ImGui::PopStyleColor();
        }
        if (!hitElement->value.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text,
                                  ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
            ImGui::TextWrapped("value: %s", hitElement->value.c_str());
            ImGui::PopStyleColor();
        }
        theme::separatorY(2.0f);
        ImGui::PushFont(theme::fonts().mono);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::Text("bounds  %s", formatRect(hitElement->bounds).c_str());
        ImGui::Text("screen  %s", formatRect(hitElement->screenBounds).c_str());
        ImGui::Text("caps    %s", capsString(hitElement->caps).c_str());
        if (hitElement->score > 0.0f) ImGui::Text("score   %.3f", hitElement->score);
        if (hitElement->sourceConfidence < 1.0f)
            ImGui::Text("conf    %.2f", hitElement->sourceConfidence);
        if (!hitElement->automationId.empty())
            ImGui::Text("autoId  %s", hitElement->automationId.c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
        theme::hintText("点击选中；详情与操作显示在右侧 Inspector。");
        ImGui::PopStyleVar();
        ImGui::EndTooltip();
    } else if (hovered && hitOcr >= 0 && hitOcr < (int)snapshot.ocrLines.size()) {
        const OcrLine& line = snapshot.ocrLines[(size_t)hitOcr];
        ImGui::SetNextWindowSizeConstraints(ImVec2(280.0f, 0.0f), ImVec2(440.0f, FLT_MAX));
        ImGui::BeginTooltip();
        theme::textColored(sourceColor(ElementSource::Ocr), "OCR line #%d", hitOcr);
        ImGui::SameLine();
        theme::pill((std::to_string((int)(line.confidence * 100.0f)) + "%").c_str(),
                    line.confidence >= 0.8f ? theme::kSuccess : theme::kWarn);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kText));
        ImGui::TextWrapped("%s", line.text.c_str());
        ImGui::PopStyleColor();
        ImGui::PushFont(theme::fonts().mono);
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::Text("bounds  %s   words %d", formatRect(line.bounds).c_str(),
                    (int)line.words.size());
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::EndTooltip();
    }
    if (backend) backend->lastLiveDrawMs = monoNowMs() - startMs;
}

}  // namespace pc
