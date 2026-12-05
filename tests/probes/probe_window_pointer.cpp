// Exercises only fixture HWNDs created by this process on the normal desktop.
#include "paperclip/platform/window_pointer.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <thread>

namespace {

using pc::PointI;
using pc::platform::WindowPointerStatus;
using pc::platform::WindowPointerTarget;
using pc::platform::windowPointerClick;
using pc::platform::windowPointerMove;

constexpr int kSelected = 101;
constexpr int kDecoy = 102;
constexpr int kDisabled = 103;
constexpr int kUnsupported = 104;
constexpr int kSlow = 105;
constexpr UINT kCloseFixture = WM_APP + 1;

struct Fixture {
    HWND root = nullptr;
    HWND selected = nullptr;
    HWND decoy = nullptr;
    HWND disabled = nullptr;
    HWND unsupported = nullptr;
    HWND slow = nullptr;
    std::atomic<int> selectedClicks{0};
    std::atomic<int> decoyClicks{0};
    std::atomic<int> slowClicks{0};
};

LRESULT CALLBACK fixtureProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* creation = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(creation->lpCreateParams));
    }
    auto* fixture = reinterpret_cast<Fixture*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (fixture && message == WM_COMMAND && HIWORD(wParam) == BN_CLICKED) {
        const HWND source = reinterpret_cast<HWND>(lParam);
        if (LOWORD(wParam) == kSelected && source == fixture->selected) ++fixture->selectedClicks;
        if (LOWORD(wParam) == kDecoy && source == fixture->decoy) ++fixture->decoyClicks;
        if (LOWORD(wParam) == kSlow && source == fixture->slow) {
            ++fixture->slowClicks;
            Sleep(1500);
        }
        return 0;
    }
    if (message == kCloseFixture) {
        DestroyWindow(hwnd);
        return 0;
    }
    if (message == WM_DESTROY) PostQuitMessage(0);
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

void runFixture(Fixture& fixture, std::promise<bool>& ready) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = fixtureProc;
    wc.hInstance = instance;
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = L"PaperclipWindowPointerProbe";
    const bool registered = RegisterClassW(&wc) != 0;
    if (registered) {
        fixture.root = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName,
                                       L"Paperclip window pointer probe", WS_POPUP | WS_BORDER,
                                       20, 20, 490, 96, nullptr, nullptr, instance, &fixture);
    }
    if (fixture.root) {
        const auto createButton = [&](int x, int id, const wchar_t* title, DWORD style) {
            return CreateWindowExW(0, L"Button", title, WS_CHILD | WS_VISIBLE | style,
                                   x, 26, 86, 38, fixture.root,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr);
        };
        fixture.selected = createButton(8, kSelected, L"Selected", BS_PUSHBUTTON);
        fixture.decoy = createButton(103, kDecoy, L"Decoy", BS_PUSHBUTTON);
        fixture.disabled = createButton(198, kDisabled, L"Disabled", BS_PUSHBUTTON | WS_DISABLED);
        fixture.unsupported = createButton(293, kUnsupported, L"Check", BS_AUTOCHECKBOX);
        fixture.slow = createButton(388, kSlow, L"Slow", BS_PUSHBUTTON);
    }
    const bool ok = fixture.selected && fixture.decoy && fixture.disabled && fixture.unsupported && fixture.slow;
    if (ok) ShowWindow(fixture.root, SW_SHOWNOACTIVATE);
    ready.set_value(ok);
    if (ok) {
        MSG message{};
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    if (fixture.root && IsWindow(fixture.root)) DestroyWindow(fixture.root);
    if (registered) UnregisterClassW(wc.lpszClassName, instance);
}

bool screenCenter(HWND hwnd, PointI& point) {
    RECT rect{};
    if (!GetWindowRect(hwnd, &rect)) return false;
    point = {rect.left + (rect.right - rect.left) / 2, rect.top + (rect.bottom - rect.top) / 2};
    return true;
}

struct UserState {
    POINT cursor{};
    HWND foreground = nullptr;
    HWND focus = nullptr;
    HWND capture = nullptr;
    bool valid = false;
};

UserState userState() {
    UserState result{};
    result.foreground = GetForegroundWindow();
    GUITHREADINFO info{};
    info.cbSize = sizeof(info);
    if (GetCursorPos(&result.cursor) && (!result.foreground || GetGUIThreadInfo(0, &info))) {
        result.focus = info.hwndFocus;
        result.capture = info.hwndCapture;
        result.valid = true;
    }
    return result;
}

int runChecks(const Fixture& fixture) {
    int failures = 0;
    const auto check = [&](bool ok, const char* label) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        if (!ok) ++failures;
    };
    PointI selected{}, decoy{}, disabled{}, unsupported{}, slow{};
    if (!screenCenter(fixture.selected, selected) || !screenCenter(fixture.decoy, decoy) ||
        !screenCenter(fixture.disabled, disabled) || !screenCenter(fixture.unsupported, unsupported) ||
        !screenCenter(fixture.slow, slow)) {
        check(false, "fixture coordinates are available");
        return failures;
    }
    const DWORD pid = GetCurrentProcessId();
    const WindowPointerTarget target{fixture.root, pid, fixture.selected};
    const auto before = userState();
    check(before.valid && before.foreground != fixture.root, "fixture starts in the background");

    const auto moved = windowPointerMove(target, selected);
    check(moved.accepted() && moved.screenPoint == selected && fixture.selectedClicks == 0,
          "move accepts marker position without dispatch");
    const auto clicked = windowPointerClick(target, selected);
    check(clicked.accepted() && clicked.screenPoint == selected && fixture.selectedClicks == 1,
          "one native button notification reaches the selected parent");
    check(windowPointerClick(target, decoy).status == WindowPointerStatus::PointMismatch &&
          !windowPointerMove({fixture.root, pid, fixture.decoy}, selected).accepted(),
          "decoy point and mismatched exact child are rejected");
    check(windowPointerClick({fixture.root, pid + 1, fixture.selected}, selected).status ==
              WindowPointerStatus::InvalidTarget &&
          windowPointerClick({fixture.decoy, pid, fixture.selected}, selected).status ==
              WindowPointerStatus::InvalidTarget &&
          windowPointerClick({fixture.root, pid, nullptr}, selected).status ==
              WindowPointerStatus::InvalidTarget,
          "wrong PID, wrong root, and missing exact child are rejected");
    check(windowPointerClick({fixture.root, pid, fixture.disabled}, disabled).status ==
              WindowPointerStatus::IneligibleTarget &&
          windowPointerClick({fixture.root, pid, fixture.unsupported}, unsupported).status ==
              WindowPointerStatus::IneligibleTarget,
          "disabled button and unsupported checkbox are rejected");
    const auto after = userState();
    check(before.valid && after.valid && before.cursor.x == after.cursor.x && before.cursor.y == after.cursor.y &&
          before.foreground == after.foreground && before.focus == after.focus && before.capture == after.capture,
          "user cursor, foreground window, focus and capture are unchanged");
    check(fixture.selectedClicks == 1 && fixture.decoyClicks == 0, "no delivery to the decoy or retry of the action");

    const auto start = std::chrono::steady_clock::now();
    const auto timeout = windowPointerClick({fixture.root, pid, fixture.slow}, slow);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    check(timeout.status == WindowPointerStatus::DispatchUnconfirmed && fixture.slowClicks == 1 &&
          elapsed < std::chrono::milliseconds(1200),
          "dispatch returns unconfirmed before the deliberately slow handler returns");
    return failures;
}

}  // namespace

int main() {
    if (!SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        std::fprintf(stderr, "Run this probe in a normal interactive Windows desktop.\n");
        return 1;
    }
    Fixture fixture;
    std::promise<bool> ready;
    auto started = ready.get_future();
    std::thread gui(runFixture, std::ref(fixture), std::ref(ready));
    if (!started.get()) {
        gui.join();
        std::fprintf(stderr, "Could not create the owned fixture.\n");
        return 1;
    }
    const int failures = runChecks(fixture);
    PostMessageW(fixture.root, kCloseFixture, 0, 0);
    gui.join();
    return failures ? 1 : 0;
}
