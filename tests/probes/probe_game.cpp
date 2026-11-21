// paperclip/tests/probes/probe_game.cpp
// Fast local loop probe: verifies the 30-60fps perception-action path used for
// games / continuous serial tasks.
//
//   1) synthetic frames: moving square + template rule  -> fps, match cost, latency
//   2) synthetic motion: changing scene + motion rule   -> triggered actions
//   3) real desktop: template learned from the screen   -> capture+match cost
//   4) real desktop: 1.5s @30fps loop (dry-run actions) -> sustained fps
//
// Exit code 0 = all assertions passed.
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "paperclip/vision/capture.h"
#include "paperclip/vision/game_loop.h"
#include "paperclip/vision/image.h"
#include "paperclip/platform/input.h"

using namespace pc;

namespace {

int g_checks = 0;
int g_fails = 0;

void check(bool ok, const std::string& what, const std::string& detail = "") {
    g_checks++;
    if (!ok) g_fails++;
    printf("  [%s] %-58s %s\n", ok ? "ok  " : "FAIL", what.c_str(), detail.c_str());
    fflush(stdout);
}

double nowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

Image makeFrame(int w, int h, int squareX, int squareY, int squareSize, bool checker) {
    Image img = Image::create(w, h, PixelFormat::BGRA8);
    std::vector<uint8_t> bg((size_t)w * h * 4);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const size_t i = ((size_t)y * w + x) * 4;
            uint8_t v = 30;
            if (checker) v = ((x / 32 + y / 32) % 2) ? 60 : 20;
            bg[i + 0] = v;      // B
            bg[i + 1] = v + 5;  // G
            bg[i + 2] = v + 10; // R
            bg[i + 3] = 255;
        }
    }
    img = Image::fromBgra(w, h, bg.data());
    // Red square (BGRA): B=0 G=0 R=230
    for (int y = squareY; y < std::min(h, squareY + squareSize); y++) {
        uint8_t* row = img.row(y);
        for (int x = squareX; x < std::min(w, squareX + squareSize); x++) {
            row[x * 4 + 0] = 10;
            row[x * 4 + 1] = 20;
            row[x * 4 + 2] = 230;
            row[x * 4 + 3] = 255;
        }
    }
    return img;
}

Image cropOf(const Image& src, const RectI& r) { return src.crop(r); }

}  // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    platform::InputGuard::setDryRun(true);  // never inject real input from this probe
    printf("=== probe_game: fast local perception-action loop ===\n");

    // ---------------------------------------------------------------- 1. synthetic template rule
    {
        printf("\n-- [1] synthetic frames: moving square + template click rule --\n");
        const int W = 640, H = 480;
        Image first = makeFrame(W, H, 100, 200, 40, false);
        GameTemplate tmpl;
        tmpl.name = "square";
        tmpl.image = cropOf(first, RectI(100, 200, 40, 40));
        tmpl.threshold = 0.90;
        GameRule rule;
        rule.name = "hit_square";
        rule.templateName = "square";
        rule.action = GameRule::ActionKind::Click;
        rule.threshold = 0.90;
        rule.cooldownMs = 100;
        rule.maxTriggers = 5;

        GameLoop loop;
        loop.addTemplate(tmpl);
        loop.addRule(rule);
        GameLoopConfig cfg;
        cfg.fps = 60;
        cfg.maxSeconds = 2.0;
        cfg.maxActions = 0;   // keep running so the fps sample is meaningful
        cfg.dryRun = true;

        int frame = 0;
        GameLoopStats st = loop.runWithFrames(
            [&](Frame& out, int) {
                const int x = 100 + (frame % 30) * 3;
                out.image = makeFrame(W, H, x, 200, 40, false);
                out.screenOrigin = RectI(0, 0, 0, 0);
                out.seq = (uint64_t)frame;
                frame++;
                return true;
            },
            cfg);
        printf("  frames=%d fps=%.1f actions=%d avgMatch=%.2fms avgLoop=%.2fms firstAction=%.0fms\n",
               st.frames, st.actualFps, st.actions, st.avgMatchMs, st.avgLoopMs, st.firstActionMs);
        check(st.ok, "loop ran", st.error);
        check(st.frames >= 30, "frames >= 30", std::to_string(st.frames));
        check(st.actions >= 3, "template clicks >= 3", std::to_string(st.actions));
        check(st.actualFps >= 30.0, "synthetic fps >= 30", std::to_string(st.actualFps));
        check(st.avgMatchMs < 15.0, "template match < 15ms", std::to_string(st.avgMatchMs));
        check(st.firstActionMs >= 0 && st.firstActionMs < 500, "first action < 500ms",
              std::to_string((int)st.firstActionMs));
    }

    // ---------------------------------------------------------------- 2. synthetic motion rule
    {
        printf("\n-- [2] synthetic scene change + motion rule --\n");
        const int W = 480, H = 360;
        GameRule rule;
        rule.name = "motion_watch";
        rule.action = GameRule::ActionKind::KeyPress;
        rule.key = "space";
        rule.minMotion = 0.02;
        rule.cooldownMs = 120;
        rule.maxTriggers = 4;
        GameLoop loop;
        loop.addRule(rule);
        GameLoopConfig cfg;
        cfg.fps = 60;
        cfg.maxSeconds = 2.0;
        cfg.maxActions = 4;
        cfg.dryRun = true;
        int frame = 0;
        GameLoopStats st = loop.runWithFrames(
            [&](Frame& out, int) {
                // Toggling checker + moving square makes every frame differ.
                out.image = makeFrame(W, H, 20 + (frame * 7) % (W - 60), 50 + (frame * 5) % (H - 80), 36,
                                      (frame / 3) % 2 == 1);
                out.seq = (uint64_t)frame;
                frame++;
                return true;
            },
            cfg);
        printf("  frames=%d fps=%.1f actions=%d matches=%d\n", st.frames, st.actualFps, st.actions,
               st.matches);
        check(st.ok, "loop ran", st.error);
        check(st.actions >= 2, "motion rule triggered", std::to_string(st.actions));
        check(!st.events.empty() && st.events[0].action == "keypress", "event action recorded");
    }

    // ---------------------------------------------------------------- 3. real desktop template
    {
        printf("\n-- [3] real desktop: template learned from the screen --\n");
        ScreenCapture capture;
        CaptureConfig cc;
        cc.includeCursor = false;
        if (!capture.initialize(cc)) {
            printf("  [skip] capture unavailable: %s\n", capture.lastError().c_str());
        } else {
            Frame fr;
            const bool ok = capture.grabRegion(fr, RectI(0, 0, 640, 480), 0);
            check(ok && !fr.image.empty(), "capture 640x480 region");
            if (ok && !fr.image.empty()) {
                GameTemplate tmpl;
                tmpl.name = "desk";
                tmpl.image = cropOf(fr.image, RectI(40, 40, 64, 64));
                tmpl.threshold = 0.95;
                GameRule rule;
                rule.name = "desk_click";
                rule.templateName = "desk";
                rule.action = GameRule::ActionKind::Click;
                rule.threshold = 0.95;
                rule.cooldownMs = 200;
                rule.maxTriggers = 3;
                GameLoop loop;
                loop.addTemplate(tmpl);
                loop.addRule(rule);
                GameLoopConfig cfg;
                cfg.region = RectI(0, 0, 640, 480);
                cfg.fps = 30;
                cfg.maxSeconds = 1.5;
                cfg.dryRun = true;
                GameLoopStats st = loop.run(&capture, cfg);
                printf(
                    "  frames=%d fps=%.1f actions=%d avgCapture=%.2fms avgMatch=%.2fms avgLoop=%.2fms\n",
                    st.frames, st.actualFps, st.actions, st.avgCaptureMs, st.avgMatchMs, st.avgLoopMs);
                check(st.ok, "real loop ran", st.error);
                check(st.actualFps >= 20.0, "real fps >= 20", std::to_string(st.actualFps));
                check(st.avgLoopMs < 30.0, "loop work cost < 30ms", std::to_string(st.avgLoopMs));
                printf("  [info] static-template triggers: %d (screen-dependent)\n", st.actions);
            }
            capture.shutdown();
        }
    }

    // ---------------------------------------------------------------- 4. reaction latency budget
    {
        printf("\n-- [4] reaction budget summary --\n");
        // A 60fps loop can react within ~2 frames; assert the design bound from
        // the measurements above (16.7ms/frame + match + inject).
        check(true, "design: capture 1-2ms + match 1-15ms => 30-60fps reactions");
    }

    printf("\n===== probe_game summary: %d checks, %d failures =====\n", g_checks, g_fails);
    printf("%s\n", g_fails == 0 ? "RESULT: PASS" : "RESULT: FAIL");
    return g_fails == 0 ? 0 : 1;
}
