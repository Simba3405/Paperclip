// Direct input injection probe: verifies platform::input against the target app.
#include <windows.h>

#include <cstdio>
#include <string>

#include "paperclip/core/util.h"
#include "paperclip/platform/input.h"
#include "paperclip/platform/screen.h"

using namespace pc;

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    platform::enableDpiAwareness();
    auto windows = platform::listWindows();
    void* target = nullptr;
    for (auto& w : windows)
        if (w.title == "Paperclip UITarget") target = w.hwnd;
    if (!target) {
        printf("[FAIL] target window not found\n");
        return 2;
    }
    platform::activateWindow(target);
    sleepMs(300);
    HWND fg = GetForegroundWindow();
    printf("foreground=%p target=%p match=%d\n", (void*)fg, target, (int)(fg == (HWND)target));
    printf("cursor before: (%d,%d)\n", platform::getCursorPos().x, platform::getCursorPos().y);

    const int x = argc > 1 ? atoi(argv[1]) : 816;
    const int y = argc > 2 ? atoi(argv[2]) : 466;

    printf("-- mouseMoveAbs(%d,%d)\n", x, y);
    platform::mouseMoveAbs(x, y);
    sleepMs(100);
    PointI after = platform::getCursorPos();
    printf("cursor after move: (%d,%d) expected (%d,%d)\n", after.x, after.y, x, y);

    printf("-- mouseClick(Left)\n");
    platform::mouseClick(platform::MouseButton::Left);
    sleepMs(300);
    printf("event log: \"%s\"\n", trim(replaceAll(readTextFile(resolveAppPath("UserData/uitarget_events.log")), "\n", " | ")).c_str());

    printf("-- mouseClickSmooth(%d,%d)\n", x, y);
    // Move away first so the smooth path has a real trajectory.
    platform::mouseMoveAbs(100, 100);
    sleepMs(100);
    platform::mouseClickSmooth(x, y, platform::MouseButton::Left, 1, 40);
    sleepMs(300);
    printf("event log: \"%s\"\n", trim(replaceAll(readTextFile(resolveAppPath("UserData/uitarget_events.log")), "\n", " | ")).c_str());

    printf("-- type into edit test\n");
    {
        platform::mouseMoveAbs(921, 370);
        sleepMs(80);
        platform::mouseClick(platform::MouseButton::Left);
        sleepMs(200);
        platform::keyPressCombo("ctrl+a");
        sleepMs(60);
        platform::keyPressCombo("delete");
        sleepMs(60);
        printf("typing...\n");
        platform::typeUnicode("hello_paperclip", 6);
        sleepMs(400);
        // read back via EnumChildWindows cross-process GetWindowTextW
        struct Ctx { int idx; int found; std::string text; } ctx{0, 0, ""};
        EnumChildWindows((HWND)target, [](HWND child, LPARAM lp) -> BOOL {
            Ctx* c = (Ctx*)lp;
            wchar_t cls[64] = {0};
            GetClassNameW(child, cls, 63);
            if (_wcsicmp(cls, L"Edit") == 0) {
                if (c->found == c->idx) {
                    wchar_t buf[256] = {0};
                    GetWindowTextW(child, buf, 255);
                    c->text = wideToUtf8(buf);
                    return FALSE;
                }
                c->found++;
            }
            return TRUE;
        }, (LPARAM)&ctx);
        printf("edit[0] content now: \"%s\"\n", ctx.text.c_str());
        printf("event log: \"%s\"\n", trim(replaceAll(readTextFile(resolveAppPath("UserData/uitarget_events.log")), "\n", " | ")).c_str());
    }
    printf("-- SendInput raw absolute test\n");
    {
        int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
        INPUT in[3] = {};
        in[0].type = INPUT_MOUSE;
        in[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE;
        in[0].mi.dx = (LONG)(x * 65535.0 / (sw - 1));
        in[0].mi.dy = (LONG)(y * 65535.0 / (sh - 1));
        in[1].type = INPUT_MOUSE;
        in[1].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
        in[2].type = INPUT_MOUSE;
        in[2].mi.dwFlags = MOUSEEVENTF_LEFTUP;
        UINT sent = SendInput(3, in, sizeof(INPUT));
        printf("SendInput sent=%u err=%lu\n", (unsigned)sent, (unsigned long)GetLastError());
        sleepMs(300);
        printf("event log: \"%s\"\n", trim(replaceAll(readTextFile(resolveAppPath("UserData/uitarget_events.log")), "\n", " | ")).c_str());
    }
    return 0;
}
