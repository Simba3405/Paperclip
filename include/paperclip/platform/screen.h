// paperclip/include/paperclip/platform/screen.h
// Desktop geometry, DPI, window enumeration and cheap GDI capture fallback.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "paperclip/vision/image.h"

namespace pc {
namespace platform {

struct MonitorInfo {
    RectI desktopBounds;      // virtual desktop coordinates (physical pixels)
    RectI workArea;
    bool primary = false;
    std::string deviceName;
    int dpi = 96;
    double scale = 1.0;
};

std::vector<MonitorInfo> monitors();
RectI virtualDesktopBounds();
RectI primaryMonitorBounds();
int primaryDpi();                 // 96, 120, 144 ...
double primaryScale();

// DPI awareness so that coordinates match physical pixels.
void enableDpiAwareness();

struct WindowInfo {
    void* hwnd = nullptr;         // HWND (opaque here)
    std::string title;
    std::string className;
    std::string processName;
    RectI bounds;
    bool visible = false;
    bool foreground = false;
    bool minimized = false;
    uint32_t pid = 0;
};
std::vector<WindowInfo> listWindows();       // visible top-level windows
WindowInfo foregroundWindow();
// Any HWND (child control included) -> its top-level window. Callers that accept a
// handle from element data must normalise through this: activating a child control
// makes the child the active window, and every later "foreground window" answer
// then names the control ("保存") instead of the application window.
void* rootWindow(void* hwnd);
// True when the window is owned by another window: a dialog / modal sheet (Save As,
// a confirm prompt). Such a window must never be dismissed by a blanket Esc that was
// aimed at a search popup, and callers should answer its buttons instead.
bool windowHasOwner(void* hwnd);
bool activateWindow(void* hwnd);
bool setWindowBounds(void* hwnd, const RectI& bounds);

// GDI capture (works on all Windows versions, slower than DXGI; also serves as
// the fallback when Desktop Duplication is unavailable).
Image captureGdi(const RectI& screenRect, bool includeCursor = true);

// Why a window-only capture produced no trustworthy image. Callers must fail
// closed instead of retrying with a desktop crop. Blank means PrintWindow
// painted a near-uniform white/black surface (typical for GPU-composited
// Electron/Chromium windows such as QQ), not a solid red/blue test fixture.
enum class WindowCaptureStatus {
    Ok = 0,
    InvalidRequest,
    WindowUnavailable,
    InvalidBounds,
    WindowChanged,
    PrintFailed,
    BlankImage,
    AllocationFailed,
};

struct WindowCaptureResult {
    Image image;
    RectI bounds;
    WindowCaptureStatus status = WindowCaptureStatus::Ok;
    std::string detail;  // short technical reason for logs (never pixel data)
};

// Render the named window itself, never a crop of the desktop. The extended
// form reports why capture failed so callers can surface a clear reason and
// avoid sending a blank image to a vision model.
WindowCaptureResult captureWindowGdiEx(void* hwnd, uint32_t expectedPid);
Image captureWindowGdi(void* hwnd, uint32_t expectedPid, RectI& screenBounds);
bool saveScreenshot(const std::string& path, const RectI& screenRect = RectI());

// Process interrogation used by memory/context (app identity).
std::string processNameOfPid(uint32_t pid);
std::string windowTitleOfHwnd(void* hwnd);

// Cursor metadata (Desktop Duplication does not composite the cursor).
struct CursorState {
    PointI screenPos;
    bool visible = false;
};
CursorState cursorState();

}  // namespace platform
}  // namespace pc
