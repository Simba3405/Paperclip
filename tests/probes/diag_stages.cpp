// Manual diagnostic probe (not part of CMake): isolates which perception stage
// hangs or is unexpectedly slow. Build:
//   g++ -std=c++17 -O1 -Iinclude diag.cpp <libs> -o diag.exe
#include <windows.h>

#include <cstdio>
#include <string>

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/platform/screen.h"
#include "paperclip/vision/capture.h"
#include "paperclip/vision/cv.h"
#include "paperclip/vision/ocr.h"
#include "paperclip/vision/uia.h"

using namespace pc;

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    platform::enableDpiAwareness();
    bool skipCv = false;
    for (int i = 1; i < argc; i++)
        if (std::string(argv[i]) == "--no-cv") skipCv = true;
    printf("=== stage diagnostic ===\n");
    fflush(stdout);

    // 1) capture
    {
        printf("[1] capture...\n");
        fflush(stdout);
        ScreenCapture cap;
        CaptureConfig cfg;
        bool ok = cap.initialize(cfg);
        printf("    init=%d backend=%s lastErr=%s\n", (int)ok, cap.stats().backendName.c_str(),
               cap.lastError().c_str());
        fflush(stdout);
        for (int i = 0; i < 3; i++) {
            Frame frame;
            double t0 = nowMs();
            bool got = cap.grab(frame, 0);
            printf("    grab[%d]=%d %.1fms %dx%d\n", i, (int)got, nowMs() - t0, frame.image.width(),
                   frame.image.height());
            fflush(stdout);
        }
    }

    // 2) UIA
    {
        printf("[2] uia available=%d\n", (int)UiaModel::available());
        fflush(stdout);
        UiaModel uia;
        double t0 = nowMs();
        bool init = uia.initialize();
        printf("    init=%d %.1fms lastErr=%s\n", (int)init, nowMs() - t0, uia.lastError().c_str());
        fflush(stdout);
        if (init) {
            auto run = [&](const char* name, UiaOptions opts) {
                double t = nowMs();
                int n = uia.refresh(opts);
                printf("    refresh(%s): n=%d %.1fms\n", name, n, nowMs() - t);
                fflush(stdout);
            };
            UiaOptions all;
            all.fullDesktop = true;
            all.foregroundOnly = false;
            all.maxElements = 2500;
            UiaOptions fg;
            fg.fullDesktop = false;
            fg.foregroundOnly = true;
            fg.maxElements = 2500;
            run("foregroundOnly", fg);
            if (argc > 1 && std::string(argv[1]) == "--full") run("fullDesktop", all);
            printf("    foreground title=\"%s\"\n", uia.foregroundWindowTitle().c_str());
            fflush(stdout);
        }
    }

    // 3) CV
    if (!skipCv) {
        printf("[3] cv...\n");
        fflush(stdout);
        ScreenCapture cap;
        cap.initialize(CaptureConfig{});
        Frame frame;
        cap.grab(frame, 0);
        Image gray = frame.image.toGray();
        double t0 = nowMs();
        Image down = gray.scaledToWidth(1280);
        printf("    gray+downscale %.1fms %dx%d\n", nowMs() - t0, down.width(), down.height());
        fflush(stdout);
        t0 = nowMs();
        auto rects = cv::detectRectangles(down, RectI(), 8, 2000);
        printf("    detectRectangles: %zu %.1fms\n", rects.size(), nowMs() - t0);
        fflush(stdout);
        if (!rects.empty()) {
            for (size_t i = 0; i < rects.size() && i < 5; i++)
                printf("      rect[%zu] %s score=%.2f filled=%d rounded=%d\n", i,
                       rects[i].box.toString().c_str(), rects[i].score, (int)rects[i].filled,
                       (int)rects[i].rounded);
            fflush(stdout);
        }
        t0 = nowMs();
        auto lines = cv::detectTextLines(down, RectI(), 8, 80);
        printf("    detectTextLines: %zu %.1fms\n", lines.size(), nowMs() - t0);
        fflush(stdout);
        t0 = nowMs();
        uint64_t h = cv::regionHash(gray, RectI(100, 100, 200, 100));
        printf("    regionHash 0x%llx %.2fms\n", (unsigned long long)h, nowMs() - t0);
        fflush(stdout);
    }

    // 4) OCR
    {
        printf("[4] ocr available=%d\n", (int)OcrEngine::available());
        fflush(stdout);
        OcrEngine ocr;
        double t0 = nowMs();
        bool ok = ocr.initialize();
        printf("    init=%d %.1fms backend=%s lang=%s lastErr=%s\n", (int)ok, nowMs() - t0,
               ocr.backendName().c_str(), ocr.language().c_str(), ocr.lastError().c_str());
        fflush(stdout);
        if (ok) {
            ScreenCapture cap;
            cap.initialize(CaptureConfig{});
            Frame frame;
            cap.grab(frame, 0);
            OcrOptions oopt;
            oopt.maxWidth = 1600;
            t0 = nowMs();
            auto lines = ocr.recognize(frame.image, oopt);
            printf("    recognize: %zu lines %.1fms\n", lines.size(), nowMs() - t0);
            fflush(stdout);
            for (size_t i = 0; i < lines.size() && i < 8; i++)
                printf("      \"%s\" %s\n", lines[i].text.c_str(), lines[i].bounds.toString().c_str());
            fflush(stdout);
        }
    }

    printf("=== diagnostic done ===\n");
    return 0;
}
