// paperclip/tests/probes/probe_cv2.cpp
// Runnable evidence for vision-cv-b (structural detection / matching / diff).
//
// The probe renders a synthetic Windows-like UI with GDI (CreateDIBSection +
// DrawTextW) into an offscreen DIB -- it never touches the real desktop, never
// injects input -- saves it to UserData/probe_cv2/ui.png, then validates every
// cv:: function this module owns against known ground truth and measures 1080p
// timings.

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "paperclip/net/png.h"
#include "paperclip/vision/cv.h"
#include "paperclip/vision/image.h"

#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

using pc::Image;
using pc::PixelFormat;
using pc::PointI;
using pc::RectI;
using pc::cv::DiffResult;
using pc::cv::RectCandidate;
using pc::cv::TemplateMatch;
using pc::cv::TextLine;

// ---------------------------------------------------------------- test book
static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, ...)                         \
    do {                                         \
        if (cond) {                              \
            ++g_pass;                            \
            std::printf("  [PASS] " __VA_ARGS__); \
            std::printf("\n");                   \
        } else {                                 \
            ++g_fail;                            \
            std::printf("  [FAIL] " __VA_ARGS__); \
            std::printf("\n");                   \
        }                                        \
    } while (0)

static void section(const char* title) {
    std::printf("\n---- %s ----\n", title);
}

// ---------------------------------------------------------------- timing
static volatile long long g_benchSink = 0;

struct BenchStat {
    double avg = 0;
    double min = 0;
    double max = 0;
};

template <typename F>
static BenchStat benchMs(int iters, F&& fn) {
    fn();   // warmup
    BenchStat st;
    double total = 0;
    double best = 1e18;
    double worst = 0;
    for (int i = 0; i < iters; i++) {
        const auto t0 = std::chrono::steady_clock::now();
        g_benchSink += fn();
        const auto t1 = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        total += ms;
        if (ms < best) best = ms;
        if (ms > worst) worst = ms;
    }
    st.avg = total / (double)iters;
    st.min = best;
    st.max = worst;
    return st;
}

// ---------------------------------------------------------------- paths
static std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr,
                                        nullptr);
    std::string out((size_t)len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], len, nullptr, nullptr);
    return out;
}

static std::string exeDirectory() {
    wchar_t buf[MAX_PATH * 2] = {0};
    GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    std::wstring path(buf);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) path.resize(slash);
    return wideToUtf8(path);
}

static std::string userDataProbeDir() {
    // build-cv-b/bin/probe_cv2.exe -> project root
    std::string dir = exeDirectory();
    std::string root = dir + "\\..\\..";
    wchar_t full[MAX_PATH * 2] = {0};
    if (GetFullPathNameW(std::wstring(root.begin(), root.end()).c_str(),
                         (DWORD)(sizeof(full) / sizeof(full[0])), full, nullptr) > 0) {
        root = wideToUtf8(full);
    }
    std::string out = root + "\\UserData\\probe_cv2";
    CreateDirectoryW(std::wstring(root.begin(), root.end()).c_str(), nullptr);
    CreateDirectoryW(std::wstring(out.begin(), out.end()).c_str(), nullptr);
    return out;
}

// ---------------------------------------------------------------- GDI canvas
struct GdiCanvas {
    HDC mem = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    void* bits = nullptr;
    int w = 0, h = 0;

    bool create(int width, int height) {
        w = width;
        h = height;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;   // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        HDC screen = GetDC(nullptr);
        mem = CreateCompatibleDC(screen);
        bmp = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        ReleaseDC(nullptr, screen);
        if (!mem || !bmp || !bits) return false;
        oldBmp = SelectObject(mem, bmp);
        return true;
    }
    void destroy() {
        if (mem && oldBmp) SelectObject(mem, oldBmp);
        if (bmp) DeleteObject(bmp);
        if (mem) DeleteDC(mem);
        mem = nullptr;
        bmp = nullptr;
        bits = nullptr;
    }
};

static void fillRect(HDC dc, int x, int y, int w, int h, COLORREF c) {
    RECT r{x, y, x + w, y + h};
    HBRUSH br = CreateSolidBrush(c);
    FillRect(dc, &r, br);
    DeleteObject(br);
}

static void strokeRect(HDC dc, int x, int y, int w, int h, COLORREF c, int penWidth = 1) {
    HPEN pen = CreatePen(PS_SOLID, penWidth, c);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, x, y, x + w, y + h);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

static void roundRect(HDC dc, int x, int y, int w, int h, int radius, COLORREF fill,
                      COLORREF border, int penWidth = 1) {
    HBRUSH br = fill == 0xFFFFFFFFu ? (HBRUSH)GetStockObject(NULL_BRUSH) : CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, penWidth, border);
    HGDIOBJ oldBrush = SelectObject(dc, br);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    RoundRect(dc, x, y, x + w, y + h, radius * 2, radius * 2);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    if (br != GetStockObject(NULL_BRUSH)) DeleteObject(br);
    DeleteObject(pen);
}

static HFONT makeFont(int px, bool bold, const wchar_t* face = L"Microsoft YaHei") {
    return CreateFontW(-px, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
}

static void drawTextW(HDC dc, int x, int y, int w, int h, const wchar_t* text, int px, bool bold,
                      COLORREF color, UINT flags = DT_SINGLELINE | DT_VCENTER | DT_LEFT) {
    HFONT font = makeFont(px, bold);
    HGDIOBJ old = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    RECT r{x, y, x + w, y + h};
    DrawTextW(dc, text, -1, &r, flags);
    SelectObject(dc, old);
    DeleteObject(font);
}

// ---------------------------------------------------------------- synthetic UI
struct ExpectedRect {
    const char* name = "";
    RectI box;
};

struct ExpectedText {
    const char* name = "";
    RectI box;   // generous layout rect; hit test uses the detected line centre
};

struct UiScene {
    int w = 1280;
    int h = 800;
    Image image;   // BGRA8, straight from the DIB
    // Ground truth containers.
    RectI windowBox{90, 70, 900, 620};
    RectI titleBar{91, 71, 898, 34};
    RectI input1{120, 130, 420, 34};
    RectI input2{120, 176, 300, 30};
    RectI listPanel{120, 330, 780, 230};
    RectI btnOk{120, 600, 150, 46};
    RectI btnCancel{290, 600, 170, 46};
    RectI btnApply{480, 600, 110, 38};
    std::vector<ExpectedRect> expectedRects;
    std::vector<ExpectedText> expectedTexts;
};

static bool buildUiScene(UiScene& sc) {
    GdiCanvas canvas;
    if (!canvas.create(sc.w, sc.h)) return false;
    HDC dc = canvas.mem;
    const COLORREF desktop = RGB(0x3D, 0x5A, 0x73);
    const COLORREF windowBg = RGB(0xFF, 0xFF, 0xFF);
    const COLORREF contentBg = RGB(0xF7, 0xF7, 0xF9);
    const COLORREF chrome = RGB(0xF3, 0xF3, 0xF3);
    const COLORREF chromeLine = RGB(0xD0, 0xD0, 0xD4);
    const COLORREF border = RGB(0x9A, 0xA0, 0xA6);
    const COLORREF inputBorder = RGB(0xB8, 0xB8, 0xBC);
    const COLORREF dark = RGB(0x20, 0x20, 0x24);
    const COLORREF body = RGB(0x33, 0x33, 0x38);
    const COLORREF muted = RGB(0x8A, 0x8A, 0x90);
    const COLORREF accent = RGB(0x0A, 0x84, 0xFF);
    const COLORREF blueFill = RGB(0x0A, 0x84, 0xFF);

    // Desktop backdrop.
    fillRect(dc, 0, 0, sc.w, sc.h, desktop);

    // Window chrome.
    fillRect(dc, sc.windowBox.x, sc.windowBox.y, sc.windowBox.w, sc.windowBox.h, windowBg);
    strokeRect(dc, sc.windowBox.x, sc.windowBox.y, sc.windowBox.w, sc.windowBox.h, border);
    fillRect(dc, sc.titleBar.x, sc.titleBar.y, sc.titleBar.w, sc.titleBar.h, chrome);
    fillRect(dc, sc.titleBar.x, sc.titleBar.bottom() - 1, sc.titleBar.w, 1, chromeLine);
    drawTextW(dc, sc.titleBar.x + 18, sc.titleBar.y, 420, sc.titleBar.h,
              L"Paperclip Settings \u8bbe\u7f6e", 16, true, dark);

    // Caption buttons (top right of the title bar).
    const int capY = sc.titleBar.y;
    const int capW = 46;
    const int capH = sc.titleBar.h;
    const int capX0 = sc.titleBar.right() - capW * 3;
    for (int i = 0; i < 3; i++) {
        fillRect(dc, capX0 + i * capW, capY, capW, capH, chrome);
    }
    fillRect(dc, capX0 + 2 * capW, capY, capW, capH, RGB(0xE8, 0x11, 0x23));
    // Minimise / maximise glyphs.
    fillRect(dc, capX0 + 17, capY + 17, 12, 2, RGB(0x40, 0x40, 0x44));
    strokeRect(dc, capX0 + capW + 17, capY + 13, 11, 11, RGB(0x40, 0x40, 0x44));
    // Close cross.
    {
        HPEN pen = CreatePen(PS_SOLID, 2, RGB(0xFF, 0xFF, 0xFF));
        HGDIOBJ oldPen = SelectObject(dc, pen);
        const int cx = capX0 + 2 * capW + 17;
        const int cy = capY + 13;
        MoveToEx(dc, cx, cy, nullptr);
        LineTo(dc, cx + 12, cy + 12);
        MoveToEx(dc, cx + 12, cy, nullptr);
        LineTo(dc, cx, cy + 12);
        SelectObject(dc, oldPen);
        DeleteObject(pen);
    }

    // Content area.
    fillRect(dc, sc.titleBar.x, sc.titleBar.bottom(), sc.titleBar.w,
             sc.windowBox.bottom() - sc.titleBar.bottom() - 1, contentBg);

    // Input 1 (search box with placeholder).
    fillRect(dc, sc.input1.x, sc.input1.y, sc.input1.w, sc.input1.h, RGB(0xFF, 0xFF, 0xFF));
    strokeRect(dc, sc.input1.x, sc.input1.y, sc.input1.w, sc.input1.h, inputBorder);
    drawTextW(dc, sc.input1.x + 12, sc.input1.y, sc.input1.w - 20, sc.input1.h,
              L"\u641c\u7d22 Search settings \u641c\u7d22", 14, false, muted);

    // Input 2 (path field).
    fillRect(dc, sc.input2.x, sc.input2.y, sc.input2.w, sc.input2.h, RGB(0xFF, 0xFF, 0xFF));
    strokeRect(dc, sc.input2.x, sc.input2.y, sc.input2.w, sc.input2.h, inputBorder);
    drawTextW(dc, sc.input2.x + 10, sc.input2.y, sc.input2.w - 16, sc.input2.h,
              L"C:\\Users\\Public\\Documents", 13, false, dark);

    // Mixed Chinese / English text block.
    drawTextW(dc, 120, 226, 500, 30, L"Paperclip \u672c\u5730\u89c6\u89c9\u5f15\u64ce", 20, true,
              dark);
    drawTextW(dc, 120, 262, 700, 22,
              L"The quick brown fox jumps over the lazy dog \u654f\u6377\u7684\u68d5\u8272\u72d0\u72f8",
              14, false, body);
    drawTextW(dc, 120, 288, 520, 22,
              L"\u4e2d\u6587\u6d4b\u8bd5\uff1a\u7ed3\u6784\u68c0\u6d4b + \u5339\u914d + \u5dee\u5f02",
              14, false, body);

    // List panel with 4 rows, coloured icons and text.
    fillRect(dc, sc.listPanel.x, sc.listPanel.y, sc.listPanel.w, sc.listPanel.h, windowBg);
    strokeRect(dc, sc.listPanel.x, sc.listPanel.y, sc.listPanel.w, sc.listPanel.h, RGB(0xD5, 0xD5, 0xD9));
    const wchar_t* rowText[4] = {
        L"Project Alpha \u2014 \u6784\u5efa\u6210\u529f",
        L"\u9879\u76ee Beta \u5df2\u5b8c\u6210",
        L"Build: 2026-11-15 14:20",
        L"Delete cache \u6e05\u7a7a\u7f13\u5b58"};
    const COLORREF iconColor[4] = {RGB(0x0A, 0x84, 0xFF), RGB(0x34, 0xA8, 0x53),
                                   RGB(0xFB, 0xBC, 0x05), RGB(0xEA, 0x43, 0x35)};
    for (int i = 0; i < 4; i++) {
        const int ry = sc.listPanel.y + 6 + i * 53;
        if (i % 2 == 1) fillRect(dc, sc.listPanel.x + 1, ry, sc.listPanel.w - 2, 51, RGB(0xF2, 0xF2, 0xF5));
        fillRect(dc, sc.listPanel.x + 14, ry + 13, 24, 24, iconColor[i]);
        drawTextW(dc, sc.listPanel.x + 50, ry, sc.listPanel.w - 60, 50, rowText[i], 14, false, body);
        if (i > 0) fillRect(dc, sc.listPanel.x + 1, ry - 1, sc.listPanel.w - 2, 1, RGB(0xEC, 0xEC, 0xEF));
    }

    // Buttons: rounded primary, rounded secondary, square small.
    roundRect(dc, sc.btnOk.x, sc.btnOk.y, sc.btnOk.w, sc.btnOk.h, 10, blueFill, blueFill);
    drawTextW(dc, sc.btnOk.x, sc.btnOk.y, sc.btnOk.w, sc.btnOk.h, L"OK \u786e\u5b9a", 16, true,
              RGB(0xFF, 0xFF, 0xFF), DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    roundRect(dc, sc.btnCancel.x, sc.btnCancel.y, sc.btnCancel.w, sc.btnCancel.h, 10,
              RGB(0xED, 0xED, 0xF0), RGB(0xC9, 0xC9, 0xCE));
    drawTextW(dc, sc.btnCancel.x, sc.btnCancel.y, sc.btnCancel.w, sc.btnCancel.h,
              L"Cancel \u53d6\u6d88", 16, false, RGB(0x30, 0x30, 0x34),
              DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    fillRect(dc, sc.btnApply.x, sc.btnApply.y, sc.btnApply.w, sc.btnApply.h, RGB(0xF5, 0xF5, 0xF7));
    strokeRect(dc, sc.btnApply.x, sc.btnApply.y, sc.btnApply.w, sc.btnApply.h, RGB(0xB0, 0xB0, 0xB6));
    drawTextW(dc, sc.btnApply.x, sc.btnApply.y, sc.btnApply.w, sc.btnApply.h, L"Apply", 14, false,
              RGB(0x30, 0x30, 0x34), DT_SINGLELINE | DT_VCENTER | DT_CENTER);

    // Status bar.
    const int statusY = sc.windowBox.bottom() - 30;
    fillRect(dc, sc.titleBar.x, statusY, sc.titleBar.w, 30, chrome);
    fillRect(dc, sc.titleBar.x, statusY, sc.titleBar.w, 1, chromeLine);
    drawTextW(dc, sc.titleBar.x + 12, statusY, 400, 29, L"Ready \u00b7 \u5c31\u7eea", 12, false,
              RGB(0x55, 0x55, 0x5A));

    GdiFlush();
    sc.image = Image::fromBgra(sc.w, sc.h, (const uint8_t*)canvas.bits, sc.w * 4);
    canvas.destroy();
    if (sc.image.empty()) return false;
    // GDI DIB sections leave the alpha byte at 0; make the synthetic frame
    // opaque so alpha-aware code (dominantColor) sees a realistic capture.
    for (int y = 0; y < sc.image.height(); y++) {
        uint8_t* row = sc.image.row(y);
        for (int x = 0; x < sc.image.width(); x++) row[(size_t)x * 4 + 3] = 255;
    }

    sc.expectedRects = {
        {"window", sc.windowBox},
        {"titlebar", sc.titleBar},
        {"input1", sc.input1},
        {"input2", sc.input2},
        {"listPanel", sc.listPanel},
        {"btnOk", sc.btnOk},
        {"btnCancel", sc.btnCancel},
        {"btnApply", sc.btnApply},
    };
    sc.expectedTexts = {
        {"title-text", RectI(108, 76, 300, 24)},
        {"heading", RectI(120, 226, 420, 26)},
        {"en-sentence", RectI(120, 262, 620, 20)},
        {"cjk-sentence", RectI(120, 288, 420, 20)},
        {"list-row1", RectI(170, 336, 420, 24)},
        {"list-row2", RectI(170, 389, 300, 24)},
    };
    return true;
}

// ---------------------------------------------------------------- real desktop
// Read-only GDI grab of the desktop (no input injection) for realism/budget
// checks on a real screenshot full of text, gradients and photos.
static Image grabDesktopGdi() {
    Image out;
    HDC screen = GetDC(nullptr);
    if (!screen) return out;
    const int w = GetDeviceCaps(screen, HORZRES);
    const int h = GetDeviceCaps(screen, VERTRES);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = (mem && w > 0 && h > 0) ? CreateCompatibleBitmap(screen, w, h) : nullptr;
    if (mem && bmp) {
        HGDIOBJ old = SelectObject(mem, bmp);
        BitBlt(mem, 0, 0, w, h, screen, 0, 0, SRCCOPY);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;   // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        Image img = Image::create(w, h, PixelFormat::BGRA8);
        if (!img.empty() &&
            GetDIBits(mem, bmp, 0, (UINT)h, img.pixels(), &bmi, DIB_RGB_COLORS) > 0) {
            for (int y = 0; y < img.height(); y++) {
                uint8_t* row = img.row(y);
                for (int x = 0; x < img.width(); x++) {
                    row[(size_t)x * 4 + 0] = row[(size_t)x * 4 + 0];   // keep BGR
                    row[(size_t)x * 4 + 3] = 255;
                }
            }
            out = img;
        }
        SelectObject(mem, old);
        DeleteObject(bmp);
    }
    if (mem) DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return out;
}

// ---------------------------------------------------------------- annotation
static void drawRectOnImage(Image& img, const RectI& r, uint32_t argb, int thick = 2) {
    const int x0 = std::max(0, r.x), y0 = std::max(0, r.y);
    const int x1 = std::min(img.width() - 1, r.right() - 1);
    const int y1 = std::min(img.height() - 1, r.bottom() - 1);
    if (x1 < x0 || y1 < y0) return;
    for (int t = 0; t < thick; t++) {
        for (int x = x0; x <= x1; x++) {
            img.setPixel(x, y0 + t, argb);
            img.setPixel(x, y1 - t, argb);
        }
        for (int y = y0; y <= y1; y++) {
            img.setPixel(x0 + t, y, argb);
            img.setPixel(x1 - t, y, argb);
        }
    }
}

// ---------------------------------------------------------------- matching helpers
static double bestIouAgainst(const std::vector<RectI>& boxes, const RectI& target,
                             RectI* bestBox = nullptr) {
    double best = 0.0;
    for (const RectI& b : boxes) {
        const double iou = pc::rectIoU(b, target);
        if (iou > best) {
            best = iou;
            if (bestBox) *bestBox = b;
        }
    }
    return best;
}

static bool centreInside(const RectI& box, const RectI& target, int margin) {
    const PointI c = box.center();
    const RectI t = target.expanded(margin);
    return c.x >= t.x && c.x < t.right() && c.y >= t.y && c.y < t.bottom();
}

// ---------------------------------------------------------------- multi-scale helpers
// 64x64 纹理模板：噪声底 + 棋盘块 + 白块 + 黑竖条，保证各尺度下都有强 NCC 特征。
static Image makeTextureTemplate(int w, int h, uint32_t seed) {
    Image img = Image::create(w, h, PixelFormat::GRAY8);
    if (img.empty()) return img;
    for (int y = 0; y < h; y++) {
        uint8_t* row = img.row(y);
        for (int x = 0; x < w; x++) {
            seed = seed * 1664525u + 1013904223u;
            int v = 60 + (int)((seed >> 24) & 0x3F);
            if (((x / 8) + (y / 8)) & 1) v += 55;
            if (x >= w / 4 && x < w / 2 && y >= h / 4 && y < h / 2) v = 225;
            if (x >= w * 3 / 4 - 4 && x < w * 3 / 4 + 4) v = 20;
            row[x] = (uint8_t)std::min(255, std::max(0, v));
        }
    }
    return img;
}

// 1080p 确定性噪声背景（局部方差足够大，NCC 能区分目标）。
static Image makeNoiseFrame1080p(uint32_t seed) {
    Image img = Image::create(1920, 1080, PixelFormat::GRAY8);
    if (img.empty()) return img;
    for (int y = 0; y < img.height(); y++) {
        uint8_t* row = img.row(y);
        for (int x = 0; x < img.width(); x++) {
            seed = seed * 1664525u + 1013904223u;
            int v = 25 + (int)((seed >> 25) & 0x3F) + (x * 24) / 1920 + (y * 12) / 1080;
            row[x] = (uint8_t)std::min(255, v);
        }
    }
    return img;
}

static void pasteImage(Image& dst, const Image& src, int x, int y) {
    for (int yy = 0; yy < src.height(); yy++) {
        const int dy = y + yy;
        if (dy < 0 || dy >= dst.height()) continue;
        const uint8_t* s = src.row(yy);
        uint8_t* d = dst.row(dy);
        for (int xx = 0; xx < src.width(); xx++) {
            const int dx = x + xx;
            if (dx >= 0 && dx < dst.width()) d[dx] = s[xx];
        }
    }
}

// 在多尺度结果里找"尺寸对得上、中心最近"的匹配。
static bool findMultiScaleHit(const std::vector<TemplateMatch>& ms, const RectI& expected,
                              int sizeTol, int posTol, TemplateMatch* best) {
    bool found = false;
    int bestDist = 1 << 30;
    for (const TemplateMatch& m : ms) {
        if (std::abs(m.box.w - expected.w) > sizeTol) continue;
        if (std::abs(m.box.h - expected.h) > sizeTol) continue;
        const int dx = m.box.center().x - expected.center().x;
        const int dy = m.box.center().y - expected.center().y;
        const int dist = std::abs(dx) + std::abs(dy);
        if (dist > posTol) continue;
        if (!found || dist < bestDist) {
            found = true;
            bestDist = dist;
            if (best) *best = m;
        }
    }
    return found;
}

int main() {
    SetConsoleOutputCP(CP_UTF8);
    std::printf("=== Paperclip probe_cv2 (vision-cv-b: detect / match / diff) ===\n");
    std::printf("build: %s %s\n", __DATE__, __TIME__);

    // ------------------------------------------------------------- scene
    UiScene scene;
    const std::string outDir = userDataProbeDir();
    const std::string uiPath = outDir + "\\ui.png";
    if (!buildUiScene(scene)) {
        std::printf("FATAL: could not render the GDI test UI\n");
        return 1;
    }
    const bool saved = pc::savePng(uiPath, scene.image.pixels(), scene.image.width(),
                                   scene.image.height(), pc::PngColorFormat::BGRA8,
                                   scene.image.stride());
    std::printf("\n[GDI] synthetic UI: %dx%d  saved=%s\n      %s\n",
                scene.image.width(), scene.image.height(), saved ? "yes" : "NO", uiPath.c_str());

    const Image gray = scene.image.toGray();

    // ------------------------------------------------------------- detectRectangles
    section("detectRectangles (buttons / inputs / panels / window)");
    const auto rects = pc::cv::detectRectangles(gray, RectI(), 8, 2000);
    std::printf("  detections: %d\n", (int)rects.size());
    for (size_t i = 0; i < rects.size() && i < 24; i++) {
        const RectCandidate& c = rects[i];
        std::printf("   #%-2d %-18s score=%.3f strength=%3d filled=%d rounded=%d\n", (int)i,
                    c.box.toString().c_str(), (double)c.score, c.borderStrength, (int)c.filled,
                    (int)c.rounded);
    }
    {
        std::vector<RectI> boxes;
        boxes.reserve(rects.size());
        for (const RectCandidate& c : rects) boxes.push_back(c.box);
        int hits = 0;
        for (const ExpectedRect& e : scene.expectedRects) {
            RectI best;
            const double iou = bestIouAgainst(boxes, e.box, &best);
            const bool hit = iou >= 0.5;
            if (hit) ++hits;
            std::printf("  %-10s expected=%-18s bestIoU=%.3f %s\n", e.name,
                        e.box.toString().c_str(), iou, hit ? "HIT" : "MISS");
        }
        const double rate = 100.0 * (double)hits / (double)scene.expectedRects.size();
        std::printf("  rectangle hit rate: %d/%d = %.1f%% (target >= 80%%)\n", hits,
                    (int)scene.expectedRects.size(), rate);
        CHECK(rate >= 80.0, "detectRectangles hit rate >= 80%% (actual %.1f%%)", rate);
    }

    // ------------------------------------------------------------- detectTextLines
    section("detectTextLines (SWT: Chinese + English)");
    const auto lines = pc::cv::detectTextLines(gray, RectI(), 8, 80);
    std::printf("  lines: %d\n", (int)lines.size());
    for (size_t i = 0; i < lines.size() && i < 16; i++) {
        const TextLine& l = lines[i];
        std::printf("   #%-2d %-18s conf=%.2f estH=%2d words=%d bold=%d\n", (int)i,
                    l.box.toString().c_str(), (double)l.confidence, l.estHeight, l.wordCount,
                    (int)l.bold);
    }
    {
        int hits = 0;
        for (const ExpectedText& e : scene.expectedTexts) {
            bool hit = false;
            double bestIou = 0.0;
            for (const TextLine& l : lines) {
                const double iou = pc::rectIoU(l.box, e.box);
                bestIou = std::max(bestIou, iou);
                if (iou >= 0.3 || centreInside(l.box, e.box, 4)) {
                    hit = true;
                    break;
                }
            }
            if (hit) ++hits;
            std::printf("  %-12s expected=%-18s bestIoU=%.3f %s\n", e.name,
                        e.box.toString().c_str(), bestIou, hit ? "HIT" : "MISS");
        }
        std::printf("  text line hits: %d/%d (target >= 2 detected)\n", hits,
                    (int)scene.expectedTexts.size());
        CHECK((int)lines.size() >= 2, "detectTextLines found >= 2 lines (actual %d)",
              (int)lines.size());
        CHECK(hits >= 2, "detectTextLines matched >= 2 ground-truth text lines (actual %d)", hits);
    }

    // ------------------------------------------------------------- matchTemplate
    section("matchTemplate (button template back into the screenshot)");
    {
        const Image needle = scene.image.crop(scene.btnOk.expanded(2).intersect(scene.image.bounds()));
        const auto matches = pc::cv::matchTemplate(scene.image, needle, 0.75, 4);
        std::printf("  needle: %s  matches: %d\n", needle.bounds().toString().c_str(),
                    (int)matches.size());
        for (size_t i = 0; i < matches.size() && i < 4; i++) {
            std::printf("   match #%d box=%-18s score=%.4f\n", (int)i,
                        matches[i].box.toString().c_str(), (double)matches[i].score);
        }
        const RectI expected =
            scene.btnOk.expanded(2).intersect(scene.image.bounds());   // needle origin
        bool ok = false;
        if (!matches.empty()) {
            const TemplateMatch& m = matches[0];
            const int dx = std::abs(m.box.x - expected.x);
            const int dy = std::abs(m.box.y - expected.y);
            ok = m.score > 0.90 && dx <= 2 && dy <= 2;
            std::printf("  best: score=%.4f offset=(%d,%d)  expected top-left=%s\n",
                        (double)m.score, dx, dy, expected.toString().c_str());
        }
        CHECK(ok, "matchTemplate best score > 0.90 and position within 2px");

        // --- debug: isolate NCC correctness -------------------------------
        {
            const auto self = pc::cv::matchTemplate(needle, needle, 0.5, 2);
            if (!self.empty())
                std::printf("  [dbg] self-match: %s score=%.4f\n", self[0].box.toString().c_str(),
                            (double)self[0].score);
            else
                std::printf("  [dbg] self-match: none\n");
            const RectI narrow(116, 596, 158, 54);
            const auto roiMatch = pc::cv::matchTemplate(scene.image, needle, 0.0, 3, narrow);
            for (const auto& m : roiMatch) {
                std::printf("  [dbg] roi(%s): box=%s score=%.4f\n", narrow.toString().c_str(),
                            m.box.toString().c_str(), (double)m.score);
            }
            // Single-position ROI: must equal the manually computed NCC.
            const auto one = pc::cv::matchTemplate(scene.image, needle, -1.0, 1,
                                                   RectI(118, 598, 154, 50));
            if (!one.empty())
                std::printf("  [dbg] single-pos score=%.4f box=%s\n", (double)one[0].score,
                            one[0].box.toString().c_str());
            {
                Image win = scene.image.crop(RectI(118, 598, 154, 50)).toGray();
                Image nimg = needle.toGray();
                double sA = 0, sB = 0, sA2 = 0, sB2 = 0, sAB = 0;
                const double cnt = (double)(win.width() * win.height());
                for (int yy = 0; yy < win.height(); yy++) {
                    for (int xx = 0; xx < win.width(); xx++) {
                        const double a = win.row(yy)[xx], b = nimg.row(yy)[xx];
                        sA += a; sB += b; sA2 += a * a; sB2 += b * b; sAB += a * b;
                    }
                }
                const double cov = sAB - cnt * (sA / cnt) * (sB / cnt);
                const double va = sA2 - sA * sA / cnt;
                const double vb = sB2 - sB * sB / cnt;
                std::printf("  [dbg] manual NCC=%.4f (va=%.0f vb=%.0f)\n", cov / std::sqrt(va * vb), va, vb);
            }
        }

        // Second check: a 48x40 textured template (title text) must be found too.
        const RectI tplRect(96, 74, 300, 28);
        const Image tpl = scene.image.crop(tplRect);
        const auto m2 = pc::cv::matchTemplate(scene.image, tpl, 0.85, 3);
        bool ok2 = !m2.empty() && m2[0].score > 0.9 &&
                   std::abs(m2[0].box.x - tplRect.x) <= 2 && std::abs(m2[0].box.y - tplRect.y) <= 2;
        if (!m2.empty()) {
            std::printf("  title-text template: best=%s score=%.4f\n", m2[0].box.toString().c_str(),
                        (double)m2[0].score);
        }
        CHECK(ok2, "matchTemplate finds a textured text template");
    }

    // ------------------------------------------------------------- matchTemplateMultiScale
    section("matchTemplateMultiScale (0.75x / 1.0x / 1.25x, 1080p)");
    {
        const Image needle = makeTextureTemplate(64, 64, 0xC0FFEEu);
        struct MSCase {
            double scale;
            int x, y;
        };
        const MSCase cases[3] = {{0.75, 600, 320}, {1.0, 900, 500}, {1.25, 1150, 260}};
        int hits = 0;
        for (const MSCase& c : cases) {
            Image canvas = makeNoiseFrame1080p(9001u);
            const int sw = (int)std::lround(64.0 * c.scale);
            const int sh = (int)std::lround(64.0 * c.scale);
            pasteImage(canvas, needle.scaledTo(sw, sh), c.x, c.y);
            const RectI expected(c.x, c.y, sw, sh);
            const auto ms = pc::cv::matchTemplateMultiScale(canvas, needle, 0.60, 4);
            TemplateMatch best;
            const bool ok = findMultiScaleHit(ms, expected, 6, 12, &best) && best.score >= 0.60;
            if (ok) ++hits;
            std::printf("  scale %.2fx expected=%-18s got=%-18s score=%.3f %s (matches=%d)\n",
                        c.scale, expected.toString().c_str(),
                        ok ? best.box.toString().c_str() : "-", ok ? (double)best.score : 0.0,
                        ok ? "HIT" : "MISS", (int)ms.size());
            if (!ok) {
                for (size_t mi = 0; mi < ms.size() && mi < 4; mi++) {
                    std::printf("    [dbg] match#%d box=%-18s score=%.3f\n", (int)mi,
                                ms[mi].box.toString().c_str(), (double)ms[mi].score);
                }
            }
            CHECK(ok, "multiScale detects %.2fx target, box error <= 6px", c.scale);
        }
        CHECK(hits == 3, "multiScale detects all 3 single-scale targets (%d/3)", hits);

        // 同一画面同时贴 0.75x / 1.0x / 1.25x 三个目标 → 三个都要检出
        {
            Image canvas = makeNoiseFrame1080p(4242u);
            struct MSExpect {
                double scale;
                int x, y;
            };
            const MSExpect exp3[3] = {{0.75, 240, 200}, {1.0, 820, 460}, {1.25, 1380, 700}};
            std::vector<RectI> expectedBoxes;
            for (const MSExpect& e : exp3) {
                const int sw = (int)std::lround(64.0 * e.scale);
                const int sh = (int)std::lround(64.0 * e.scale);
                pasteImage(canvas, needle.scaledTo(sw, sh), e.x, e.y);
                expectedBoxes.push_back(RectI(e.x, e.y, sw, sh));
            }
            const auto ms = pc::cv::matchTemplateMultiScale(canvas, needle, 0.60, 8);
            int found = 0;
            for (const RectI& eb : expectedBoxes) {
                TemplateMatch best;
                const bool ok = findMultiScaleHit(ms, eb, 6, 12, &best) && best.score >= 0.60;
                if (ok) ++found;
                std::printf("  mixed expected=%-18s %s score=%.3f\n", eb.toString().c_str(),
                            ok ? "HIT" : "MISS", ok ? (double)best.score : 0.0);
                if (!ok) {
                    for (size_t mi = 0; mi < ms.size() && mi < 4; mi++) {
                        std::printf("    [dbg] match#%d box=%-18s score=%.3f\n", (int)mi,
                                    ms[mi].box.toString().c_str(), (double)ms[mi].score);
                    }
                }
            }
            CHECK(found == 3,
                  "multiScale detects 3 mixed-scale targets in one 1080p frame (%d/3)", found);
        }

        // 三种尺度总耗时（1080p，单目标画面）
        {
            Image canvas = makeNoiseFrame1080p(777u);
            pasteImage(canvas, needle.scaledTo(80, 80), 700, 400);
            const BenchStat ms = benchMs(8, [&]() {
                const auto m = pc::cv::matchTemplateMultiScale(canvas, needle, 0.60, 4);
                return (long long)m.size();
            });
            std::printf(
                "  multiScale 1080p: avg %.2f ms  min %.2f ms  max %.2f ms  (budget avg<=40, "
                "max<=80)\n",
                ms.avg, ms.min, ms.max);
            CHECK(ms.avg <= 40.0,
                  "matchTemplateMultiScale 3 scales 1080p avg <= 40 ms (actual %.2f)", ms.avg);
            CHECK(ms.max <= 80.0,
                  "matchTemplateMultiScale 3 scales 1080p max <= 80 ms (actual %.2f)", ms.max);
        }
    }

    // ------------------------------------------------------------- perceptualHash
    section("perceptualHash / regionHash / hammingSimilarity");
    {
        const uint64_t h1 = pc::cv::regionHash(scene.image, scene.btnOk);
        const uint64_t h2 = pc::cv::regionHash(scene.image, scene.btnOk);
        const uint64_t hp1 = pc::cv::perceptualHash(scene.image);
        const uint64_t hp2 = pc::cv::perceptualHash(scene.image);
        std::printf("  regionHash(btnOk)   = %016llx (twice equal=%d)\n",
                    (unsigned long long)h1, (int)(h1 == h2));
        std::printf("  perceptualHash(img) = %016llx (twice equal=%d)\n",
                    (unsigned long long)hp1, (int)(hp1 == hp2));
        CHECK(h1 == h2 && hp1 == hp2, "same region hashes identically twice");
        // Deterministic noise: +-10 luma per channel (LCG, no wall clock).
        Image noisy = scene.image.clone();
        uint32_t rng = 0x12345678u;
        for (int y = 0; y < noisy.height(); y++) {
            uint8_t* row = noisy.row(y);
            for (int x = 0; x < noisy.width(); x++) {
                uint8_t* p = row + (size_t)x * 4;
                for (int c = 0; c < 3; c++) {
                    rng = rng * 1664525u + 1013904223u;
                    const int d = (int)(rng >> 28) - 8;   // -8..+7
                    int v = (int)p[c] + d;
                    p[c] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
                }
            }
        }
        const uint64_t h3 = pc::cv::regionHash(noisy, scene.btnOk);
        const double sim = pc::cv::hammingSimilarity(h1, h3);
        std::printf("  noisy regionHash = %016llx  hammingSimilarity=%.4f (target > 0.85)\n",
                    (unsigned long long)h3, sim);
        CHECK(sim > 0.85, "hammingSimilarity stays > 0.85 after noise (actual %.4f)", sim);
    }

    // ------------------------------------------------------------- frameDiff
    section("frameDiff / changedRatio (change one button)");
    {
        Image before = scene.image.clone();
        Image after = scene.image.clone();
        // Repaint the Apply button green (a realistic "state changed" edit).
        for (int y = scene.btnApply.y + 1; y < scene.btnApply.bottom() - 1; y++) {
            uint8_t* row = after.row(y);
            for (int x = scene.btnApply.x + 1; x < scene.btnApply.right() - 1; x++) {
                uint8_t* p = row + (size_t)x * 4;
                p[0] = 0x50;   // B
                p[1] = 0xB0;   // G
                p[2] = 0x20;   // R
            }
        }
        const DiffResult diff = pc::cv::frameDiff(before, after, 24);
        std::printf("  bbox=%s changedRatio=%.6f regions=%d significant=%d\n",
                    diff.bbox.toString().c_str(), diff.changedRatio, (int)diff.regions.size(),
                    (int)diff.significant());
        for (size_t i = 0; i < diff.regions.size() && i < 6; i++) {
            std::printf("   region #%d %s\n", (int)i, diff.regions[i].toString().c_str());
        }
        const double bboxIou = pc::rectIoU(diff.bbox, scene.btnApply);
        std::printf("  bbox vs changed button IoU=%.3f (target >= 0.80)\n", bboxIou);
        CHECK(bboxIou >= 0.80, "frameDiff bbox covers the changed button (IoU=%.3f)", bboxIou);
        CHECK(diff.regions.size() >= 1, "frameDiff clusters >= 1 change region");
        CHECK(diff.significant(), "frameDiff result is significant() with default thresholds");

        const double inside =
            pc::cv::changedRatio(before, after, scene.btnApply.expanded(-3), 24);
        const double outside =
            pc::cv::changedRatio(before, after, RectI(700, 700, 180, 80), 24);
        std::printf("  changedRatio inside button=%.4f  outside=%.4f\n", inside, outside);
        CHECK(inside > 0.95, "changedRatio inside the changed area is ~1 (actual %.3f)", inside);
        CHECK(outside == 0.0, "changedRatio outside the changed area is 0 (actual %.3f)", outside);
    }

    // ------------------------------------------------------------- other primitives
    section("dominantColor / isFlatRegion / saliencyMap / areaDownscale / cleanBinary");
    {
        const uint32_t dom = pc::cv::dominantColor(scene.image, scene.btnOk);
        std::printf("  dominantColor(btnOk) = 0x%08X (expect 0xFF0A84FF)\n", dom);
        CHECK(((dom >> 16) & 0xFF) < 40 && ((dom >> 8) & 0xFF) > 100 && (dom & 0xFF) > 200,
              "dominantColor of the blue button is blue");
        const RectI listRow1(560, 342, 320, 18);   // blank part of list row 1
        const RectI textArea(120, 262, 620, 20);
        const bool flatRow = pc::cv::isFlatRegion(scene.image, listRow1);
        const bool flatText = pc::cv::isFlatRegion(scene.image, textArea);
        std::printf("  isFlatRegion(list row)=%d (expect 1)  isFlatRegion(text line)=%d (expect 0)\n",
                    (int)flatRow, (int)flatText);
        CHECK(flatRow && !flatText, "isFlatRegion distinguishes panel fill from text");

        const Image sal = pc::cv::saliencyMap(scene.image);
        if (!sal.empty()) {
            long long sum = 0;
            int mx = 0;
            for (int y = 0; y < sal.height(); y++) {
                const uint8_t* row = sal.row(y);
                for (int x = 0; x < sal.width(); x++) {
                    sum += row[x];
                    if (row[x] > mx) mx = row[x];
                }
            }
            const double mean = (double)sum / (double)(sal.width() * sal.height());
            std::printf("  saliencyMap %dx%d mean=%.2f max=%d\n", sal.width(), sal.height(), mean, mx);
            CHECK(sal.width() == scene.image.width() && sal.height() == scene.image.height() && mx > 0,
                  "saliencyMap has full-frame size and non-zero contrast");
        } else {
            CHECK(false, "saliencyMap returned an image");
        }

        const Image small = pc::cv::areaDownscale(scene.image, 640);
        std::printf("  areaDownscale(1280x800, maxWidth=640) -> %dx%d (expect 640x400)\n",
                    small.width(), small.height());
        CHECK(small.width() == 640 && small.height() == 400,
              "areaDownscale keeps aspect ratio and honours maxWidth");

        // Binary threshold then clean: inject speckle and confirm it is removed.
        Image bin = Image::create(gray.width(), gray.height(), PixelFormat::GRAY8);
        for (int y = 0; y < gray.height(); y++) {
            const uint8_t* s = gray.row(y);
            uint8_t* d = bin.row(y);
            for (int x = 0; x < gray.width(); x++) d[x] = s[x] < 128 ? 255 : 0;
        }
        for (int i = 0; i < 400; i++) {
            const int x = (int)((i * 7919u) % (unsigned)gray.width());
            const int y = (int)((i * 104729u) % (unsigned)gray.height());
            bin.row(y)[x] = 255;
        }
        long long fgBefore = 0, fgAfter = 0;
        for (int y = 0; y < bin.height(); y++)
            for (int x = 0; x < bin.width(); x++)
                if (bin.row(y)[x]) ++fgBefore;
        const Image cleaned = pc::cv::cleanBinary(bin, 1);
        for (int y = 0; y < cleaned.height(); y++)
            for (int x = 0; x < cleaned.width(); x++)
                if (cleaned.row(y)[x]) ++fgAfter;
        std::printf("  cleanBinary(r=1): foreground %lld -> %lld (speckle removed)\n", fgBefore,
                    fgAfter);
        CHECK(cleaned.width() == bin.width() && cleaned.height() == bin.height() && fgAfter > 0 &&
                  fgAfter < fgBefore,
              "cleanBinary removes isolated speckle");

        const double selfSim = pc::cv::regionSimilarity(scene.image, scene.btnOk, scene.image, scene.btnOk);
        const double crossSim =
            pc::cv::regionSimilarity(scene.image, scene.btnOk, scene.image, scene.btnCancel);
        std::printf("  regionSimilarity(btnOk,btnOk)=%.4f  (btnOk,btnCancel)=%.4f\n", selfSim,
                    crossSim);
        CHECK(selfSim > 0.99 && crossSim < 0.8, "regionSimilarity self ~1 and cross < 0.8");
    }

    // ------------------------------------------------------------- annotation image
    {
        Image annotated = scene.image.clone();
        for (size_t i = 0; i < rects.size() && i < 24; i++) {
            drawRectOnImage(annotated, rects[i].box, 0xFF00E676u, 2);   // green rects
        }
        for (const TextLine& l : lines) {
            drawRectOnImage(annotated, l.box, 0xFFFF9800u, 1);   // orange text lines
        }
        const std::string apath = outDir + "\\ui_detected.png";
        const bool ok = pc::savePng(apath, annotated.pixels(), annotated.width(), annotated.height(),
                                    pc::PngColorFormat::BGRA8, annotated.stride());
        std::printf("\n[GDI] annotated detections saved=%s\n      %s\n", ok ? "yes" : "NO",
                    apath.c_str());
    }

    // ------------------------------------------------------------- 1080p performance
    section("performance on 1080p (1920x1080)");
    Image perfImg = scene.image.scaledTo(1920, 1080);
    Image perfGray = perfImg.toGray();
    Image perfBefore = perfImg.clone();
    Image perfAfter = perfImg.clone();
    {
        // Repaint the (scaled) Apply button so frameDiff has a real change.
        const double sx = 1920.0 / (double)scene.w, sy = 1080.0 / (double)scene.h;
        const RectI rb((int)(scene.btnApply.x * sx), (int)(scene.btnApply.y * sy),
                       (int)(scene.btnApply.w * sx), (int)(scene.btnApply.h * sy));
        for (int y = rb.y; y < rb.bottom(); y++) {
            uint8_t* row = perfAfter.row(y);
            for (int x = rb.x; x < rb.right(); x++) {
                uint8_t* p = row + (size_t)x * 4;
                p[0] = 0x50;
                p[1] = 0xB0;
                p[2] = 0x20;
            }
        }
    }
    const BenchStat tDetect = benchMs(5, [&]() -> long long {
        const auto r = pc::cv::detectRectangles(perfGray, RectI(), 8, 2000);
        return (long long)r.size();
    });
    const BenchStat tText = benchMs(5, [&]() -> long long {
        const auto l = pc::cv::detectTextLines(perfGray, RectI(), 8, 80);
        return (long long)l.size();
    });
    const BenchStat tDiff = benchMs(10, [&]() -> long long {
        const DiffResult d = pc::cv::frameDiff(perfBefore, perfAfter, 24);
        return (long long)(d.bbox.area() + d.regions.size());
    });
    const Image needle32 = perfImg.crop(RectI(170, 120, 32, 32));   // textured title text area
    const BenchStat tMatch = benchMs(3, [&]() -> long long {
        const auto m = pc::cv::matchTemplate(perfImg, needle32, 0.80, 4);
        return m.empty() ? -1 : (long long)(m[0].score * 10000.0f);
    });
    std::printf("  detectRectangles : avg %6.2f ms  min %6.2f ms   (budget <= 25 ms)\n", tDetect.avg,
                tDetect.min);
    std::printf("  detectTextLines  : avg %6.2f ms  min %6.2f ms   (budget <= 30 ms)\n", tText.avg,
                tText.min);
    std::printf("  frameDiff (BGRA) : avg %6.2f ms  min %6.2f ms   (budget <= 15 ms)\n", tDiff.avg,
                tDiff.min);
    std::printf("  matchTemplate32  : avg %6.2f ms  min %6.2f ms   (budget <= 100 ms)\n",
                tMatch.avg, tMatch.min);
    CHECK(tDetect.avg <= 25.0, "detectRectangles 1080p avg <= 25ms (actual %.2f)", tDetect.avg);
    CHECK(tText.avg <= 30.0, "detectTextLines 1080p avg <= 30ms (actual %.2f)", tText.avg);
    CHECK(tDiff.avg <= 15.0, "frameDiff 1080p avg <= 15ms (actual %.2f)", tDiff.avg);
    CHECK(tMatch.avg <= 100.0, "matchTemplate 32x32 1080p avg <= 100ms (actual %.2f)", tMatch.avg);

    // ------------------------------------------------------------- real screenshot
    // Budget guard: a real desktop full of text/photo content must never stall
    // detectRectangles / detectTextLines. This is the regression test for the
    // "hangs for minutes on 1280x720 desktop" report.
    section("real desktop screenshot (hang/budget regression)");
    {
        std::string userData = outDir;
        const size_t slash1 = userData.find_last_of('\\');
        if (slash1 != std::string::npos) userData.resize(slash1);
        Image realShot;
        const std::string shotPath = userData + "\\inspect_shot.png";
        if (GetFileAttributesW(std::wstring(shotPath.begin(), shotPath.end()).c_str()) !=
            INVALID_FILE_ATTRIBUTES) {
            realShot = Image::loadPng(shotPath);
            std::printf("  loaded real screenshot: %s (%dx%d)\n", shotPath.c_str(),
                        realShot.width(), realShot.height());
        }
        if (realShot.empty()) {
            std::printf("  inspect_shot.png missing, using a fresh GDI desktop grab\n");
            realShot = grabDesktopGdi();
        }
        if (!realShot.empty()) {
            const std::string savePath = outDir + "\\real_desktop.png";
            pc::savePng(savePath, realShot.pixels(), realShot.width(), realShot.height(),
                        pc::PngColorFormat::BGRA8, realShot.stride());
            Image realGray = realShot.toGray();
            const Image down1280 = realGray.scaledToWidth(1280);
            std::printf("  real gray: %dx%d, downscaled for diag path: %dx%d\n", realGray.width(),
                        realGray.height(), down1280.width(), down1280.height());
            std::printf("  calling detectRectangles(%dx%d)...\n", down1280.width(),
                        down1280.height());
            std::fflush(stdout);
            const BenchStat rDown = benchMs(2, [&]() -> long long {
                const auto r = pc::cv::detectRectangles(down1280, RectI(), 8, 2000);
                return (long long)r.size();
            });
            std::printf("  detectRectangles(1280x720) avg %.1f ms   (budget <= 40 ms)\n",
                        rDown.avg);
            std::printf("  calling detectTextLines(%dx%d)...\n", down1280.width(),
                        down1280.height());
            std::fflush(stdout);
            const BenchStat tDown = benchMs(2, [&]() -> long long {
                const auto l = pc::cv::detectTextLines(down1280, RectI(), 8, 80);
                return (long long)l.size();
            });
            std::printf("  detectTextLines(1280x720) avg %.1f ms   (budget <= 60 ms)\n", tDown.avg);

            Image full1920 = realGray;
            if (full1920.width() > 1920) full1920 = full1920.scaledToWidth(1920);
            std::printf("  calling detectRectangles(%dx%d)...\n", full1920.width(),
                        full1920.height());
            std::fflush(stdout);
            const BenchStat rFull = benchMs(2, [&]() -> long long {
                const auto r = pc::cv::detectRectangles(full1920, RectI(), 8, 2000);
                return (long long)r.size();
            });
            std::printf("  detectRectangles(%dx%d) avg %.1f ms  (must return, target <= 40 ms)\n",
                        full1920.width(), full1920.height(), rFull.avg);
            std::printf("  calling detectTextLines(%dx%d)...\n", full1920.width(),
                        full1920.height());
            std::fflush(stdout);
            const BenchStat tFull = benchMs(2, [&]() -> long long {
                const auto l = pc::cv::detectTextLines(full1920, RectI(), 8, 80);
                return (long long)l.size();
            });
            std::printf("  detectTextLines(%dx%d) avg %.1f ms  (must return, target <= 60 ms)\n",
                        full1920.width(), full1920.height(), tFull.avg);
            CHECK(rDown.avg < 100.0, "detectRectangles(real 1280x720) returns in < 100ms (%.1f)",
                  rDown.avg);
            CHECK(tDown.avg < 100.0, "detectTextLines(real 1280x720) returns in < 100ms (%.1f)",
                  tDown.avg);
            CHECK(rFull.avg < 100.0, "detectRectangles(real %dx%d) returns in < 100ms (%.1f)",
                  full1920.width(), full1920.height(), rFull.avg);
            CHECK(tFull.avg < 100.0, "detectTextLines(real %dx%d) returns in < 100ms (%.1f)",
                  full1920.width(), full1920.height(), tFull.avg);
            CHECK(rDown.avg <= 40.0, "detectRectangles real desktop avg <= 40ms (%.1f)", rDown.avg);
            CHECK(tDown.avg <= 60.0, "detectTextLines real desktop avg <= 60ms (%.1f)", tDown.avg);

            // Live desktop grab: the exact path diag_stages.exe uses. Read-only
            // GDI BitBlt, no input injection; nothing is written to disk.
            Image live = grabDesktopGdi();
            if (!live.empty()) {
                Image liveGray = live.toGray();
                std::printf("  live desktop grab %dx%d: running detectors...\n", liveGray.width(),
                            liveGray.height());
                std::fflush(stdout);
                const BenchStat rLive = benchMs(2, [&]() -> long long {
                    const auto r = pc::cv::detectRectangles(liveGray, RectI(), 8, 2000);
                    return (long long)r.size();
                });
                const BenchStat tLive = benchMs(1, [&]() -> long long {
                    const auto l = pc::cv::detectTextLines(liveGray, RectI(), 8, 80);
                    return (long long)l.size();
                });
                std::printf("  live detectRectangles=%.1f ms  detectTextLines=%.1f ms\n", rLive.avg,
                            tLive.avg);
                CHECK(rLive.avg < 500.0, "live desktop detectRectangles returns (%.1f ms)",
                      rLive.avg);
                CHECK(tLive.avg < 1000.0, "live desktop detectTextLines returns (%.1f ms)",
                      tLive.avg);
            } else {
                std::printf("  live desktop grab unavailable (e.g. no interactive desktop)\n");
            }
        } else {
            CHECK(false, "obtained a real desktop screenshot for the budget test");
        }
    }

    // ------------------------------------------------------------- summary
    std::printf("\n=== PROBE RESULT: %d passed, %d failed ===\n", g_pass, g_fail);
    std::printf("artifacts: %s\\ui.png , %s\\ui_detected.png\n", outDir.c_str(), outDir.c_str());
    return g_fail == 0 ? 0 : 1;
}
