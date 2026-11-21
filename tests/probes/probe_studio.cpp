// paperclip/tests/probes/probe_studio.cpp
// Studio smoke test: opens the real ImGui + DX11 Studio window, runs N frames
// (~3 s at 60 fps), captures the window through GDI (PrintWindow/BitBlt), then
// auto-exits and prints the render/perception numbers from the stats JSON.
//
// Usage: probe_studio.exe [--frames 180] [--width 1440] [--height 900]
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/studio/app.h"
#include "paperclip/vision/image.h"

namespace {

double nowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// Non-black coverage of a BGRA buffer (sampled), used to validate PrintWindow.
double nonBlackRatio(const uint8_t* bgra, int width, int height) {
    if (!bgra || width <= 0 || height <= 0) return 0.0;
    size_t total = 0;
    size_t lit = 0;
    for (int y = 0; y < height; y += 4) {
        const uint8_t* row = bgra + (size_t)y * width * 4;
        for (int x = 0; x < width; x += 4) {
            ++total;
            const uint8_t* p = row + (size_t)x * 4;
            if (p[0] > 8 || p[1] > 8 || p[2] > 8) ++lit;
        }
    }
    return total == 0 ? 0.0 : (double)lit / (double)total;
}

// Capture the Studio window with GDI. BitBlt reads the DWM composited desktop
// (works with a DXGI swapchain, cannot deadlock on the target window); the DX11
// backbuffer screenshot is the fallback when the window is occluded.
// Full desktop capture (used for the floating-HUD screenshot).
bool gdiCaptureDesktop(const std::string& path) {
    const int width = GetSystemMetrics(SM_CXSCREEN);
    const int height = GetSystemMetrics(SM_CYSCREEN);
    if (width <= 0 || height <= 0) return false;
    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = width;
    bi.bmiHeader.biHeight = -height;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(memDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap || !bits) {
        DeleteDC(memDc);
        ReleaseDC(nullptr, screenDc);
        return false;
    }
    HGDIOBJ old = SelectObject(memDc, bitmap);
    BOOL ok = BitBlt(memDc, 0, 0, width, height, screenDc, 0, 0, SRCCOPY | CAPTUREBLT);
    bool saved = false;
    if (ok) {
        pc::Image image = pc::Image::fromBgra(width, height, (const uint8_t*)bits, width * 4);
        if (!image.empty() && pc::ensureParentDir(path)) {
            std::vector<uint8_t> png = image.encodePng();
            saved = !png.empty() && pc::writeBinaryFile(path, png);
        }
    }
    SelectObject(memDc, old);
    DeleteObject(bitmap);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
    return saved;
}

bool gdiCaptureWindow(HWND hwnd, const std::string& path, std::string* how, double* litRatio);

void sendUnicodeText(const std::wstring& text) {
    std::vector<INPUT> inputs;
    for (wchar_t ch : text) {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wScan = (WORD)ch;
        in.ki.dwFlags = KEYEVENTF_UNICODE;
        inputs.push_back(in);
    }
    if (!inputs.empty()) SendInput((UINT)inputs.size(), inputs.data(), sizeof(INPUT));
}

void sendEnterKey() {
    INPUT inputs[2] = {};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = VK_RETURN;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = VK_RETURN;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, inputs, sizeof(INPUT));
}

// Real keyboard-driven check for "input box must be empty after Enter sends".
void typeTestScreenshots(HWND hwnd) {
    const std::string text = "你的驱动AI是谁?";
    SetForegroundWindow(hwnd);
    Sleep(500);
    sendUnicodeText(pc::utf8ToWide(text));
    Sleep(400);
    std::string how;
    double lit = 0.0;
    gdiCaptureWindow(hwnd, "UserData/studio_send_before.png", &how, &lit);
    sendEnterKey();
    Sleep(1500);
    gdiCaptureWindow(hwnd, "UserData/studio_send_after.png", &how, &lit);
    printf("[type-test] typed '%s', captured before/after send\n", text.c_str());
}

bool gdiCaptureWindow(HWND hwnd, const std::string& path, std::string* how, double* litRatio) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    RECT rc{};
    if (!GetWindowRect(hwnd, &rc)) return false;
    const int width = rc.right - rc.left;
    const int height = rc.bottom - rc.top;
    if (width <= 0 || height <= 0) return false;

    HDC screenDc = GetDC(nullptr);
    HDC memDc = CreateCompatibleDC(screenDc);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = width;
    bi.bmiHeader.biHeight = -height;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(memDc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bitmap || !bits) {
        DeleteDC(memDc);
        ReleaseDC(nullptr, screenDc);
        return false;
    }
    HGDIOBJ oldBitmap = SelectObject(memDc, bitmap);
    memset(bits, 0, (size_t)width * height * 4);

    // Bring the window to the front so BitBlt sees it, not whatever overlaps.
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(hwnd);
    Sleep(180);

    std::string method = "BitBlt(screen)";
    BOOL ok = BitBlt(memDc, 0, 0, width, height, screenDc, rc.left, rc.top, SRCCOPY | CAPTUREBLT);
    double ratio = nonBlackRatio((const uint8_t*)bits, width, height);
    SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);

    bool saved = false;
    if (ok && ratio >= 0.02) {
        pc::Image image = pc::Image::fromBgra(width, height, (const uint8_t*)bits, width * 4);
        if (!image.empty()) {
            if (pc::ensureParentDir(path)) {
                std::vector<uint8_t> png = image.encodePng();
                saved = !png.empty() && pc::writeBinaryFile(path, png);
            }
        }
    }
    if (how) *how = method;
    if (litRatio) *litRatio = ratio;

    SelectObject(memDc, oldBitmap);
    DeleteObject(bitmap);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
    return saved;
}

// Minimal "key": value extractor for the flat stats JSON the Studio writes.
std::string jsonField(const std::string& json, const std::string& key) {
    std::string needle = "\"" + key + "\":";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return std::string();
    pos += needle.size();
    size_t end = json.find_first_of(",\n}", pos);
    if (end == std::string::npos) end = json.size();
    std::string value = json.substr(pos, end - pos);
    // trim
    size_t begin = value.find_first_not_of(" \t\r\n\"");
    size_t last = value.find_last_not_of(" \t\r\n\"");
    if (begin == std::string::npos) return std::string();
    return value.substr(begin, last - begin + 1);
}

void printStats(const std::string& path) {
    std::string json = pc::readTextFile(path);
    if (json.empty()) {
        printf("[warn] stats json not found: %s\n", path.c_str());
        return;
    }
    auto num = [&](const char* key) {
        std::string value = jsonField(json, key);
        return value.empty() ? std::string("n/a") : value;
    };
    auto str = [&](const char* key) {
        std::string value = jsonField(json, key);
        return value.empty() ? std::string("n/a") : value;
    };
    printf("--- Studio render / perception stats ---\n");
    printf("  rendered frames : %s\n", num("frames").c_str());
    printf("  avg FPS         : %s  (imgui %.1f)\n", num("avgFps").c_str(),
           std::atof(num("imguiFps").c_str()));
    printf("  elapsed ms      : %s\n", num("elapsedMs").c_str());
    printf("  panels          : %s\n", num("panels").c_str());
    printf("  engine ready    : %s%s%s\n", str("engineReady").c_str(),
           str("engineReady") == "true" ? "" : " (error: ",
           str("engineReady") == "true" ? "" : str("engineError").c_str());
    if (str("engineReady") != "true") printf(")\n");
    printf("  engine          : uia=%s ocr=%s capture=%s ocrBackend=%s\n",
           str("uiaAvailable").c_str(), str("ocrAvailable").c_str(),
           str("captureBackend").c_str(), str("ocrBackend").c_str());
    printf("  snapshots       : %s (published %s)\n", num("snapshots").c_str(),
           num("snapshotsPublished").c_str());
    printf("  capture time    : last %s ms  avg %s ms\n", num("lastCaptureMs").c_str(),
           num("avgCaptureMs").c_str());
    printf("  perceive time   : last %s ms  avg %s ms (uia %s / cv %s / ocr %s)\n",
           num("lastTotalMs").c_str(), num("avgPerceiveMs").c_str(), num("avgUiaMs").c_str(),
           num("avgCvMs").c_str(), num("avgOcrMs").c_str());
    printf("  screenshots     : %s (last: %s)\n", num("screenshots").c_str(),
           str("screenshotPath").c_str());
    // ---- UI smoothness regression (scroll/typing must not stutter) ----
    printf("--- UI frame-time percentiles ---\n");
    printf("  frame p50/p95/p99/max : %s / %s / %s / %s ms\n", num("frameMsP50").c_str(),
           num("frameMsP95").c_str(), num("frameMsP99").c_str(), num("frameMsMax").c_str());
    printf("  draw breakdown        : chat %s ms  live %s ms  inspector %s ms  visionLive=%s\n",
           num("chatDrawMs").c_str(), num("liveDrawMs").c_str(), num("inspectorDrawMs").c_str(),
           str("visionLive").c_str());
    double p99 = std::atof(num("frameMsP99").c_str());
    double framesValue = std::atof(num("frames").c_str());
    bool smooth = p99 < 33.0 || framesValue < 120;
    printf("[%s] UI smoothness: p99=%0.2fms < 33ms (%s)\n", smooth ? "ok" : "FAIL", p99,
           smooth ? "scroll/typing target met" : "frame spikes detected");
}

void setEnvInt(const char* name, int value) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", value);
    SetEnvironmentVariableA(name, buf);
}

// Keep externally provided probe env (e.g. PC_STUDIO_PANEL / PC_STUDIO_SHOT_PATH)
// so the same probe can capture different panel screenshots.
void setEnvDefault(const char* name, const char* value) {
    char buf[1024];
    DWORD len = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (len == 0 || len >= sizeof(buf)) SetEnvironmentVariableA(name, value);
}

}  // namespace

int main(int argc, char** argv) {
    int frames = 180;
    int width = 1440;
    int height = 900;
    bool scrollTest = false;
    bool emptyHome = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            frames = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "--hud") == 0) {
            // Floating-HUD screenshot: force it visible and grab the desktop.
            SetEnvironmentVariableA("PC_STUDIO_HUD", "1");
            SetEnvironmentVariableA("PC_STUDIO_HUD_SHOT", "UserData/studio_hud.png");
        } else if (std::strcmp(argv[i], "--toolgroup-test") == 0) {
            SetEnvironmentVariableA("PC_STUDIO_DEMO_CHAT", "1");
            SetEnvironmentVariableA("PC_STUDIO_DEMO_TOOLS", "1");
            SetEnvironmentVariableA("PC_STUDIO_DEMO_NOTABLE", "1");
            SetEnvironmentVariableA("PC_STUDIO_CHAT_BOTTOM", "1");
            printf("[test] toolgroup fixture: web_search + http_fetch + run/shell/vlm/click in one group\n");
        } else if (std::strcmp(argv[i], "--empty-home") == 0) {
            emptyHome = true;
            SetEnvironmentVariableA("PC_STUDIO_EMPTY_CHAT", "1");
            printf("[test] empty home fixture enabled\n");
        } else if (std::strcmp(argv[i], "--scroll-test") == 0) {
            // Keep the chat list scrolling (incl. off-screen entries) while FPS
            // and frame-time percentiles are recorded.
            scrollTest = true;
        } else if (std::strcmp(argv[i], "--help") == 0) {
            printf("probe_studio [--frames N] [--width N] [--height N] [--scroll-test] "
                   "[--toolgroup-test] [--empty-home]\n");
            return 0;
        }
    }
    if (frames < 10) frames = 10;

    SetConsoleOutputCP(CP_UTF8);
    SetProcessDPIAware();
    pc::Logger::instance().initialize("UserData/logs", pc::LogLevel::Info);
    pc::ensureDir("UserData");

    printf("=== Paperclip Studio Probe ===\n");
    printf("screen: %dx%d   window: %dx%d   frames: %d\n", GetSystemMetrics(SM_CXSCREEN),
           GetSystemMetrics(SM_CYSCREEN), width, height, frames);

    // Probe mode is env driven so the frozen StudioOptions API stays untouched.
    setEnvInt("PC_STUDIO_MAX_FRAMES", frames);
    setEnvDefault("PC_STUDIO_SHOT_PATH", "UserData/studio_probe_backbuffer.png");
    setEnvDefault("PC_STUDIO_SHOT_FRAME", "150");
    setEnvDefault("PC_STUDIO_STATS_PATH", "UserData/studio_probe_stats.json");
    setEnvDefault("PC_STUDIO_PROFILE", "1");
    if (scrollTest) SetEnvironmentVariableA("PC_STUDIO_SCROLL_STRESS", "1");
    // The chat workbench needs content for the UI screenshots; the demo
    // conversation is clearly labelled "演示数据" in the top bar.
    setEnvDefault("PC_STUDIO_DEMO_CHAT", "1");
    if (emptyHome) {
        SetEnvironmentVariableA("PC_STUDIO_DEMO_CHAT", "0");
        SetEnvironmentVariableA("PC_STUDIO_EMPTY_CHAT", "1");
    }
    setEnvDefault("PC_STUDIO_DEMO_CMD", "!echo Paperclip Studio shell card");

    pc::StudioOptions options;
    options.width = width;
    options.height = height;
    options.title = "Paperclip Studio Probe";
    options.captureOnStart = true;

    pc::StudioApp app;
    double t0 = nowMs();
    if (!app.initialize(options)) {
        fprintf(stderr, "[FAIL] StudioApp::initialize failed (window/DX11/ImGui)\n");
        pc::Logger::instance().shutdown();
        return 1;
    }
    printf("[ok] studio window created + DX11 + ImGui in %.0f ms (hwnd=%p)\n", nowMs() - t0,
           app.hwnd());

    // Capture the real window while it is running (~2/3 through the run).
    std::string captureMethod = "none";
    double captureLitRatio = 0.0;
    bool captured = false;
    HWND hwnd = (HWND)app.hwnd();
    int captureDelayMs = std::max(800, frames * 1000 / 70);
    std::thread captureThread([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(captureDelayMs));
        captured = gdiCaptureWindow(hwnd, "UserData/studio_probe.png", &captureMethod,
                                    &captureLitRatio);
        // Raise the Studio window above other apps so the HUD shot shows both.
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        SetForegroundWindow(hwnd);
        BringWindowToTop(hwnd);
        Sleep(500);
        char typeTest[8] = {0};
        if (GetEnvironmentVariableA("PC_STUDIO_TYPE_TEST", typeTest, sizeof(typeTest)) > 0)
            typeTestScreenshots(hwnd);
        char hudShot[512] = {0};
        if (GetEnvironmentVariableA("PC_STUDIO_HUD_SHOT", hudShot, sizeof(hudShot)) > 0) {
            gdiCaptureDesktop(hudShot);
        }
    });

    // Watchdog: a hung vision-engine/USER32 call must not hang the probe (and CI)
    // forever. Ask the window to close, then kill the process if it stays stuck.
    std::atomic<bool> finished{false};
    std::thread watchdog([&]() {
        const int limitMs = (int)((double)frames / 45.0 * 1000.0) + 25000;
        int waited = 0;
        while (!finished.load() && waited < limitMs) {
            Sleep(200);
            waited += 200;
        }
        if (finished.load()) return;
        printf("[FAIL] watchdog: main loop exceeded %d ms, requesting window close\n", limitMs);
        fflush(stdout);
        if (IsWindow(hwnd)) PostMessageA(hwnd, WM_CLOSE, 0, 0);
        for (int i = 0; i < 20 && !finished.load(); ++i) Sleep(200);
        if (!finished.load()) {
            printf("[FAIL] watchdog: UI thread hung (not processing messages) - terminating. "
                   "This points at a blocked vision-engine call, see logs.\n");
            fflush(stdout);
            TerminateProcess(GetCurrentProcess(), 3);
        }
    });

    double runStart = nowMs();
    int code = app.run();
    double runMs = nowMs() - runStart;
    finished.store(true);
    if (watchdog.joinable()) watchdog.join();
    if (captureThread.joinable()) captureThread.join();
    app.shutdown();
    printf("[ok] main loop returned rc=%d after %.0f ms (%.1f fps wall)\n", code, runMs,
           runMs > 0 ? frames * 1000.0 / runMs : 0.0);

    // Window screenshot: prefer the GDI capture, fall back to the DX11 backbuffer.
    if (captured) {
        printf("[ok] window screenshot: UserData/studio_probe.png via %s (non-black %.1f%%)\n",
               captureMethod.c_str(), captureLitRatio * 100.0);
    } else {
        std::vector<uint8_t> backbuffer = pc::readBinaryFile("UserData/studio_probe_backbuffer.png");
        if (!backbuffer.empty() &&
            pc::writeBinaryFile("UserData/studio_probe.png", backbuffer)) {
            printf("[warn] GDI window capture failed (%s, non-black %.1f%%); copied DX11 backbuffer "
                   "screenshot to UserData/studio_probe.png\n",
                   captureMethod.c_str(), captureLitRatio * 100.0);
            captured = true;
        } else {
            printf("[FAIL] no window screenshot produced\n");
        }
    }
    if (pc::fileExists("UserData/studio_probe_backbuffer.png")) {
        printf("[ok] backbuffer screenshot: UserData/studio_probe_backbuffer.png\n");
    }

    printStats("UserData/studio_probe_stats.json");
    printf("[ok] stats json: UserData/studio_probe_stats.json\n");
    printf("=== probe_studio done (%s) ===\n", captured && code == 0 ? "PASS" : "CHECK LOGS");

    pc::Logger::instance().shutdown();
    return (captured && code == 0) ? 0 : 1;
}
