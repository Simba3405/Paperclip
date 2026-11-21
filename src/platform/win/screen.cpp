// paperclip/src/platform/win/screen.cpp
// Win32 desktop geometry / DPI awareness / top-level window enumeration /
// GDI screen capture fallback. All coordinates returned here are *physical*
// desktop pixels once enableDpiAwareness() ran.

#include "paperclip/platform/screen.h"

#include <windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"

namespace pc {
namespace platform {
namespace {

// ------------------------------------------------------------------ DPI glue
// Loaded dynamically on purpose: MinGW-w64 import libs / SDK levels differ and
// a hard link to shcore surprises older toolchains. Doc: SetProcessDpiAwarenessContext
// lives in user32 (Win10 1703+).
using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(HANDLE);
using SetProcessDpiAwarenessFn = HRESULT(WINAPI*)(int);          // PROCESS_DPI_AWARENESS
using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);

constexpr int kMdtEffectiveDpi = 0;   // MDT_EFFECTIVE_DPI

HMODULE shcoreModule() {
    static HMODULE mod = LoadLibraryW(L"shcore.dll");
    return mod;
}

GetDpiForMonitorFn getDpiForMonitorFn() {
    static GetDpiForMonitorFn fn = []() -> GetDpiForMonitorFn {
        HMODULE mod = shcoreModule();
        if (!mod) return nullptr;
        return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(mod, "GetDpiForMonitor"));
    }();
    return fn;
}

int dpiFromScreenDc() {
    HDC dc = GetDC(nullptr);
    int dpi = 96;
    if (dc) {
        int v = GetDeviceCaps(dc, LOGPIXELSX);
        if (v > 0) dpi = v;
        ReleaseDC(nullptr, dc);
    }
    return dpi;
}

int dpiForMonitor(HMONITOR mon) {
    GetDpiForMonitorFn fn = getDpiForMonitorFn();
    if (fn && mon) {
        UINT dpiX = 0, dpiY = 0;
        if (SUCCEEDED(fn(mon, kMdtEffectiveDpi, &dpiX, &dpiY)) && dpiX > 0) return (int)dpiX;
    }
    return dpiFromScreenDc();
}

// --------------------------------------------------------------- geometry
RectI rectFromRect(const RECT& r) {
    return RectI(r.left, r.top, r.right - r.left, r.bottom - r.top);
}

// ------------------------------------------------------------------ cursor
// Blend the current cursor into a BGRA8 buffer that starts at (originX, originY)
// in desktop coordinates. Uses the DrawIconEx-to-64x64-DIB trick (validated on
// this machine: works for both classic mask icons and modern alpha icons).
void blendCursorBgra(uint8_t* bgra, int w, int h, int originX, int originY) {
    if (!bgra || w <= 0 || h <= 0) return;
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;

    ICONINFO ii{};
    if (!GetIconInfo(ci.hCursor, &ii)) return;

    const int kBox = 64;
    int cx = ci.ptScreenPos.x - (int)ii.xHotspot - originX;
    int cy = ci.ptScreenPos.y - (int)ii.yHotspot - originY;
    if (cx > w || cy > h || cx + kBox < 0 || cy + kBox < 0) {
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        return;
    }

    HDC screenDc = GetDC(nullptr);
    HDC memDc = screenDc ? CreateCompatibleDC(screenDc) : nullptr;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = kBox;
    bi.bmiHeader.biHeight = -kBox;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = memDc ? CreateDIBSection(memDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (memDc && dib && bits) {
        memset(bits, 0, (size_t)kBox * kBox * 4);
        HGDIOBJ old = SelectObject(memDc, dib);
        DrawIconEx(memDc, 0, 0, ci.hCursor, kBox, kBox, 0, nullptr, DI_NORMAL);
        SelectObject(memDc, old);
        const uint8_t* src = (const uint8_t*)bits;
        for (int y = 0; y < kBox; y++) {
            int sy = cy + y;
            if (sy < 0 || sy >= h) continue;
            for (int x = 0; x < kBox; x++) {
                int sx = cx + x;
                if (sx < 0 || sx >= w) continue;
                const uint8_t* s = src + ((size_t)y * kBox + x) * 4;
                int a = s[3];
                if (a == 0) continue;
                uint8_t* d = bgra + ((size_t)sy * w + sx) * 4;
                d[0] = (uint8_t)((s[0] * a + d[0] * (255 - a)) / 255);
                d[1] = (uint8_t)((s[1] * a + d[1] * (255 - a)) / 255);
                d[2] = (uint8_t)((s[2] * a + d[2] * (255 - a)) / 255);
                d[3] = 255;
            }
        }
    }
    if (dib) DeleteObject(dib);
    if (memDc) DeleteDC(memDc);
    if (screenDc) ReleaseDC(nullptr, screenDc);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
}

// ------------------------------------------------------------------ windows
// Cross-process window queries must never block: GetWindowTextW sends WM_GETTEXT
// to the owning thread and hangs forever when that thread is busy (a hung app,
// a modal dialog loop, an Electron renderer in a bad state). Everything here
// uses SendMessageTimeoutW with a short budget instead.
std::wstring queryWindowText(HWND hwnd, int timeoutMs = 120) {
    std::wstring out;
    if (!hwnd) return out;
    wchar_t buffer[512] = {};
    DWORD_PTR result = 0;
    const LRESULT len = SendMessageTimeoutW(hwnd, WM_GETTEXT, (WPARAM)511, (LPARAM)buffer,
                                            SMTO_ABORTIFHUNG | SMTO_BLOCK, (UINT)timeoutMs, &result);
    if (len > 0) {
        out.assign(buffer, (size_t)((intptr_t)result <= 511 ? (intptr_t)result : 511));
        while (!out.empty() && out.back() == L'\0') out.pop_back();
    }
    return out;
}

void queryWindowRect(HWND hwnd, RECT& rc) {
    rc = RECT{};
    // Extended frame bounds match what the user sees (no invisible resize border).
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc))) &&
        rc.right > rc.left && rc.bottom > rc.top) {
        return;
    }
    GetWindowRect(hwnd, &rc);
}

void fillWindowInfo(HWND hwnd, WindowInfo& wi) {
    wi.hwnd = (void*)hwnd;
    if (!hwnd) return;
    const std::wstring title = queryWindowText(hwnd);
    if (!title.empty()) wi.title = wideToUtf8(title);
    wchar_t cls[256] = {};
    int clsLen = GetClassNameW(hwnd, cls, 256);
    if (clsLen > 0) wi.className = wideToUtf8(std::wstring(cls, (size_t)clsLen));
    wi.visible = IsWindowVisible(hwnd) != 0;
    wi.minimized = IsIconic(hwnd) != 0;
    wi.foreground = (GetForegroundWindow() == hwnd);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    wi.pid = (uint32_t)pid;
    wi.processName = processNameOfPid(wi.pid);
    RECT rc{};
    if (wi.minimized) {
        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        if (GetWindowPlacement(hwnd, &wp)) {
            rc = wp.rcNormalPosition;
        } else {
            queryWindowRect(hwnd, rc);
        }
    } else {
        queryWindowRect(hwnd, rc);
    }
    wi.bounds = rectFromRect(rc);
}

BOOL CALLBACK enumMonitorProc(HMONITOR mon, HDC, LPRECT, LPARAM lparam) {
    auto* out = reinterpret_cast<std::vector<MonitorInfo>*>(lparam);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return TRUE;
    MonitorInfo info;
    info.desktopBounds = rectFromRect(mi.rcMonitor);
    info.workArea = rectFromRect(mi.rcWork);
    info.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
    info.deviceName = wideToUtf8(mi.szDevice);
    info.dpi = dpiForMonitor(mon);
    info.scale = info.dpi > 0 ? (double)info.dpi / 96.0 : 1.0;
    out->push_back(std::move(info));
    return TRUE;
}

BOOL CALLBACK enumWindowProc(HWND hwnd, LPARAM lparam) {
    auto* out = reinterpret_cast<std::vector<WindowInfo>*>(lparam);
    if (!IsWindowVisible(hwnd)) return TRUE;
    // Invisible shell helpers / tray proxies: ex-style tool windows.
    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) return TRUE;
    // DWM-cloaked windows are "visible" to IsWindowVisible but not on screen
    // (e.g. UWP background apps, other virtual desktops).
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
        return TRUE;
    }
    if (GetWindowTextLengthW(hwnd) <= 0) return TRUE;   // untitled top-level noise
    WindowInfo wi;
    fillWindowInfo(hwnd, wi);
    if (wi.bounds.w <= 0 || wi.bounds.h <= 0) return TRUE;
    out->push_back(std::move(wi));
    return TRUE;
}

}  // namespace

// ------------------------------------------------------------------ DPI
void enableDpiAwareness() {
    static std::once_flag once;
    std::call_once(once, []() {
        HMODULE user32 = GetModuleHandleW(L"user32.dll");
        if (user32) {
            auto setCtx = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
                GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
            // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == (HANDLE)-4
            if (setCtx && setCtx((HANDLE)-4)) return;
            // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE == (HANDLE)-3
            if (setCtx && setCtx((HANDLE)-3)) return;
        }
        HMODULE shcore = shcoreModule();
        if (shcore) {
            auto setAware = reinterpret_cast<SetProcessDpiAwarenessFn>(
                GetProcAddress(shcore, "SetProcessDpiAwareness"));
            if (setAware && SUCCEEDED(setAware(2 /* PROCESS_PER_MONITOR_DPI_AWARE */))) return;
        }
        SetProcessDPIAware();
    });
}

// ------------------------------------------------------------------ monitors
std::vector<MonitorInfo> monitors() {
    std::vector<MonitorInfo> out;
    EnumDisplayMonitors(nullptr, nullptr, enumMonitorProc, (LPARAM)&out);
    if (out.empty()) {
        // Last-resort: synthesize the primary monitor from system metrics.
        MonitorInfo info;
        int w = GetSystemMetrics(SM_CXSCREEN);
        int h = GetSystemMetrics(SM_CYSCREEN);
        info.desktopBounds = RectI(0, 0, w, h);
        RECT work{};
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) info.workArea = rectFromRect(work);
        info.primary = true;
        info.deviceName = "\\\\.\\DISPLAY1";
        info.dpi = dpiFromScreenDc();
        info.scale = info.dpi > 0 ? (double)info.dpi / 96.0 : 1.0;
        out.push_back(std::move(info));
    }
    // Primary first, then left-to-right, for deterministic output.
    std::sort(out.begin(), out.end(), [](const MonitorInfo& a, const MonitorInfo& b) {
        if (a.primary != b.primary) return a.primary;
        if (a.desktopBounds.x != b.desktopBounds.x) return a.desktopBounds.x < b.desktopBounds.x;
        return a.desktopBounds.y < b.desktopBounds.y;
    });
    return out;
}

RectI virtualDesktopBounds() {
    int x = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (w > 0 && h > 0) return RectI(x, y, w, h);
    RectI united;
    for (const auto& m : monitors()) united = united.united(m.desktopBounds);
    return united;
}

RectI primaryMonitorBounds() {
    for (const auto& m : monitors()) {
        if (m.primary) return m.desktopBounds;
    }
    return RectI(0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
}

int primaryDpi() {
    for (const auto& m : monitors()) {
        if (m.primary) return m.dpi;
    }
    return dpiFromScreenDc();
}

double primaryScale() {
    int dpi = primaryDpi();
    return dpi > 0 ? (double)dpi / 96.0 : 1.0;
}

// ------------------------------------------------------------------ windows
std::vector<WindowInfo> listWindows() {
    std::vector<WindowInfo> out;
    EnumWindows(enumWindowProc, (LPARAM)&out);
    // Foreground first, then biggest windows (more useful for agents/Studio).
    std::sort(out.begin(), out.end(), [](const WindowInfo& a, const WindowInfo& b) {
        if (a.foreground != b.foreground) return a.foreground;
        return a.bounds.area() > b.bounds.area();
    });
    return out;
}

WindowInfo foregroundWindow() {
    WindowInfo wi;
    fillWindowInfo(GetForegroundWindow(), wi);
    return wi;
}

bool activateWindow(void* hwnd) {
    HWND h = static_cast<HWND>(hwnd);
    if (!h || !IsWindow(h)) return false;
    if (IsIconic(h)) {
        ShowWindow(h, SW_RESTORE);
    } else {
        ShowWindow(h, SW_SHOW);
    }
    AllowSetForegroundWindow(ASFW_ANY);
    BringWindowToTop(h);
    if (SetForegroundWindow(h) && GetForegroundWindow() == h) return true;

    // Windows foreground lock: only the process that owns the current foreground
    // window may steal it. Attaching to the foreground thread's input queue is the
    // documented workaround.
    HWND fg = GetForegroundWindow();
    DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    const DWORD curThread = GetCurrentThreadId();
    bool attached = false;
    if (fgThread && fgThread != curThread && AttachThreadInput(curThread, fgThread, TRUE)) {
        attached = true;
    }
    SetActiveWindow(h);
    SetForegroundWindow(h);
    BringWindowToTop(h);
    if (attached) AttachThreadInput(curThread, fgThread, FALSE);

    if (GetForegroundWindow() == h) return true;
    // Last resort: flash the topmost bit so the shell re-evaluates the z-order.
    SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    SetForegroundWindow(h);
    Sleep(60);
    return GetForegroundWindow() == h;
}

bool setWindowBounds(void* hwnd, const RectI& bounds) {
    HWND h = static_cast<HWND>(hwnd);
    if (!h || !IsWindow(h)) return false;
    if (bounds.w <= 0 || bounds.h <= 0) return false;
    BOOL ok = SetWindowPos(h, nullptr, bounds.x, bounds.y, bounds.w, bounds.h,
                           SWP_NOZORDER | SWP_NOACTIVATE);
    return ok != 0;
}

// ------------------------------------------------------------------ capture
Image captureGdi(const RectI& screenRect) {
    RectI r = screenRect;
    if (r.empty()) r = primaryMonitorBounds();
    if (r.w <= 0 || r.h <= 0 || r.w > 32767 || r.h > 32767) return Image();

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return Image();
    HDC memDc = CreateCompatibleDC(screenDc);
    if (!memDc) {
        ReleaseDC(nullptr, screenDc);
        return Image();
    }

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = r.w;
    bi.bmiHeader.biHeight = -r.h;   // top-down rows
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(screenDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) {
        DeleteDC(memDc);
        ReleaseDC(nullptr, screenDc);
        return Image();
    }
    HGDIOBJ old = SelectObject(memDc, dib);
    // CAPTUREBLT includes layered windows; some drivers fail it, retry plain SRCCOPY.
    BOOL ok = BitBlt(memDc, 0, 0, r.w, r.h, screenDc, r.x, r.y, SRCCOPY | CAPTUREBLT);
    if (!ok) ok = BitBlt(memDc, 0, 0, r.w, r.h, screenDc, r.x, r.y, SRCCOPY);
    SelectObject(memDc, old);

    auto buffer = std::make_shared<std::vector<uint8_t>>((size_t)r.w * (size_t)r.h * 4);
    if (ok) {
        const uint8_t* src = (const uint8_t*)bits;
        const size_t rowBytes = (size_t)r.w * 4;
        for (int y = 0; y < r.h; y++) {
            uint8_t* dst = buffer->data() + (size_t)y * rowBytes;
            memcpy(dst, src + (size_t)y * rowBytes, rowBytes);
            // GDI wrote alpha=0; screen content is opaque (BGRA8 contract).
            uint32_t* px = reinterpret_cast<uint32_t*>(dst);
            for (int x = 0; x < r.w; x++) px[x] |= 0xFF000000u;
        }
        blendCursorBgra(buffer->data(), r.w, r.h, r.x, r.y);
    }

    DeleteObject(dib);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);

    if (!ok) {
        PC_LOGW("platform", "captureGdi BitBlt failed rect=(%d,%d %dx%d) err=%lu", r.x, r.y, r.w, r.h,
                (unsigned long)GetLastError());
        return Image();
    }
    Image img = Image::wrap(buffer, r.w, r.h, PixelFormat::BGRA8, r.w * 4);
    img.setTimestampMs(wallClockMs());
    return img;
}

Image captureWindowGdi(void* hwnd, uint32_t expectedPid, RectI& screenBounds) {
    screenBounds = {};
    HWND h = static_cast<HWND>(hwnd);
    DWORD pid = 0;
    RECT before{};
    if (!h || !expectedPid || !GetWindowThreadProcessId(h, &pid) || pid != expectedPid ||
        !IsWindowVisible(h) || IsIconic(h) || IsHungAppWindow(h) || !GetWindowRect(h, &before))
        return {};
    const int w = before.right - before.left, ht = before.bottom - before.top;
    if (w <= 0 || ht <= 0 || w > 8192 || ht > 8192 || (size_t)w * ht > 16000000) return {};
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return {};
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -ht;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    Image result;
    if (bmp && bits) {
        HGDIOBJ old = SelectObject(dc, bmp);
        if (old && old != HGDI_ERROR) {
            const size_t n = (size_t)w * ht;
            auto* pixels = static_cast<uint32_t*>(bits);
            constexpr uint32_t unpainted = 0x0001f37d;
            std::fill_n(pixels, n, unpainted);
            RECT after{};
            DWORD afterPid = 0;
            if (PrintWindow(h, dc, 0) && IsWindowVisible(h) && !IsIconic(h) &&
                GetWindowThreadProcessId(h, &afterPid) && afterPid == expectedPid &&
                GetWindowRect(h, &after) && EqualRect(&before, &after)) {
                size_t painted = 0;
                for (size_t i = 0; i < n; ++i) {
                    if ((pixels[i] & 0xffffffu) != unpainted) ++painted;
                    else pixels[i] = 0;
                    pixels[i] |= 0xff000000u;
                }
                if (painted >= n / 2 && painted > 0) {
                    auto buffer = std::make_shared<std::vector<uint8_t>>(n * 4);
                    memcpy(buffer->data(), bits, n * 4);
                    result = Image::wrap(buffer, w, ht, PixelFormat::BGRA8, w * 4);
                    result.setTimestampMs(wallClockMs());
                    screenBounds = RectI(before.left, before.top, w, ht);
                }
            }
            SelectObject(dc, old);
        }
    }
    if (bmp) DeleteObject(bmp);
    DeleteDC(dc);
    return result;
}

bool saveScreenshot(const std::string& path, const RectI& screenRect) {
    Image img = captureGdi(screenRect);
    if (img.empty()) return false;
    std::vector<uint8_t> png = img.encodePng();
    if (png.empty()) return false;
    return writeBinaryFile(path, png);
}

// ------------------------------------------------------------------ process
std::string processNameOfPid(uint32_t pid) {
    if (!pid) return std::string();
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!proc) return std::string();
    wchar_t buf[1024] = {};
    DWORD size = (DWORD)(sizeof(buf) / sizeof(wchar_t));
    std::string name;
    if (QueryFullProcessImageNameW(proc, 0, buf, &size) && size > 0) {
        name = fileName(wideToUtf8(std::wstring(buf, (size_t)size)));
    }
    CloseHandle(proc);
    return name;
}

std::string windowTitleOfHwnd(void* hwnd) {
    HWND h = static_cast<HWND>(hwnd);
    if (!h || !IsWindow(h)) return std::string();
    return wideToUtf8(queryWindowText(h));
}

// ------------------------------------------------------------------ cursor
CursorState cursorState() {
    CursorState st;
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (GetCursorInfo(&ci)) {
        st.screenPos = PointI((int)ci.ptScreenPos.x, (int)ci.ptScreenPos.y);
        st.visible = (ci.flags & CURSOR_SHOWING) != 0;
    }
    return st;
}

}  // namespace platform
}  // namespace pc
