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
bool activateWindow(void* hwnd);
bool setWindowBounds(void* hwnd, const RectI& bounds);

// GDI capture (works on all Windows versions, slower than DXGI; also serves as
// the fallback when Desktop Duplication is unavailable).
Image captureGdi(const RectI& screenRect);
// Render the named window itself, never a crop of the desktop.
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
