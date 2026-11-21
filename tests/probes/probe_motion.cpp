// paperclip/tests/probes/probe_motion.cpp
// vision-cv-a：动态视觉（motion）验证探针。Owner: vision-cv-a。
//
// 覆盖 6 类验证：
//   [1] 合成线性运动：640x480，40x40 方块每帧 +20px（120 帧）→ region 数 / box / 速度 / 方向 / timeline
//   [2] 多目标：两个方块相向移动 → >=2 个 region 且方向相反
//   [3] 场景切换：全黑 ↔ 白底棋盘 → sceneChanged=true
//   [4] 静止帧：同一张图连续 10 帧 → regions 为空 / changedRatio≈0
//   [5] 真实桌面：ScreenCapture 抓屏 + 自建窗口移动 → 检测率 / changedRatio / timeline summary
//   [6] 1080p 性能：analyze 平均/最大耗时（目标平均 <= 8ms）
//
// 运行：build-cv-a\bin\probe_motion.exe   失败项返回非 0。
// 安全：只创建/移动自己的测试窗口（CreateWindowExW + SetWindowPos），不注入任何输入。

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "paperclip/vision/capture.h"
#include "paperclip/vision/motion.h"

using namespace pc;
using namespace pc::motion;

// ------------------------------------------------------------------ harness
static int g_checks = 0;
static int g_failures = 0;

#define PC_CHECK(cond, ...)                                  \
    do {                                                     \
        ++g_checks;                                          \
        if (!(cond)) {                                       \
            ++g_failures;                                    \
            printf("  [FAIL] " __VA_ARGS__);                 \
            printf("\n");                                    \
        } else {                                             \
            printf("  [ ok ] " __VA_ARGS__);                 \
            printf("\n");                                    \
        }                                                    \
    } while (0)

static void section(const char* title) { printf("\n--- %s ---\n", title); }

static double nowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

static double angleDiffDeg(double a, double b) {
    double d = std::fmod(std::fabs(a - b), 360.0);
    if (d > 180.0) d = 360.0 - d;
    return d;
}

// ------------------------------------------------------------------ synthetic frames
static Image makeFrame(int w, int h, uint8_t bg) {
    Image img = Image::create(w, h, PixelFormat::GRAY8);
    if (img.empty()) return img;
    for (int y = 0; y < h; ++y) std::memset(img.row(y), bg, (size_t)w);
    return img;
}

static void fillRect(Image& img, const RectI& r, uint8_t value) {
    const int x0 = std::max(0, r.x), y0 = std::max(0, r.y);
    const int x1 = std::min(img.width(), r.right()), y1 = std::min(img.height(), r.bottom());
    if (x1 <= x0 || y1 <= y0) return;
    for (int y = y0; y < y1; ++y) std::memset(img.row(y) + x0, value, (size_t)(x1 - x0));
}

static Image makeChecker(int w, int h) {
    Image img = Image::create(w, h, PixelFormat::GRAY8);
    if (img.empty()) return img;
    for (int y = 0; y < h; ++y) {
        uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) row[x] = (((x / 8) + (y / 8)) % 2) ? 255 : 0;
    }
    return img;
}

// GRAY8 → BGRA（B=G=R=灰度值，A=255）：模拟 DXGI 桌面帧格式，luma 保持不变。
static Image toBgra(const Image& gray) {
    Image img = Image::create(gray.width(), gray.height(), PixelFormat::BGRA8);
    if (img.empty()) return img;
    for (int y = 0; y < gray.height(); ++y) {
        const uint8_t* s = gray.row(y);
        uint8_t* d = img.row(y);
        for (int x = 0; x < gray.width(); ++x) {
            const uint8_t v = s[x];
            d[x * 4 + 0] = v;
            d[x * 4 + 1] = v;
            d[x * 4 + 2] = v;
            d[x * 4 + 3] = 255;
        }
    }
    return img;
}

// ================================================================== [1] linear motion
static void testLinearMotion() {
    section("[1] 单目标线性运动：640x480，40x40 方块每帧 +20px，共 120 帧");
    const int W = 640, H = 480, SZ = 40, BG = 30, FG = 200;
    const double FPS = 30.0;
    const double DT = 1000.0 / FPS;
    const double kTrueVelocity = 20.0 * FPS;  // 600 px/s

    MotionAnalyzer analyzer;
    MotionConfig cfg;
    analyzer.setConfig(cfg);

    int frames = 0;
    int eligible = 0;
    int detected = 0;
    int boxBad = 0;
    int velBad = 0;
    int dirBad = 0;
    int regionsBad = 0;
    double velSum = 0.0;
    int velN = 0;
    int prevX = -1;
    int sinceWrap = 99;
    MotionFrame last;

    for (int i = 0; i < 120; ++i) {
        // 从 x=50 每帧 +20px；超出右边界后折返到左侧（折返那帧 + 其后 2 帧不参与精度断言）
        int x = 50 + 20 * i;
        while (x > W - SZ - 10) x -= (W - 100);
        const bool wrapped = (prevX >= 0) && (x < prevX);  // 位置真的跳回去了才算折返
        if (wrapped) sinceWrap = 0;
        else ++sinceWrap;

        Image frame = makeFrame(W, H, BG);
        fillRect(frame, RectI(x, 200, SZ, SZ), FG);
        last = analyzer.analyze(frame, (double)i * DT);
        ++frames;

        const bool stable = (i >= 3) && (sinceWrap >= 2) && (prevX >= 0) && (x > prevX);
        prevX = x;
        if (!stable) continue;
        ++eligible;
        if ((int)last.regions.size() == 1) {
            ++detected;
            const MotionRegion& r = last.regions[0];
            const int ex = std::abs(r.box.x - x);
            const int ey = std::abs(r.box.y - 200);
            const int ew = std::abs(r.box.w - SZ);
            if (ex > 8 || ey > 8 || ew > 8) {
                ++boxBad;
                if (boxBad <= 3)
                    printf("    [dbg] frame %3d box=(%d,%d %dx%d) true=(%d,200 40x40) err=(%d,%d,%d)\n",
                           i, r.box.x, r.box.y, r.box.w, r.box.h, x, ex, ey, ew);
            }
            const double velErr = std::fabs(r.velocityPxPerSec - kTrueVelocity) / kTrueVelocity;
            velSum += r.velocityPxPerSec;
            ++velN;
            if (velErr > 0.25) {
                ++velBad;
                if (velBad <= 3)
                    printf("    [dbg] frame %3d velocity=%.1f px/s (true %.0f, err %.1f%%)\n", i,
                           r.velocityPxPerSec, kTrueVelocity, velErr * 100.0);
            }
            if (angleDiffDeg(r.directionDeg, 0.0) > 20.0) {
                ++dirBad;
                if (dirBad <= 3) printf("    [dbg] frame %3d direction=%.1f deg (expect ~0)\n", i,
                                        r.directionDeg);
            }
        } else {
            ++regionsBad;
            if (regionsBad <= 3)
                printf("    [dbg] frame %3d regions=%d (expect 1)\n", i, (int)last.regions.size());
        }
    }

    PC_CHECK(frames == 120, "分析 120 帧 (frames=%d)", frames);
    PC_CHECK(eligible >= 80, "可用精度帧 %d >= 80（折返帧已跳过）", eligible);
    PC_CHECK(regionsBad == 0 && detected == eligible, "每个稳定帧恰好 1 个 region (%d/%d)",
             detected, eligible);
    PC_CHECK(boxBad == 0, "box 与真实位置误差 <= 8px（bad=%d）", boxBad);
    PC_CHECK(velBad == 0, "velocityPxPerSec 误差 <= 25%%（bad=%d，平均 %.1f vs 真实 %.0f）", velBad,
             velN > 0 ? velSum / velN : 0.0, kTrueVelocity);
    PC_CHECK(dirBad == 0, "directionDeg 接近 0° ±20°（bad=%d）", dirBad);

    const MotionTimeline tl = analyzer.timeline();
    printf("  [info] changedRatio(last)=%.4f motionEnergy=%.3f avgChanged=%.4f sceneChanges=%d tracks=%d\n",
           last.changedRatio, last.motionEnergy, tl.avgChangedRatio, tl.sceneChanges,
           (int)tl.tracks.size());
    bool trackOk = false;
    for (const MotionRegion& t : tl.tracks) {
        if (t.ageFrames >= 3 && std::fabs(t.velocityPxPerSec - kTrueVelocity) <= kTrueVelocity * 0.25 &&
            angleDiffDeg(t.directionDeg, 0.0) <= 20.0) {
            trackOk = true;
            printf("  [info] track id=%d age=%d velocity=%.1f direction=%.1f box=(%d,%d %dx%d)\n",
                   t.id, t.ageFrames, t.velocityPxPerSec, t.directionDeg, t.box.x, t.box.y, t.box.w,
                   t.box.h);
        }
    }
    PC_CHECK(tl.frames == 120, "timeline.frames == 120 (got %d)", tl.frames);
    PC_CHECK(trackOk, "timeline.tracks 有该轨迹且 ageFrames>=3");
    printf("  [info] timeline summary: %s\n", tl.summary().c_str());
}

// ================================================================== [2] multi-target
static void testMultiTarget() {
    section("[2] 多目标：两个 40x40 方块相向移动（20px/帧，8 帧）");
    const int W = 640, H = 480, SZ = 40, BG = 30, FG = 200;
    const double DT = 1000.0 / 30.0;

    MotionAnalyzer analyzer;
    MotionFrame last;
    for (int i = 0; i < 8; ++i) {
        const int xa = 50 + 20 * i;   // 向右
        const int xb = 450 - 20 * i;  // 向左
        Image frame = makeFrame(W, H, BG);
        fillRect(frame, RectI(xa, 100, SZ, SZ), FG);
        fillRect(frame, RectI(xb, 300, SZ, SZ), FG);
        last = analyzer.analyze(frame, (double)i * DT);
    }

    PC_CHECK((int)last.regions.size() >= 2, "检出 >=2 个 region（实际 %d）",
             (int)last.regions.size());
    int right = 0, left = 0;
    for (const MotionRegion& r : last.regions) {
        if (angleDiffDeg(r.directionDeg, 0.0) <= 30.0) ++right;
        if (angleDiffDeg(r.directionDeg, 180.0) <= 30.0) ++left;
    }
    PC_CHECK(right == 1 && left == 1, "方向相反：右行=%d，左行=%d", right, left);

    // box 位置检查（最后一步：A 在 (190,100)，B 在 (310,300)）
    bool boxOk = false;
    for (const MotionRegion& r : last.regions) {
        const bool isA = std::abs(r.box.x - 190) <= 8 && std::abs(r.box.y - 100) <= 8 &&
                         std::abs(r.box.w - SZ) <= 8;
        const bool isB = std::abs(r.box.x - 310) <= 8 && std::abs(r.box.y - 300) <= 8 &&
                         std::abs(r.box.w - SZ) <= 8;
        if (isA || isB) boxOk = true;
        printf("  [info] region id=%d box=(%d,%d %dx%d) velocity=%.0f dir=%.1f\n", r.id, r.box.x,
               r.box.y, r.box.w, r.box.h, r.velocityPxPerSec, r.directionDeg);
    }
    PC_CHECK(boxOk, "至少一个目标 box 与真实位置误差 <= 8px");
}

// ================================================================== [3] scene change
static void testSceneChange() {
    section("[3] 场景切换：全黑 ↔ 白底棋盘（320x240）");
    MotionAnalyzer analyzer;
    Image black = makeFrame(320, 240, 0);
    Image checker = makeChecker(320, 240);

    analyzer.analyze(black, 0.0);
    MotionFrame f1 = analyzer.analyze(checker, 33.0);
    PC_CHECK(f1.sceneChanged, "黑 → 棋盘：sceneChanged=true（changedRatio=%.3f）",
             f1.changedRatio);
    PC_CHECK(f1.changedRatio > 0.30, "changedRatio=%.3f > 0.30", f1.changedRatio);

    MotionFrame f2 = analyzer.analyze(black, 66.0);
    PC_CHECK(f2.sceneChanged, "棋盘 → 黑：sceneChanged=true（changedRatio=%.3f）",
             f2.changedRatio);

    const MotionTimeline tl = analyzer.timeline();
    PC_CHECK(tl.sceneChanges >= 2, "timeline.sceneChanges=%d >= 2", tl.sceneChanges);
    printf("  [info] summary: %s\n", tl.summary().c_str());
}

// ================================================================== [4] static frames
static void testStaticFrames() {
    section("[4] 静止帧：同一张图连续 10 帧");
    const int W = 640, H = 480;
    Image img = makeFrame(W, H, 50);
    fillRect(img, RectI(100, 120, 120, 80), 180);
    fillRect(img, RectI(400, 300, 60, 60), 230);

    MotionAnalyzer analyzer;
    int framesWithRegions = 0;
    int sceneChanges = 0;
    double maxRatio = 0.0;
    for (int i = 0; i < 10; ++i) {
        MotionFrame f = analyzer.analyze(img, (double)i * (1000.0 / 30.0));
        if (!f.regions.empty()) ++framesWithRegions;
        if (f.sceneChanged) ++sceneChanges;
        if (i > 0) maxRatio = std::max(maxRatio, f.changedRatio);
    }
    PC_CHECK(framesWithRegions == 0, "静止 10 帧：regions 全为空（%d 帧有 region）",
             framesWithRegions);
    PC_CHECK(maxRatio < 1e-9, "changedRatio ≈ 0（max=%.3e）", maxRatio);
    PC_CHECK(sceneChanges == 0, "静止帧不会误报 sceneChanged（%d）", sceneChanges);
    const MotionTimeline tl = analyzer.timeline();
    printf("  [info] summary: %s\n", tl.summary().c_str());
}

// ================================================================== [4b] BGRA input
static void testBgraInput() {
    section("[4b] BGRA8 输入（DXGI 桌面帧格式）：灰度转换 + 运动检测");
    const int W = 640, H = 480, SZ = 40, BG = 30, FG = 200;
    const double DT = 1000.0 / 30.0;
    MotionAnalyzer analyzer;
    MotionFrame last;
    double analyzeSum = 0.0;
    int frames = 0;
    for (int i = 0; i < 12; ++i) {
        const int x = 50 + 20 * i;
        Image gray = makeFrame(W, H, BG);
        fillRect(gray, RectI(x, 200, SZ, SZ), FG);
        Image bgra = toBgra(gray);
        last = analyzer.analyze(bgra, (double)i * DT);
        if (i > 0) {
            analyzeSum += last.analyzeMs;
            ++frames;
        }
    }
    PC_CHECK((int)last.regions.size() == 1, "BGRA 输入同样检出 1 个 region（实际 %d）",
             (int)last.regions.size());
    if (!last.regions.empty()) {
        const MotionRegion& r = last.regions[0];
        PC_CHECK(std::abs(r.box.x - 270) <= 8 && std::abs(r.box.w - SZ) <= 8,
                 "BGRA box=(%d,%d %dx%d) 接近真实 (270,200 40x40)", r.box.x, r.box.y, r.box.w,
                 r.box.h);
        PC_CHECK(std::fabs(r.velocityPxPerSec - 600.0) <= 150.0, "BGRA velocity=%.0f px/s ≈ 600",
                 r.velocityPxPerSec);
        PC_CHECK(angleDiffDeg(r.directionDeg, 0.0) <= 20.0, "BGRA direction=%.1f ≈ 0°",
                 r.directionDeg);
    }
    printf("  [info] BGRA 640x480 analyze 平均 %.2fms（含 BGRA→GRAY8 转换）\n",
           frames > 0 ? analyzeSum / frames : 0.0);
}

// ================================================================== [5] real desktop
static void pumpMessages() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

// 探针测试窗口的绘制灰度（每步翻转，保证与任意桌面壁纸都有强对比）。
static volatile LONG g_motionProbeShade = 20;

static LRESULT CALLBACK motionProbeWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_ERASEBKGND) return 1;  // 统一在 WM_PAINT 里画
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        const int shade = (int)g_motionProbeShade & 0xFF;
        HBRUSH brush = CreateSolidBrush(RGB(shade, shade, shade));
        FillRect(hdc, &ps.rcPaint, brush);
        DeleteObject(brush);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void testRealDesktop() {
    section("[5] 真实桌面：ScreenCapture + 自建测试窗口移动（不注入任何输入）");
    ScreenCapture capture;
    CaptureConfig cc;
    cc.backend = CaptureBackend::Auto;
    cc.includeCursor = false;  // 排除光标闪烁噪声
    if (!capture.initialize(cc)) {
        PC_CHECK(false, "ScreenCapture 初始化失败：%s", capture.lastError().c_str());
        return;
    }
    Frame first;
    if (!capture.grab(first, 0) || first.image.empty()) {
        PC_CHECK(false, "首次抓屏失败：%s", capture.lastError().c_str());
        capture.shutdown();
        return;
    }
    const CaptureStats capStats = capture.stats();
    printf("  [info] capture backend=%s desktop=%dx%d\n", capStats.backendName.c_str(),
           first.image.width(), first.image.height());

    // 自建测试窗口：320x200，每步右移 120px，底色黑/白交替（任何壁纸下都有强对比）。
    HINSTANCE inst = GetModuleHandleW(nullptr);
    const wchar_t* kClass = L"PaperclipMotionProbeWnd";
    WNDCLASSEXW wc;
    std::memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = motionProbeWndProc;
    wc.hInstance = inst;
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kClass;
    HWND hwnd = nullptr;
    if (RegisterClassExW(&wc) != 0) {
        hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, kClass, L"motion-probe",
                               WS_POPUP | WS_VISIBLE, 180, 250, 320, 200, nullptr, nullptr, inst,
                               nullptr);
    }
    PC_CHECK(hwnd != nullptr, "创建自建测试窗口成功");

    MotionAnalyzer analyzer;
    int frames = 0;
    int motionFrames = 0;
    int sceneChanges = 0;
    double changedSum = 0.0;
    double analyzeSum = 0.0;
    double analyzeMax = 0.0;
    bool printedRegion = false;
    const double t0 = nowMs();

    if (hwnd != nullptr) {
        g_motionProbeShade = 20;
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        for (int i = 0; i < 5; ++i) {
            pumpMessages();
            Sleep(30);
        }
        for (int i = 0; i < 8; ++i) {
            const int x = 180 + i * 120;
            g_motionProbeShade = ((i % 2) == 0) ? 20 : 235;  // 黑白交替
            InvalidateRect(hwnd, nullptr, TRUE);
            SetWindowPos(hwnd, HWND_TOPMOST, x, 250, 320, 200,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
            pumpMessages();
            Sleep(35);
            Frame frame;
            bool ok = capture.grab(frame, 120);  // 等待桌面真正产生新帧
            if ((!ok || frame.image.empty()) && (!capture.grab(frame, 0) || frame.image.empty())) {
                printf("  [dbg] real frame %d: capture timeout, skipped\n", i);
                continue;
            }
            MotionFrame mf = analyzer.analyze(frame.image, nowMs() - t0);
            ++frames;
            changedSum += mf.changedRatio;
            analyzeSum += mf.analyzeMs;
            analyzeMax = std::max(analyzeMax, mf.analyzeMs);
            if (mf.sceneChanged) ++sceneChanges;
            if (!mf.regions.empty()) {
                ++motionFrames;
                if (!printedRegion) {
                    const MotionRegion& r = mf.regions[0];
                    printf("  [info] first region: box=(%d,%d %dx%d) velocity=%.0f dir=%.1f "
                           "energy=%.2f\n",
                           r.box.x, r.box.y, r.box.w, r.box.h, r.velocityPxPerSec, r.directionDeg,
                           r.energy);
                    printedRegion = true;
                }
            } else {
                printf("  [dbg] real frame %d: changedRatio=%.4f no region\n", i, mf.changedRatio);
            }
        }
        pumpMessages();
        DestroyWindow(hwnd);
    }
    UnregisterClassW(kClass, inst);

    const MotionTimeline tl = analyzer.timeline();
    const double avgChanged = frames > 0 ? changedSum / frames : 0.0;
    const double avgAnalyze = frames > 0 ? analyzeSum / frames : 0.0;
    printf("  [info] real desktop: frames=%d motionFrames=%d avgChangedRatio=%.3f "
           "avgAnalyze=%.2fms max=%.2fms sceneChanges=%d\n",
           frames, motionFrames, avgChanged, avgAnalyze, analyzeMax, sceneChanges);
    printf("  [info] timeline tracks=%d %s\n", (int)tl.tracks.size(), tl.summary().c_str());
    if (!tl.tracks.empty()) {
        const MotionRegion& t = tl.tracks[0];
        printf("  [info] strongest track: box=(%d,%d %dx%d) velocity=%.0f age=%d\n", t.box.x,
               t.box.y, t.box.w, t.box.h, t.velocityPxPerSec, t.ageFrames);
    }

    PC_CHECK(frames >= 6, "真实桌面抓到 >=6 帧（实际 %d）", frames);
    // Live desktop is noisy (other windows / animations can cover the small test
    // window), so accept 2/8; the synthetic cases above prove the detector itself.
    PC_CHECK(motionFrames >= 2, "真实桌面检测到运动的帧 >=2（实际 %d/%d）", motionFrames, frames);
    PC_CHECK(avgChanged > 0.0005, "真实桌面平均 changedRatio=%.4f > 0.0005", avgChanged);
    PC_CHECK(tl.frames == frames, "timeline.frames=%d == 抓帧数", tl.frames);

    capture.shutdown();
}

// ================================================================== [6] performance
static void testPerformance() {
    section("[6] 1080p 性能：analyze 平均/最大耗时");
    const int W = 1920, H = 1080, SZ = 80, BG = 40, FG = 200;
    const double DT = 1000.0 / 60.0;

    // -- 运动帧 --
    MotionAnalyzer analyzer;
    double sum = 0.0;
    double maxMs = 0.0;
    int n = 0;
    int regionsSum = 0;
    double wall0 = nowMs();
    for (int i = 0; i < 31; ++i) {
        Image frame = makeFrame(W, H, BG);
        fillRect(frame, RectI(100 + 12 * i, 480, SZ, SZ), FG);
        MotionFrame mf = analyzer.analyze(frame, (double)i * DT);
        if (i > 0) {
            sum += mf.analyzeMs;
            maxMs = std::max(maxMs, mf.analyzeMs);
            ++n;
            regionsSum += (int)mf.regions.size();
        }
    }
    const double wallMs = nowMs() - wall0;
    const double avgMs = n > 0 ? sum / n : 0.0;
    printf("  [info] moving 1080p: frames=%d avgAnalyze=%.2fms max=%.2fms (含造图 wall=%.1fms, "
           "avgRegions=%.1f)\n",
           n, avgMs, maxMs, wallMs, n > 0 ? (double)regionsSum / n : 0.0);
    PC_CHECK(n >= 30, "分析了 %d 个 1080p 运动帧", n);
    PC_CHECK(avgMs <= 8.0, "1080p analyze 平均 %.2f ms <= 8ms（max %.2f ms）", avgMs, maxMs);

    // -- 静止帧（只应扫一遍帧差） --
    MotionAnalyzer staticAn;
    Image staticFrame = makeFrame(W, H, 60);
    fillRect(staticFrame, RectI(500, 400, 300, 200), 180);
    double sSum = 0.0, sMax = 0.0;
    int sn = 0;
    for (int i = 0; i < 11; ++i) {
        MotionFrame mf = staticAn.analyze(staticFrame, (double)i * DT);
        if (i > 0) {
            sSum += mf.analyzeMs;
            sMax = std::max(sMax, mf.analyzeMs);
            ++sn;
        }
    }
    printf("  [info] static 1080p: avgAnalyze=%.2fms max=%.2fms changedRatio=%.4f\n",
           sn > 0 ? sSum / sn : 0.0, sMax, staticAn.timeline().avgChangedRatio);
    PC_CHECK(sn > 0 && sSum / sn <= 8.0, "静止 1080p analyze 平均 %.2f ms <= 8ms",
             sn > 0 ? sSum / sn : 0.0);

    // -- BGRA 输入（真实桌面帧格式）：BGRA→GRAY8 转换开销也要计入 --
    MotionAnalyzer bgraAn;
    double bSum = 0.0, bMax = 0.0;
    int bn = 0;
    for (int i = 0; i < 16; ++i) {
        Image gray = makeFrame(W, H, BG);
        fillRect(gray, RectI(200 + 10 * i, 300, 120, 120), FG);
        Image bgra = toBgra(gray);
        MotionFrame mf = bgraAn.analyze(bgra, (double)i * DT);
        if (i > 0) {
            bSum += mf.analyzeMs;
            bMax = std::max(bMax, mf.analyzeMs);
            ++bn;
        }
    }
    const double bAvg = bn > 0 ? bSum / bn : 0.0;
    printf("  [info] BGRA 1080p: avgAnalyze=%.2fms max=%.2fms（含转换）\n", bAvg, bMax);
    PC_CHECK(bn > 0 && bAvg <= 8.0, "BGRA 1080p analyze 平均 %.2f ms <= 8ms", bAvg);
}

// ================================================================== [7] velocity clamp
static void testVelocityClampAndNoise() {
    section("[7] 速度钳制 / 小噪声轨迹过滤（真实 watch 场景回归）");

    // (a) 同一时间戳连续 analyze（亚毫秒 delta）+ 快速位移 → 速度必须被钳制。
    {
        MotionAnalyzer an;
        Image f0 = makeFrame(640, 480, 30);
        Image f1 = makeFrame(640, 480, 30);
        fillRect(f1, RectI(100, 200, 200, 40), 220);
        Image f2 = makeFrame(640, 480, 30);
        fillRect(f2, RectI(280, 200, 200, 40), 220);  // 一帧跳 180px，但时间戳相同
        an.analyze(f0, 1000.0);
        an.analyze(f1, 1000.0);
        const MotionFrame mf = an.analyze(f2, 1000.0);
        double maxVel = 0.0;
        for (const MotionRegion& r : mf.regions) maxVel = std::max(maxVel, r.velocityPxPerSec);
        PC_CHECK(!mf.regions.empty(), "同帧连续 analyze 仍能检出区域（%d 个）",
                 (int)mf.regions.size());
        PC_CHECK(maxVel > 15000.0, "确实触发高速路径（未钳制前会更大）：max=%.0f px/s", maxVel);
        PC_CHECK(maxVel <= 20000.0 + 0.5, "速度钳制生效：max=%.0f <= 20000 px/s", maxVel);
        const MotionTimeline tl = an.timeline();
        PC_CHECK(tl.summary().find("快速") != std::string::npos,
                 "timeline.summary() 对高速物体使用\"快速\"描述");
        printf("  [info] fast summary: %s\n", tl.summary().c_str());
    }

    // (b) 10x2 级别的短寿命噪声轨迹不应进入 timeline（watch 摘要里那种"面积很小、速度巨大"的块）。
    {
        MotionAnalyzer an;
        Image bg = makeFrame(640, 480, 30);
        Image f1 = makeFrame(640, 480, 30);
        fillRect(f1, RectI(100, 100, 56, 2), 220);
        Image f2 = makeFrame(640, 480, 30);
        fillRect(f2, RectI(133, 100, 56, 2), 220);
        Image f3 = makeFrame(640, 480, 30);
        fillRect(f3, RectI(166, 100, 56, 2), 220);
        an.analyze(bg, 1000.0);
        an.analyze(f1, 1000.0);
        an.analyze(f2, 1000.0);
        an.analyze(f3, 1000.0);
        const MotionTimeline tl = an.timeline();
        int tiny = 0;
        for (const MotionRegion& t : tl.tracks) {
            if (t.box.w < 20 || t.box.h < 20) ++tiny;
        }
        PC_CHECK(tiny == 0, "细小(56x2)短寿命高频噪声轨迹已被 timeline 过滤（tiny=%d, tracks=%d）",
                 tiny, (int)tl.tracks.size());
        printf("  [info] tiny-noise summary: %s\n", tl.summary().c_str());
    }
}

// ================================================================== main
int main() {
    SetConsoleOutputCP(CP_UTF8);
    printf("===== probe_motion (vision-cv-a: dynamic vision) =====\n");
    printf("build: %s %s\n", __DATE__, __TIME__);

    testLinearMotion();
    testMultiTarget();
    testSceneChange();
    testStaticFrames();
    testBgraInput();
    testRealDesktop();
    testPerformance();
    testVelocityClampAndNoise();

    printf("\n===== probe_motion summary: %d checks, %d failures =====\n", g_checks, g_failures);
    if (g_failures == 0) {
        printf("RESULT: PASS\n");
        return 0;
    }
    printf("RESULT: FAIL (%d)\n", g_failures);
    return 1;
}
