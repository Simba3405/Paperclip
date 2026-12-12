// paperclip/apps/paperclip_uitarget.cpp
// A self-contained Win32 "target application" used by the end-to-end benchmark.
//
// Paperclip drives THIS process the way it would drive any real application:
// capture its screen, read its accessibility tree, click its buttons and type
// into its edits. Every UI event is written to `UserData/uitarget_events.log`
// so the benchmark can prove the actions really reached the application.
//
// It never talks to the engine - it is just the "victim" app.
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <string>

#include "paperclip/core/util.h"

namespace {

constexpr int kIdSave = 2001;
constexpr int kIdCancel = 2002;
constexpr int kIdSettings = 2003;
constexpr int kIdUserEdit = 2010;
constexpr int kIdPassEdit = 2011;
constexpr int kIdList = 2020;

HWND g_main = nullptr;
std::atomic<int> g_total{0};

std::string eventLogPath() { return pc::resolveAppPath("UserData/uitarget_events.log"); }
std::string readyPath() { return pc::resolveAppPath("UserData/uitarget_ready"); }
std::string stopPath() { return pc::resolveAppPath("UserData/uitarget_stop"); }

void logEvent(const std::string& line) {
    pc::appendTextFile(eventLogPath(), line + "\n");
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            const int hi = HIWORD(wp);
            g_total++;
            char buf[160];
            switch (id) {
                case kIdSave:
                    snprintf(buf, sizeof(buf), "click save total=%d", g_total.load());
                    break;
                case kIdCancel:
                    snprintf(buf, sizeof(buf), "click cancel total=%d", g_total.load());
                    break;
                case kIdSettings:
                    snprintf(buf, sizeof(buf), "click settings total=%d", g_total.load());
                    break;
                case kIdUserEdit:
                case kIdPassEdit: {
                    if (hi == EN_CHANGE) {
                        wchar_t text[256] = {0};
                        GetWindowTextW(GetDlgItem(hwnd, id), text, 255);
                        snprintf(buf, sizeof(buf), "edit %d text=%ls", id, text);
                        break;
                    }
                    snprintf(buf, sizeof(buf), "command id=%d code=%d total=%d", id, hi, g_total.load());
                    break;
                }
                default:
                    snprintf(buf, sizeof(buf), "command id=%d code=%d total=%d", id, hi, g_total.load());
                    break;
            }
            logEvent(buf);
            SetWindowTextW(hwnd, (L"Paperclip UITarget - events: " + std::to_wstring(g_total.load())).c_str());
            return 0;
        }
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool createWindow() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"PaperclipUITarget";
    RegisterClassExW(&wc);

    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int w = 640, h = 500;
    const int x = work.left + (work.right - work.left - w) / 2;
    const int y = work.top + (work.bottom - work.top - h) / 2;
    g_main = CreateWindowExW(WS_EX_APPWINDOW | WS_EX_TOPMOST, wc.lpszClassName, L"Paperclip UITarget",
                             WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, x, y, w, h,
                             nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_main) return false;

    CreateWindowExW(0, L"STATIC", L"账户登录", WS_CHILD | WS_VISIBLE | SS_CENTER, (w - 200) / 2, 14,
                    200, 28, g_main, nullptr, wc.hInstance, nullptr);
    CreateWindowExW(0, L"STATIC", L"用户名", WS_CHILD | WS_VISIBLE, 24, 62, 80, 22, g_main, nullptr,
                    wc.hInstance, nullptr);
    CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                    118, 60, 320, 28, g_main, (HMENU)(INT_PTR)kIdUserEdit, wc.hInstance, nullptr);
    CreateWindowExW(0, L"STATIC", L"密码", WS_CHILD | WS_VISIBLE, 24, 104, 80, 22, g_main, nullptr,
                    wc.hInstance, nullptr);
    CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_PASSWORD,
                    118, 102, 320, 28, g_main, (HMENU)(INT_PTR)kIdPassEdit, wc.hInstance, nullptr);

    CreateWindowExW(0, L"BUTTON", L"保存", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 118, 152,
                    110, 36, g_main, (HMENU)(INT_PTR)kIdSave, wc.hInstance, nullptr);
    CreateWindowExW(0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 238, 152,
                    110, 36, g_main, (HMENU)(INT_PTR)kIdCancel, wc.hInstance, nullptr);
    CreateWindowExW(0, L"BUTTON", L"设置", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 358, 152,
                    110, 36, g_main, (HMENU)(INT_PTR)kIdSettings, wc.hInstance, nullptr);

    CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY,
                    24, 206, 580, 220, g_main, (HMENU)(INT_PTR)kIdList, wc.hInstance, nullptr);
    HWND list = GetDlgItem(g_main, kIdList);
    if (list) {
        const wchar_t* items[] = {L"最近文件", L"下载", L"图片", L"文档", L"回收站"};
        for (auto item : items) SendMessageW(list, LB_ADDSTRING, 0, (LPARAM)item);
    }

    ShowWindow(g_main, SW_SHOW);
    SetForegroundWindow(g_main);
    UpdateWindow(g_main);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    // Hide our own console window: otherwise it steals the foreground from the
    // GUI window and UI-automation tests end up inspecting the console instead.
    if (HWND con = GetConsoleWindow()) ShowWindow(con, SW_HIDE);
    pc::ensureDir("UserData");
    // Fresh session: clear markers from a previous run.
    pc::deleteIfExists(eventLogPath());
    pc::deleteIfExists(readyPath());
    pc::deleteIfExists(stopPath());

    if (!createWindow()) {
        pc::writeTextFile(readyPath(), "failed");
        return 2;
    }
    pc::writeTextFile(readyPath(), "ready");
    logEvent("ready");

    const DWORD start = GetTickCount();
    MSG msg;
    bool running = true;
    while (running) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                running = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        // Auto-exit: benchmark finished (stop marker) or a hard 120s timeout.
        if (pc::fileExists(stopPath())) break;
        if (GetTickCount() - start > 120000) break;
        Sleep(10);
    }
    if (g_main) DestroyWindow(g_main);
    logEvent("exit");
    return 0;
}
