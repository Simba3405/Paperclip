// OCR-only diagnostic: isolates OcrEngine.initialize()/recognize().
#include <windows.h>

#include <cstdio>
#include <string>

#include "paperclip/core/util.h"
#include "paperclip/platform/screen.h"
#include "paperclip/vision/capture.h"
#include "paperclip/vision/ocr.h"

using namespace pc;

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    platform::enableDpiAwareness();
    printf("[ocr] available=%d\n", (int)OcrEngine::available());
    fflush(stdout);

    OcrEngine ocr;
    double t0 = nowMs();
    bool ok = ocr.initialize();
    printf("[ocr] initialize=%d %.1fms backend=%s lang=%s err=%s\n", (int)ok, nowMs() - t0,
           ocr.backendName().c_str(), ocr.language().c_str(), ocr.lastError().c_str());
    fflush(stdout);
    if (!ok) return 1;

    // Use the saved benchmark screenshot if present, else capture the screen.
    Image img = Image::loadPng(resolveAppPath("UserData/benchmark_shot.png"));
    if (img.empty()) {
        ScreenCapture cap;
        if (cap.initialize(CaptureConfig{})) {
            Frame frame;
            if (cap.grab(frame, 0)) img = frame.image;
        }
    }
    if (img.empty()) {
        printf("[ocr] no input image\n");
        return 2;
    }
    printf("[ocr] input %dx%d (%s)\n", img.width(), img.height(), pixelFormatName(img.format()));
    fflush(stdout);

    OcrOptions opt;
    opt.maxWidth = 1600;
    t0 = nowMs();
    auto lines = ocr.recognize(img, opt);
    printf("[ocr] recognize: %zu lines in %.1fms backend=%s err=%s\n", lines.size(), nowMs() - t0,
           ocr.backendName().c_str(), ocr.lastError().c_str());
    fflush(stdout);
    for (size_t i = 0; i < lines.size() && i < 15; i++)
        printf("  [%d,%d %dx%d] conf=%.2f \"%s\"\n", lines[i].bounds.x, lines[i].bounds.y,
               lines[i].bounds.w, lines[i].bounds.h, lines[i].confidence, lines[i].text.c_str());
    fflush(stdout);
    return 0;
}
