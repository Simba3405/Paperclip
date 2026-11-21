// paperclip/tests/probes/probe_sense.cpp
// Owner: vision-sense. Runnable evidence for the two authoritative perception
// sources:
//   * Windows UI Automation element tree (src/vision/uia_win.cpp)
//   * local OCR engine Windows.Media.Ocr (src/vision/ocr_win.cpp)
//
// SAFETY: every UIA action (Invoke/Toggle/SetValue) targets ONLY the test window
// created by this process (CreateWindowExW). Read-only UIA queries (names,
// bounds, patterns, text) may touch other windows. No SendInput is used.
//
// What it measures/prints:
//   UIA : available, init ms, foreground window title/process/bounds,
//         foreground-window refresh (count + ms), full-desktop refresh
//         (count + ms), find-by-name on our own button + Invoke + WM_COMMAND
//         verification, ElementFromPoint hit test, Value set/get, Toggle,
//         event-subscription smoke test.
//   OCR : available, backend, language, init ms, GDI-generated 1280x720
//         Chinese+English test image, line/word count, first lines + boxes,
//         per-frame time, annotate() round trip.
//
// Exit code 0 = all mandatory assertions passed.

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "paperclip/vision/elements.h"
#include "paperclip/vision/image.h"
#include "paperclip/vision/ocr.h"
#include "paperclip/vision/uia.h"

using namespace pc;

namespace {

using Clock = std::chrono::steady_clock;
Clock::time_point g_start;
double ElapsedMs() {
    return std::chrono::duration<double, std::milli>(Clock::now() - g_start).count();
}

void Log(const char* fmt, ...) {
    char buf[8192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fputs(buf, stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

void SetupConsole() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);
}

struct TestResults {
    bool uiaAvailable = false;
    bool uiaInit = false;
    int fgElements = 0;
    double fgRefreshMs = 0;
    int desktopElements = 0;
    double desktopRefreshMs = 0;
    bool buttonFound = false;
    bool boundsMatch = false;
    bool invokeOk = false;
    bool fromPointOk = false;
    bool valueOk = false;
    bool toggleOk = false;
    bool unicodeNames = false;
    bool ocrAvailable = false;
    bool ocrInit = false;
    double ocrInitMs = 0;
    std::string ocrBackend;
    std::string ocrLanguage;
    int ocrLines = 0;
    int ocrWords = 0;
    int cjkLines = 0;
    double ocrFirstMs = 0;
    double ocrWarmMs = 0;
    bool annotateOk = false;

    bool pass() const {
        return uiaInit && buttonFound && invokeOk && valueOk && toggleOk &&
               fromPointOk && ocrInit && cjkLines > 0;
    }
};
TestResults R;

std::atomic<bool> g_uiReady(false);
std::atomic<bool> g_uiDone(false);
std::atomic<long> g_buttonClicks(0);
std::atomic<long> g_checkToggles(0);
HWND g_hwnd = nullptr;
HWND g_button = nullptr;
HWND g_edit = nullptr;
HWND g_check = nullptr;
HWND g_label = nullptr;
HANDLE g_uiThreadHandle = nullptr;

enum {
    IDC_PROBE_BUTTON = 2001,
    IDC_PROBE_EDIT = 2002,
    IDC_PROBE_CHECK = 2003,
    IDC_PROBE_LABEL = 2004,
};

LRESULT CALLBACK TestWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == IDC_PROBE_BUTTON) g_buttonClicks.fetch_add(1);
            if (id == IDC_PROBE_CHECK) {
                g_checkToggles.fetch_add(1);
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Runs on its own thread (UIA docs recommend querying own UI from another
// thread). Pumps messages so programmatic Invoke() is serviced.
void UiThread() {
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = TestWndProc;
    wc.hInstance = hInst;
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"PaperclipSenseProbeWnd";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);

    g_hwnd = CreateWindowExW(0, L"PaperclipSenseProbeWnd", L"Paperclip Sense Probe (test window)",
                             WS_OVERLAPPEDWINDOW, 120, 120, 640, 480, nullptr, nullptr, hInst,
                             nullptr);
    if (!g_hwnd) {
        g_uiReady.store(true);
        g_uiDone.store(true);
        return;
    }
    g_button = CreateWindowExW(0, L"BUTTON", L"SenseProbeButton",
                               WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 24, 24, 220, 40, g_hwnd,
                               (HMENU)(INT_PTR)IDC_PROBE_BUTTON, hInst, nullptr);
    g_edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"sense-edit-init",
                             WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 24, 84, 300, 30, g_hwnd,
                             (HMENU)(INT_PTR)IDC_PROBE_EDIT, hInst, nullptr);
    g_check = CreateWindowExW(0, L"BUTTON", L"SenseProbeCheck",
                              WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 24, 130, 260, 30, g_hwnd,
                              (HMENU)(INT_PTR)IDC_PROBE_CHECK, hInst, nullptr);
    g_label = CreateWindowExW(0, L"STATIC", L"paperclip sense static label",
                              WS_CHILD | WS_VISIBLE, 24, 175, 340, 26, g_hwnd,
                              (HMENU)(INT_PTR)IDC_PROBE_LABEL, hInst, nullptr);

    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);
    // Bring our own window to the front so the UIA hit test has a deterministic
    // target. This never touches a foreign window and sends no input.
    // Plain SetForegroundWindow() is rejected for a background process (Windows
    // foreground lock), so attach to the current foreground thread first.
    {
        HWND fg = GetForegroundWindow();
        const DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
        const DWORD curThread = GetCurrentThreadId();
        const bool attached =
            fgThread && fgThread != curThread && AttachThreadInput(curThread, fgThread, TRUE);
        ShowWindow(g_hwnd, SW_RESTORE);
        SetWindowPos(g_hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetActiveWindow(g_hwnd);
        SetForegroundWindow(g_hwnd);
        BringWindowToTop(g_hwnd);
        if (attached) AttachThreadInput(curThread, fgThread, FALSE);
    }
    {
        MSG m;
        for (int i = 0; i < 40 && GetForegroundWindow() != g_hwnd; i++) {
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&m);
                DispatchMessageW(&m);
            }
            Sleep(10);
        }
    }
    g_uiReady.store(true);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_uiDone.store(true);
}

bool IsForegroundOurWindow() { return g_hwnd && GetForegroundWindow() == g_hwnd; }

void PrepareDpiAwareness() {
    typedef BOOL(WINAPI * PFN_SetProcessDpiAwarenessContext)(HANDLE);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) return;
    auto fn = (PFN_SetProcessDpiAwarenessContext)GetProcAddress(
        user32, "SetProcessDpiAwarenessContext");
    if (fn) fn((HANDLE)(INT_PTR)-4);  // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
}

// ---------------------------------------------------------------------------
// OCR test image drawn with GDI (Chinese + English text)
// ---------------------------------------------------------------------------
Image MakeOcrTestImage(int w, int h) {
    HDC screen = GetDC(nullptr);
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateDIBSection(mem, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    Image img;
    if (!bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        return img;
    }
    HGDIOBJ oldBmp = SelectObject(mem, bmp);
    RECT rc = {0, 0, w, h};
    HBRUSH white = (HBRUSH)GetStockObject(WHITE_BRUSH);
    FillRect(mem, &rc, white);
    SetBkMode(mem, TRANSPARENT);
    SetTextColor(mem, RGB(0, 0, 0));

    struct Line {
        const wchar_t* text;
        int x, y, px;
        bool bold;
    };
    const Line lines[] = {
        {L"Paperclip 视觉感知测试：中文 OCR 识别", 80, 70, 46, true},
        {L"本地 OCR 引擎探针 第二行：零一二三四五六七八九", 80, 170, 40, false},
        {L"Hello OCR Engine 2026 / English line works", 80, 270, 40, false},
        {L"中文识别结果应当包含这些汉字：保存 取消 设置", 80, 370, 40, false},
    };
    for (const auto& ln : lines) {
        HFONT font = CreateFontW(-ln.px, 0, 0, 0, ln.bold ? FW_BOLD : FW_NORMAL, FALSE, FALSE,
                                 FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                                 L"Microsoft YaHei");
        HGDIOBJ oldFont = font ? SelectObject(mem, font) : nullptr;
        TextOutW(mem, ln.x, ln.y, ln.text, (int)wcslen(ln.text));
        if (oldFont) SelectObject(mem, oldFont);
        if (font) DeleteObject(font);
    }
    GdiFlush();
    img = Image::fromBgra(w, h, (const uint8_t*)bits, w * 4);

    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return img;
}

bool HasCjk(const std::string& utf8) {
    size_t i = 0;
    while (i < utf8.size()) {
        unsigned char c = (unsigned char)utf8[i];
        uint32_t cp = 0;
        int extra = 0;
        if (c < 0x80) {
            i++;
            continue;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            extra = 2;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07;
            extra = 3;
        } else {
            i++;
            continue;
        }
        if (i + (size_t)extra >= utf8.size()) break;
        for (int k = 1; k <= extra; k++)
            cp = (cp << 6) | ((unsigned char)utf8[i + (size_t)k] & 0x3F);
        i += (size_t)extra + 1;
        if (cp >= 0x4E00 && cp <= 0x9FFF) return true;
    }
    return false;
}

std::string Shorten(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t cut = maxBytes;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;
    return s.substr(0, cut) + "...";
}

const Element* FindByText(const std::vector<Element>& elems, const std::string& text) {
    for (const auto& e : elems)
        if (e.text == text) return &e;
    return nullptr;
}

const Element* FindByRole(const std::vector<Element>& elems, Role role) {
    for (const auto& e : elems)
        if (e.role == role) return &e;
    return nullptr;
}

std::string WideToUtf8ForProbe(const wchar_t* w) {
    if (!w || !*w) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return std::string();
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    s.resize((size_t)n - 1);
    return s;
}

}  // namespace

int main() {
    g_start = Clock::now();
    SetupConsole();
    PrepareDpiAwareness();
    const bool skipUia = getenv("PC_PROBE_SKIP_UIA") != nullptr;
    const bool skipOcr = getenv("PC_PROBE_SKIP_OCR") != nullptr;
    const bool skipDesktop = getenv("PC_PROBE_SKIP_DESKTOP") != nullptr;

    Log("================================================================");
    Log(" paperclip probe_sense - UIA + OCR perception evidence");
    Log(" t=%.0fms  screen=%dx%d  skipUia=%d skipOcr=%d", ElapsedMs(),
        GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), skipUia ? 1 : 0,
        skipOcr ? 1 : 0);
    Log("================================================================");

    // Safety watchdog: never leave a test window / hung COM call behind.
    std::thread watchdog([]() {
        for (int i = 0; i < 1200; i++) {
            if (R.ocrInit && R.ocrLines >= 0 && g_uiDone.load()) return;
            if (ElapsedMs() > 118000) {
                Log("[watchdog] probe exceeded 118 s - forcing exit");
                ExitProcess(3);
            }
            Sleep(100);
        }
    });
    watchdog.detach();

    // ------------------------------------------------------------------
    // Test window (own process only)
    // ------------------------------------------------------------------
    g_uiThreadHandle = CreateThread(nullptr, 0, [](void*) -> DWORD {
        UiThread();
        return 0;
    }, nullptr, 0, nullptr);
    for (int i = 0; i < 100 && !g_uiReady.load(); i++) Sleep(20);
    Log("");
    Log("---- test window ----");
    Log(" own window hwnd=%p title=\"Paperclip Sense Probe (test window)\"", (void*)g_hwnd);
    Log(" button/ edit/ checkbox/ label = %p %p %p %p", (void*)g_button, (void*)g_edit,
        (void*)g_check, (void*)g_label);
    Sleep(250);  // let activation settle
    Log(" foreground == own window: %s", IsForegroundOurWindow() ? "yes" : "no");

    // ==================================================================
    // UIA
    // ==================================================================
    Log("");
    Log("================================================================ UIA");
    R.uiaAvailable = UiaModel::available();
    Log("[uia] available=%s", R.uiaAvailable ? "true" : "false");
    bool desktopTimedOut = false;
    UiaModel* uia = new UiaModel();  // heap: leaked if the desktop test must be abandoned
    if (skipUia) {
        Log("[uia] SKIPPED (PC_PROBE_SKIP_UIA set)");
    } else {
    {
        const double t0 = ElapsedMs();
        R.uiaInit = uia->initialize();
        const double ms = ElapsedMs() - t0;
        Log("[uia] initialize=%s initMs=%.2f lastError=\"%s\"", R.uiaInit ? "OK" : "FAIL", ms,
            uia->lastError().c_str());
    }

    if (R.uiaInit) {
        Log("[uia] foreground title=\"%s\" process=\"%s\" bounds=%s",
            uia->foregroundWindowTitle().c_str(), uia->foregroundProcessName().c_str(),
            uia->foregroundWindowBounds().toString().c_str());

        // ---- foreground-window fast path ----
        UiaOptions fgOpt;
        fgOpt.foregroundOnly = true;
        fgOpt.fullDesktop = false;
        fgOpt.maxElements = 2500;
        const double t0 = ElapsedMs();
        R.fgElements = uia->refresh(fgOpt);
        R.fgRefreshMs = ElapsedMs() - t0;
        Log("[uia] refresh(foregroundOnly) elements=%d refreshMs=%.2f lastRefreshMs=%.2f",
            R.fgElements, R.fgRefreshMs, uia->lastRefreshMs());
        {
            int shown = 0;
            for (const auto& e : uia->elements()) {
                if (shown >= 8) break;
                Log("[uia]   %s", e.describe().c_str());
                shown++;
            }
            // Unicode accessible-name evidence (our own controls are ASCII; the
            // foreground window may be the probe itself, so also check the full
            // desktop pass below for non-ASCII names).
        }
        for (const auto& e : uia->elements())
            if (!e.text.empty() && !HasCjk(e.text) && e.text.size() > 0) {
                // non-ASCII detection: any byte >= 0x80
                for (unsigned char c : e.text)
                    if (c >= 0x80) {
                        R.unicodeNames = true;
                        break;
                    }
            }

        // ---- find own button by name, verify bounds, Invoke, verify WM_COMMAND
        const Element* btn = FindByText(uia->elements(), "SenseProbeButton");
        R.buttonFound = btn != nullptr;
        Log("");
        Log("[uia] find-by-name \"SenseProbeButton\": %s", R.buttonFound ? "FOUND" : "NOT FOUND");
        if (btn) {
            Log("[uia]   element: %s", btn->describe().c_str());
            RECT wr = {0, 0, 0, 0};
            GetWindowRect(g_button, &wr);
            const RectI native((int)wr.left, (int)wr.top, (int)(wr.right - wr.left),
                               (int)(wr.bottom - wr.top));
            const RectI uiaRect = btn->screenBounds;
            const int dx = std::abs(uiaRect.x - native.x);
            const int dy = std::abs(uiaRect.y - native.y);
            const int dw = std::abs(uiaRect.w - native.w);
            const int dh = std::abs(uiaRect.h - native.h);
            R.boundsMatch = dx <= 2 && dy <= 2 && dw <= 2 && dh <= 2;
            Log("[uia]   bounds UIA=%s native(GetWindowRect)=%s delta=(%d,%d,%d,%d) -> %s",
                uiaRect.toString().c_str(), native.toString().c_str(), dx, dy, dw, dh,
                R.boundsMatch ? "MATCH" : "MISMATCH");
            const int id = btn->id;
            const long before = g_buttonClicks.load();
            const double ti = ElapsedMs();
            const bool invoked = uia->invoke(id);
            const double invokeMs = ElapsedMs() - ti;
            Sleep(120);  // let WM_COMMAND be dispatched by the UI thread
            const long after = g_buttonClicks.load();
            R.invokeOk = invoked && after > before;
            Log("[uia]   Invoke(%d)=%s invokeMs=%.2f WM_COMMAND count %ld -> %ld -> %s", id,
                invoked ? "true" : "false", invokeMs, before, after,
                R.invokeOk ? "PASS" : "FAIL");
            if (!invoked) Log("[uia]   invoke lastError=\"%s\"", uia->lastError().c_str());

            // ---- ElementFromPoint ----
            const PointI center = native.center();
            if (!IsForegroundOurWindow()) {
                // Deterministic hit test: temporarily raise our own window only.
                SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
                Sleep(120);
            }
            const double tp = ElapsedMs();
            const Element* hit = uia->elementFromPoint(center);
            const double pointMs = ElapsedMs() - tp;
            R.fromPointOk = hit && hit->screenBounds.contains(center);
            // Prefer the button itself as the hit target (most specific).
            const bool hitIsButton = hit && hit->text == "SenseProbeButton";
            Log("[uia] ElementFromPoint(%d,%d) => %s pointMs=%.2f hitButton=%s %s", center.x,
                center.y, hit ? hit->describe().c_str() : "(null)", pointMs,
                hitIsButton ? "yes" : "no", R.fromPointOk ? "PASS" : "FAIL");
            R.fromPointOk = R.fromPointOk && hitIsButton;
            if (!IsForegroundOurWindow()) {
                SetWindowPos(g_hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                             SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            }
        }

        // ---- Value set/get on our own EDIT ----
        uia->refresh(fgOpt);
        const Element* edit = FindByRole(uia->elements(), Role::Edit);
        Log("");
        Log("[uia] value test: %s", edit ? edit->describe().c_str() : "(no Edit element)");
        if (edit) {
            const int id = edit->id;
            const bool setOk = uia->setValue(id, "sense-value-42");
            Sleep(30);
            wchar_t nativeText[256] = {0};
            GetWindowTextW(g_edit, nativeText, 255);
            std::string value;
            const bool getOk = uia->getValue(id, value);
            R.valueOk = setOk && getOk && value == "sense-value-42" &&
                        WideToUtf8ForProbe(nativeText) == "sense-value-42";
            Log("[uia]   setValue=%s getValue=%s value=\"%s\" GetWindowText=\"%ls\" -> %s", 
                setOk ? "true" : "false", getOk ? "true" : "false", value.c_str(), nativeText,
                R.valueOk ? "PASS" : "FAIL");
        }

        // ---- Toggle on our own CHECKBOX ----
        const Element* check = FindByText(uia->elements(), "SenseProbeCheck");
        Log("");
        Log("[uia] toggle test: %s", check ? check->describe().c_str() : "(no checkbox)");
        if (check) {
            const int id = check->id;
            const long before = g_checkToggles.load();
            bool state = false;
            const bool toggleOk = uia->toggle(id, &state);
            Sleep(50);
            const LRESULT bm = SendMessageW(g_check, BM_GETCHECK, 0, 0);
            const long after = g_checkToggles.load();
            R.toggleOk = toggleOk && state && bm == BST_CHECKED && after > before;
            Log("[uia]   toggle=%s stateAfter=%d BM_GETCHECK=%ld WM_COMMAND %ld -> %ld -> %s",
                toggleOk ? "true" : "false", (int)state, (long)bm, before, after,
                R.toggleOk ? "PASS" : "FAIL");
        }

        // ---- incremental cache test: an immediate repeat must not re-walk ----
        {
            const double tc = ElapsedMs();
            const int n2 = uia->refresh(fgOpt);
            const double cacheMs = ElapsedMs() - tc;
            Log("[uia] refresh repeat (300ms cache): elements=%d ms=%.2f", n2, cacheMs);
        }

        // ---- event subscription smoke test (hint-only; verifier re-refreshes) ----
        Log("");
        const bool sub = uia->subscribeChanges();
        Log("[uia] subscribeChanges=%s", sub ? "OK" : "FAIL");
        if (sub) {
            uia->refresh(fgOpt);
            const Element* btn2 = FindByText(uia->elements(), "SenseProbeButton");
            if (btn2) uia->invoke(btn2->id);
            Sleep(150);
            auto changes = uia->pollChanges();
            Log("[uia]   pollChanges after invoke: %zu event(s) (events are hints only)",
                changes.size());
            int shown = 0;
            for (const auto& ev : changes) {
                if (shown++ >= 5) break;
                Log("[uia]   evt id=%d eventId=%u prop=%s t=%.0fms", ev.elementId, ev.eventId,
                    ev.propertyName.c_str(), ev.timestampMs);
            }
            uia->unsubscribeChanges();
        }

        // Reading text from our foreground window document/label via getText is
        // provider dependent; report it as informational.
        uia->refresh(fgOpt);
        const Element* label = FindByText(uia->elements(), "paperclip sense static label");
        if (label) {
            std::string text;
            const bool textOk = uia->getText(label->id, text);
            Log("[uia] getText(static label)=%s text=\"%s\"", textOk ? "OK" : "n/a",
                Shorten(text, 60).c_str());
        }
    }  // end if (R.uiaInit)
    }  // end else (UIA enabled)


    // ==================================================================
    // OCR
    // ==================================================================
    Log("");
    Log("================================================================ OCR");
    if (skipOcr) {
        Log("[ocr] SKIPPED (PC_PROBE_SKIP_OCR set)");
    } else {
    const int imgW = 1280;
    const int imgH = 720;
    Image testImage = MakeOcrTestImage(imgW, imgH);
    Log("[ocr] GDI test image: %dx%d bgra=%s (Chinese + English text)", imgW, imgH,
        testImage.empty() ? "FAILED" : "ok");

    R.ocrAvailable = OcrEngine::available();
    Log("[ocr] available=%s", R.ocrAvailable ? "true" : "false");
    OcrEngine ocr;
    {
        const char* forced = getenv("PC_OCR_BACKEND");
        Log("[ocr] backend override env PC_OCR_BACKEND=%s", forced ? forced : "(none)");
        const double t0 = ElapsedMs();
        R.ocrInit = ocr.initialize();
        R.ocrInitMs = ElapsedMs() - t0;
        R.ocrBackend = ocr.backendName();
        R.ocrLanguage = ocr.language();
        Log("[ocr] initialize=%s initMs=%.2f backend=\"%s\" language=\"%s\" lastError=\"%s\"",
            R.ocrInit ? "OK" : "FAIL", R.ocrInitMs, R.ocrBackend.c_str(),
            R.ocrLanguage.c_str(), ocr.lastError().c_str());
    }

    if (R.ocrInit && !testImage.empty()) {
        OcrOptions opt;
        opt.maxWidth = 1280;  // full-width frame; also exercises the no-scale path
        opt.wordBoxes = true;
        opt.upscaleSmall = true;

        const double t0 = ElapsedMs();
        std::vector<OcrLine> lines = ocr.recognize(testImage, opt);
        R.ocrFirstMs = ElapsedMs() - t0;
        R.ocrLines = (int)lines.size();
        for (const auto& l : lines) {
            R.ocrWords += (int)l.words.size();
            if (HasCjk(l.text)) R.cjkLines++;
        }
        Log("[ocr] recognize #1: lines=%d words=%d cjkLines=%d totalMs=%.2f recognizeMs=%.2f",
            R.ocrLines, R.ocrWords, R.cjkLines, R.ocrFirstMs, ocr.lastRecognizeMs());
        int shown = 0;
        for (const auto& l : lines) {
            if (shown++ >= 5) break;
            std::string wordsPreview;
            for (size_t i = 0; i < l.words.size() && i < 4; i++) {
                if (!wordsPreview.empty()) wordsPreview += ",";
                wordsPreview += "(" + l.words[i].bounds.toString() + ")" + l.words[i].text;
            }
            Log("[ocr]   line[%d] %s text=\"%s\" words=%zu %s", shown - 1,
                l.bounds.toString().c_str(), Shorten(l.text, 100).c_str(), l.words.size(),
                Shorten(wordsPreview, 160).c_str());
        }
        if (lines.empty()) Log("[ocr] lastError=\"%s\"", ocr.lastError().c_str());

        // warm frame timing (median of 2 more runs)
        double warm1 = 0, warm2 = 0;
        std::vector<OcrLine> l2 = ocr.recognize(testImage, opt);
        warm1 = ocr.lastRecognizeMs();
        std::vector<OcrLine> l3 = ocr.recognize(testImage, opt);
        warm2 = ocr.lastRecognizeMs();
        R.ocrWarmMs = (warm1 + warm2) / 2.0;
        Log("[ocr] warm frames: %.2f ms / %.2f ms (backend=%s, %dx%d)", warm1, warm2,
            ocr.backendName().c_str(), imgW, imgH);

        // maxWidth downscale path: 1920-wide input must still map boxes back.
        Image wide = testImage.scaledTo(1920, 1080);
        OcrOptions wideOpt;
        wideOpt.maxWidth = 1280;
        const double t1 = ElapsedMs();
        std::vector<OcrLine> wideLines = ocr.recognize(wide, wideOpt);
        const double wideMs = ElapsedMs() - t1;
        bool wideBoxOk = false;
        if (!wideLines.empty()) {
            const RectI& b = wideLines.front().bounds;
            wideBoxOk = b.x >= 0 && b.y >= 0 && b.right() <= 1920 && b.bottom() <= 1080 &&
                        !b.empty();
        }
        Log("[ocr] 1920x1080 -> maxWidth=1280: lines=%zu ms=%.2f firstBox=%s mappedBack=%s",
            wideLines.size(), wideMs,
            wideLines.empty() ? "(none)" : wideLines.front().bounds.toString().c_str(),
            wideBoxOk ? "PASS" : "FAIL");

        // annotate() round trip
        Snapshot snap;
        snap.frame = testImage;
        snap.screenOrigin = RectI(0, 0, 0, 0);
        snap.screenW = imgW;
        snap.screenH = imgH;
        ocr.annotate(snap, opt);
        R.annotateOk = (int)snap.ocrLines.size() > 0;
        Log("[ocr] annotate(): snapshot.ocrLines=%zu ocrMs=%.2f -> %s", snap.ocrLines.size(),
            snap.ocrMs, R.annotateOk ? "PASS" : "FAIL");

        // small crop upscale path (UI text bias)
        Image crop = testImage.crop(RectI(60, 50, 560, 120));
        OcrOptions cropOpt;
        cropOpt.maxWidth = 1600;
        cropOpt.upscaleSmall = true;
        std::vector<OcrLine> cropLines = ocr.recognize(crop, cropOpt);
        bool cropBoxOk = false;
        for (const auto& l : cropLines) {
            if (!l.bounds.empty() && l.bounds.right() <= crop.width() &&
                l.bounds.bottom() <= crop.height())
                cropBoxOk = true;
        }
        Log("[ocr] crop 560x120 (2x upscale): lines=%zu boxesInsideCrop=%s ms=%.2f",
            cropLines.size(), cropBoxOk ? "PASS" : "FAIL", ocr.lastRecognizeMs());
        ocr.shutdown();
    }
    // ---- full desktop refresh: LAST UIA test, hard-timeout bounded ----
    // A cold Chromium/Electron accessibility tree (or a busy game window) can
    // make the first desktop-wide walk take seconds; the probe must still finish.
    if (!skipUia && R.uiaInit && !skipDesktop) {
        struct DesktopJob {
            UiaModel* model = nullptr;
            std::atomic<bool> done{false};
            int count = -1;
            double ms = 0;
        };
        auto* job = new DesktopJob();
        job->model = uia;
        std::thread([job]() {
            UiaOptions fullOpt;
            fullOpt.fullDesktop = true;
            fullOpt.foregroundOnly = false;
            fullOpt.maxElements = 4000;
            const double td = ElapsedMs();
            job->count = job->model->refresh(fullOpt);
            job->ms = ElapsedMs() - td;
            job->done.store(true);
        }).detach();
        const int kTimeoutMs = 15000;
        const DWORD startTick = GetTickCount();
        while (!job->done.load() && (DWORD)(GetTickCount() - startTick) < (DWORD)kTimeoutMs)
            Sleep(10);
        Log("");
        if (job->done.load()) {
            R.desktopElements = job->count;
            R.desktopRefreshMs = job->ms;
            Log("[uia] refresh(fullDesktop) elements=%d refreshMs=%.2f lastRefreshMs=%.2f",
                R.desktopElements, R.desktopRefreshMs, uia->lastRefreshMs());
            for (const auto& e : uia->elements()) {
                if (e.text.empty()) continue;
                bool nonAscii = false;
                for (unsigned char c : e.text)
                    if (c >= 0x80) nonAscii = true;
                if (nonAscii) {
                    R.unicodeNames = true;
                    Log("[uia]   unicode name example: %s", e.describe().c_str());
                    break;
                }
            }
            delete job;
        } else {
            desktopTimedOut = true;
            R.desktopElements = -1;
            Log("[uia] refresh(fullDesktop): TIMEOUT > %d ms (large/cold a11y tree; this is why "
                "the engine only uses foregroundOnly). Background scan left running.",
                kTimeoutMs);
        }
    }

    if (R.uiaInit && !skipUia) {
        if (!desktopTimedOut) {
            uia->shutdown();
            delete uia;
        } else {
            Log("[uia] UiaModel intentionally leaked (background desktop scan owns it)");
        }
    } else {
        delete uia;
    }

    }  // end "OCR enabled"

    // ------------------------------------------------------------------
    // Cleanup
    // ------------------------------------------------------------------
    if (g_hwnd) PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    for (int i = 0; i < 100 && !g_uiDone.load(); i++) Sleep(20);
    if (g_uiDone.load()) {
        if (g_uiThreadHandle) WaitForSingleObject(g_uiThreadHandle, 2000);
    } else {
        Log("[warn] UI thread did not exit cleanly");
    }
    if (g_uiThreadHandle) CloseHandle(g_uiThreadHandle);

    // ------------------------------------------------------------------
    // Summary
    // ------------------------------------------------------------------
    Log("");
    Log("================================================================");
    Log(" SUMMARY");
    Log("================================================================");
    Log(" [UIA] available=%s init=%s fgElems=%d fgMs=%.2f desktopElems=%d desktopMs=%.2f",
        R.uiaAvailable ? "y" : "n", R.uiaInit ? "PASS" : "FAIL", R.fgElements, R.fgRefreshMs,
        R.desktopElements, R.desktopRefreshMs);
    Log(" [UIA] button found=%s boundsMatch=%s invokeWM_COMMAND=%s elementFromPoint=%s",
        R.buttonFound ? "PASS" : "FAIL", R.boundsMatch ? "PASS" : "FAIL",
        R.invokeOk ? "PASS" : "FAIL", R.fromPointOk ? "PASS" : "FAIL");
    Log(" [UIA] setValue/getValue=%s toggle=%s unicodeNames=%s",
        R.valueOk ? "PASS" : "FAIL", R.toggleOk ? "PASS" : "FAIL",
        R.unicodeNames ? "yes" : "no");
    Log(" [OCR] available=%s init=%s backend=%s language=%s", R.ocrAvailable ? "y" : "n",
        R.ocrInit ? "PASS" : "FAIL", R.ocrBackend.c_str(), R.ocrLanguage.c_str());
    Log(" [OCR] lines=%d words=%d cjkLines=%d firstMs=%.2f warmMs=%.2f annotate=%s",
        R.ocrLines, R.ocrWords, R.cjkLines, R.ocrFirstMs, R.ocrWarmMs,
        R.annotateOk ? "PASS" : "FAIL");
    Log(" [OCR] assertion (>=1 Chinese line): %s", R.cjkLines > 0 ? "PASS" : "FAIL");
    Log("");
    const bool pass = R.pass();
    Log(" RESULT: %s", pass ? "PASS" : "FAIL");
    Log("================================================================");
    return pass ? 0 : 1;
}
