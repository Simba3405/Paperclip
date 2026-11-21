#include "paperclip/agent/desktop_navigation.h"

#include <windows.h>

#include "paperclip/core/util.h"
#include "paperclip/platform/screen.h"
#include "paperclip/vision/uia.h"

namespace pc {
namespace {

struct Observation {
    int headers = 0;
    int rows = 0;
    PointI point;
};

bool sameWindow(const platform::WindowInfo& window) {
    DWORD pid = 0;
    return GetWindowThreadProcessId(static_cast<HWND>(window.hwnd), &pid) &&
           pid == window.pid && platform::windowTitleOfHwnd(window.hwnd) == window.title;
}

bool observe(const platform::WindowInfo& window, const std::string& item, Observation& out,
             bool requirePointMatch = false) {
    UiaModel uia;
    UiaOptions options;
    options.fullDesktop = false;
    options.foregroundOnly = true;
    options.targetHwnd = window.hwnd;
    if (!sameWindow(window) || !uia.initialize() || uia.refresh(options) <= 0 || !sameWindow(window))
        return false;
    out = {};
    RectI list;
    int lists = 0;
    for (const auto& e : uia.elements()) {
        if (e.visible && e.role == Role::Pane && e.text == u8"会话列表") {
            list = e.screenBounds;
            ++lists;
        }
    }
    int rowId = -1;
    for (const auto& e : uia.elements()) {
        if (!e.visible || !e.enabled || e.text != item) continue;
        if (e.role == Role::Button && e.className == "chat-header__contact-name") ++out.headers;
        if (lists == 1 && e.role == Role::Text && list.contains(e.screenBounds.center())) {
            ++out.rows;
            rowId = e.id;
            out.point = e.screenBounds.center();
        }
    }
    if (requirePointMatch && out.headers == 0 && out.rows == 1 &&
        !uia.matchesPoint(rowId, out.point)) {
        out.rows = 0;
    }
    return true;
}

DesktopOpenResult failure(const char* message) { return {DesktopOpenStatus::Failed, message}; }

}  // namespace

DesktopOpenResult openDesktopItem(const std::string& windowTitle, const std::string& item, bool dryRun) {
    // Only QQ's known list/header contract is supported. Never guess from generic text hits.
    if (windowTitle != "QQ" || item.empty() || item.size() > 256)
        return failure("Specify window QQ and an exact, visible conversation name.");
    platform::enableDpiAwareness();
    platform::WindowInfo window;
    int matches = 0;
    for (const auto& entry : platform::listWindows()) {
        if (entry.title == windowTitle && entry.className == "Chrome_WidgetWin_1" &&
            toLower(entry.processName) == "qq.exe") {
            window = entry;
            ++matches;
        }
    }
    if (matches != 1) return failure("Expected one matching QQ window.");
    Observation before;
    if (!observe(window, item, before)) return failure("Could not read the QQ window.");
    if (before.headers == 1) return {DesktopOpenStatus::AlreadyOpen, "Target conversation is already open."};
    if (before.headers || before.rows != 1) return failure("No unique target in QQ's visible conversation list.");
    if (dryRun) return {DesktopOpenStatus::Located, "Found one matching conversation; no click sent."};
    auto hwnd = static_cast<HWND>(window.hwnd);
    if (GetForegroundWindow() != hwnd && !platform::activateWindow(hwnd))
        return failure("QQ could not be brought forward.");
    Observation fresh;
    if (!observe(window, item, fresh, true)) return failure("Could not refresh the QQ window.");
    if (fresh.headers == 1) return {DesktopOpenStatus::AlreadyOpen, "Target conversation is already open."};
    if (fresh.headers || fresh.rows != 1) return failure("Conversation list changed before click.");

    const POINT pt{fresh.point.x, fresh.point.y};
    const auto hit = WindowFromPoint(pt);
    if (!hit || GetAncestor(hit, GA_ROOT) != hwnd || !sameWindow(window) || GetForegroundWindow() != hwnd)
        return failure("QQ is no longer the active window at the observed click point.");
    const auto desktop = platform::virtualDesktopBounds();
    if (!desktop.contains(fresh.point) || desktop.w <= 0 || desktop.h <= 0)
        return failure("Observed click point is outside the desktop.");
    INPUT events[3]{};
    for (auto& event : events) event.type = INPUT_MOUSE;
    events[0].mi.dx = static_cast<LONG>((65536LL * (pt.x - desktop.x) + 32768) / desktop.w);
    events[0].mi.dy = static_cast<LONG>((65536LL * (pt.y - desktop.y) + 32768) / desktop.h);
    events[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    events[1].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    events[2].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    const auto sent = SendInput(3, events, sizeof(INPUT));
    if (sent == 2) SendInput(1, events + 2, sizeof(INPUT));
    if (sent != 3) return failure("Click dispatch was incomplete; do not retry without observing QQ.");
    for (int attempt = 0; attempt < 3; ++attempt) {
        sleepMs(180);
        Observation after;
        if (observe(window, item, after) && after.headers == 1)
            return {DesktopOpenStatus::Verified, "Clicked the matching conversation and verified its header."};
    }
    return failure("Clicked once, but the target header did not appear. No second click was sent.");
}

}  // namespace pc
