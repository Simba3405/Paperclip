// paperclip/tests/probes/probe_uia_selfhost.cpp
// Why does a UIA refresh of a window owned by *this* process hang? Prints a
// progress trace (flushed) so a stall is attributable to a specific stage.
// Build (manual, not part of CMake):
//   g++ -std=c++17 -O2 -DJSON_NOEXCEPTION=1 -DNOMINMAX -DUNICODE -D_UNICODE
//       -D_WIN32_WINNT=0x0A00 -finput-charset=UTF-8 -fexec-charset=UTF-8
//       -Iinclude -Ithird_party/stb -Ithird_party/json -Ithird_party/curl/include
//       -Ithird_party/sqlite tests/probes/probe_uia_selfhost.cpp -o probe_uia_selfhost.exe
//       -Lbuild-w3/lib -lpc_vision ... (see probe_uia_bench.cpp for the full link list)
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <thread>

#include "paperclip/vision/uia.h"

using namespace pc;

static void step(const char* what) {
    std::printf("[%7.1fms] %s\n", (double)GetTickCount64(), what);
    std::fflush(stdout);
}

namespace {
std::atomic<bool> g_ready{false};
HWND g_hwnd = nullptr;
HWND g_btn = nullptr;
HWND g_parked = nullptr;
HWND g_edits[2] = {nullptr, nullptr};

DWORD WINAPI hostThread(LPVOID) {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = inst;
    wc.lpszClassName = L"PcUiaSelfHost";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);
    g_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"PcUiaSelfHost", L"PC self host",
                             WS_OVERLAPPEDWINDOW, 60, 60, 460, 300, nullptr, nullptr, inst, nullptr);
    if (g_hwnd) {
        g_btn = CreateWindowExW(0, L"Button", L"PC TEST BUTTON", WS_CHILD | WS_VISIBLE,
                                12, 12, 170, 30, g_hwnd, (HMENU)(INT_PTR)101, inst, nullptr);
        g_edits[0] = CreateWindowExW(0, L"Edit", L"plain", WS_CHILD | WS_VISIBLE | WS_BORDER,
                                     12, 56, 220, 26, g_hwnd, (HMENU)(INT_PTR)102, inst, nullptr);
        g_edits[1] = CreateWindowExW(0, L"Edit", L"secret",
                                     WS_CHILD | WS_VISIBLE | WS_BORDER | ES_PASSWORD, 12, 92, 220,
                                     26, g_hwnd, (HMENU)(INT_PTR)103, inst, nullptr);
        g_parked = CreateWindowExW(0, L"Button", L"PC PARKED", WS_CHILD | BS_PUSHBUTTON,
                                   12, 8000, 170, 30, g_hwnd, (HMENU)(INT_PTR)104, inst, nullptr);
        ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
        UpdateWindow(g_hwnd);
    }
    g_ready = true;
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
}  // namespace

int main(int argc, char** argv) {
    const bool useThread = !(argc > 1 && std::string(argv[1]) == "mainthread");
    char bufUnused[128] = {0};
    step("start");
    // control experiment: the test binary's main thread usually already owns an
    // STA (shell/clipboard tests), which is exactly what pc_tests.exe looks like.
    if (argc > 1 && std::string(argv[1]) == "apt") {
        const HRESULT hrApt = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        std::snprintf(bufUnused, sizeof(bufUnused), "CoInitializeEx(STA) hr=0x%08lX",
                      (unsigned long)hrApt);
        step(bufUnused);
    }
    if (useThread) {
        CreateThread(nullptr, 0, hostThread, nullptr, 0, nullptr);
        for (int i = 0; i < 500 && !g_ready.load(); ++i) Sleep(10);
    } else {
        // control experiment: window owned by the thread that will call UIA
        hostThread(nullptr);
    }
    step("host ready");
    if (!g_hwnd) {
        step("no window");
        return 2;
    }
    // control experiment: run the whole UIA client side on its own MTA thread
    if (argc > 1 && std::string(argv[1]) == "mta") {
        UiaOptions opts;
        opts.fullDesktop = false;
        opts.foregroundOnly = true;
        opts.includeOffscreen = false;
        opts.targetHwnd = g_hwnd;
        opts.bypassSnapshotCache = true;
        std::thread worker([opts] {
            UiaModel uia;
            step("mta: uia.initialize()");
            const bool ok = uia.initialize();
            step(ok ? "mta: initialize OK" : "mta: initialize FAILED");
            const int n = uia.refresh(opts);
            char b[128];
            std::snprintf(b, sizeof(b), "mta: refresh done n=%d last=%0.1fms", n,
                          uia.lastRefreshMs());
            step(b);
        });
        worker.join();
        step("mta: done");
        return 0;
    }
    UiaModel uia;
    step("uia.initialize()");
    const bool ok = uia.initialize();
    step(ok ? "initialize OK" : "initialize FAILED");
    UiaOptions opts;
    opts.fullDesktop = false;
    opts.foregroundOnly = true;
    opts.includeOffscreen = false;
    opts.targetHwnd = g_hwnd;
    opts.bypassSnapshotCache = true;
    step("refresh(narrow) begin");
    const int n1 = uia.refresh(opts);
    char buf[128];
    std::snprintf(buf, sizeof(buf), "refresh(narrow) done n=%d last=%0.1fms", n1, uia.lastRefreshMs());
    step(buf);
    opts.includeOffscreen = true;
    step("refresh(wide) begin");
    const int n2 = uia.refresh(opts);
    std::snprintf(buf, sizeof(buf), "refresh(wide) done n=%d last=%0.1fms", n2, uia.lastRefreshMs());
    step(buf);
    std::printf("err=\"%s\"\n", uia.lastError().c_str());
    std::fflush(stdout);
    return 0;
}
