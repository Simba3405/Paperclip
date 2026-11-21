// paperclip/apps/paperclip_inspect.cpp
// Local vision engine inspector CLI (no network, no API key needed).
//   paperclip_inspect.exe                    dump capture + UIA + OCR + CV summary
//   paperclip_inspect.exe --query "保存"      rank grounding candidates for a query
//   paperclip_inspect.exe --json out.json    write the full snapshot as JSON
//   paperclip_inspect.exe --shot out.png     save the captured frame
//   paperclip_inspect.exe --bench N          capture/perceive benchmark
#include <windows.h>
#include <shellapi.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/net/png.h"
#include "paperclip/platform/screen.h"
#include "paperclip/vision/engine.h"

using namespace pc;

static void printUsage() {
    printf("usage: paperclip_inspect [--query TEXT] [--json PATH] [--shot PATH]\n");
    printf("                        [--bench N] [--no-ocr] [--no-uia] [--no-cv]\n");
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    Logger::instance().initialize("UserData/logs", LogLevel::Info);
    platform::enableDpiAwareness();

    // Windows narrow argv uses the ANSI code page; re-read as UTF-16 for UTF-8 args.
    std::vector<std::string> args;
    {
        int wideArgc = 0;
        LPWSTR* wideArgv = CommandLineToArgvW(GetCommandLineW(), &wideArgc);
        if (wideArgv) {
            for (int i = 1; i < wideArgc; i++) args.push_back(pc::wideToUtf8(wideArgv[i]));
            LocalFree(wideArgv);
        }
    }
    if (args.empty()) args.assign(argv + 1, argv + argc);

    std::string query, jsonPath = "UserData/snapshot.json", shotPath = "UserData/inspect_shot.png";
    int bench = 0;
    bool wantOcr = true, wantUia = true, wantCv = true;
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "--query" && i + 1 < args.size()) query = args[++i];
        else if (args[i] == "--json" && i + 1 < args.size()) jsonPath = args[++i];
        else if (args[i] == "--shot" && i + 1 < args.size()) shotPath = args[++i];
        else if (args[i] == "--bench" && i + 1 < args.size()) bench = atoi(args[++i].c_str());
        else if (args[i] == "--no-ocr") wantOcr = false;
        else if (args[i] == "--no-uia") wantUia = false;
        else if (args[i] == "--no-cv") wantCv = false;
        else if (args[i] == "--help" || args[i] == "-h") { printUsage(); return 0; }
    }

    VisionConfig vcfg;
    vcfg.enableOcr = wantOcr;
    vcfg.enableUia = wantUia;
    vcfg.enableCv = wantCv;

    VisionEngine engine;
    if (!engine.initialize(vcfg)) {
        printf("[ERROR] vision engine init failed\n");
        return 1;
    }
    printf("=== Paperclip vision inspect ===\n");
    printf("screen %dx%d  workers=%d\n", engine.capture().desktopBounds().w,
           engine.capture().desktopBounds().h, engine.workerThreads());

    PerceiveOptions opts;
    opts.wantOcr = wantOcr;
    opts.wantUia = wantUia;
    opts.wantCv = wantCv;

    Snapshot snap = engine.perceive(opts);
    printf("snapshot: %dx%d origin=(%d,%d) elements=%zu ocrLines=%zu\n",
           snap.frame.width(), snap.frame.height(), snap.screenOrigin.x, snap.screenOrigin.y,
           snap.elements.size(), snap.ocrLines.size());
    printf("timings: capture %.1fms uia %.1fms cv %.1fms ocr %.1fms total %.1fms\n",
           snap.captureMs, snap.uiaMs, snap.cvMs, snap.ocrMs, snap.totalMs);
    printf("foreground: \"%s\" (%s)\n", snap.foregroundTitle.c_str(), snap.foregroundProcess.c_str());

    // Top clickable elements by area (a quick sanity view).
    std::vector<const Element*> clickable = snap.elementsByRole(Role::Button);
    printf("\n-- first %zu buttons --\n", clickable.size() > 20 ? 20 : clickable.size());
    for (size_t i = 0; i < clickable.size() && i < 20; i++)
        printf("  [%4d] %-28s %s\n", clickable[i]->id, clickable[i]->text.substr(0, 28).c_str(),
               clickable[i]->bounds.toString().c_str());

    if (!snap.ocrLines.empty()) {
        printf("\n-- first 15 OCR lines --\n");
        for (size_t i = 0; i < snap.ocrLines.size() && i < 15; i++)
            printf("  %-40s %s\n", snap.ocrLines[i].text.substr(0, 40).c_str(),
                   snap.ocrLines[i].bounds.toString().c_str());
    }

    if (!query.empty()) {
        GroundOptions go;
        go.maxResults = 6;
        GroundResult gr = engine.findIn(snap, query, go);
        printf("\n-- grounding \"%s\" found=%d confidence=%.2f --\n", query.c_str(), (int)gr.found,
               gr.confidence);
        for (auto& c : gr.candidates) {
            printf("  %.3f  [%4d] %-20s %-10s %-30s %s\n", c.score, c.element.id,
                   elementSourceName(c.element.source), roleName(c.element.role),
                   c.element.text.substr(0, 30).c_str(), c.element.bounds.toString().c_str());
            if (!c.reason.empty()) printf("         reason: %s\n", c.reason.c_str());
        }
        if (!gr.explanation.empty()) printf("  explanation: %s\n", gr.explanation.c_str());
    }

    if (!engine.capture().desktopBounds().empty()) {
        Image shot = engine.capture().ready() ? snap.frame.toRgb24() : Image();
        if (!shot.empty()) {
            savePng(shotPath, shot.pixels(), shot.width(), shot.height(), PngColorFormat::RGB24,
                    shot.stride());
            printf("\n[saved] %s\n", shotPath.c_str());
        }
    }

    if (bench > 0) {
        printf("\n-- bench %d iterations --\n", bench);
        double t0 = nowMs();
        double sumCapture = 0, sumUia = 0, sumOcr = 0, sumCv = 0, sumTotal = 0;
        int okCount = 0;
        for (int i = 0; i < bench; i++) {
            Snapshot s = engine.perceive(opts);
            if (s.frame.empty()) continue;
            okCount++;
            sumCapture += s.captureMs; sumUia += s.uiaMs; sumOcr += s.ocrMs;
            sumCv += s.cvMs; sumTotal += s.totalMs;
            sleepMs(40);
        }
        double elapsed = nowMs() - t0;
        if (okCount > 0) {
            printf("capture %.2f  uia %.2f  cv %.2f  ocr %.2f  total %.2f ms (n=%d, wall %.0f ms)\n",
                   sumCapture / okCount, sumUia / okCount, sumCv / okCount, sumOcr / okCount,
                   sumTotal / okCount, okCount, elapsed);
        }
    }

    EngineStats st = engine.stats();
    printf("\nengine: snapshots=%llu actions=%llu uia=%s ocr=%s capture=%s\n",
           (unsigned long long)st.snapshots, (unsigned long long)st.actions,
           st.uiaAvailable ? "yes" : "no", st.ocrBackend.c_str(), st.captureBackend.c_str());
    engine.shutdown();
    Logger::instance().shutdown();
    return 0;
}
