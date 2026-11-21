// paperclip/tests/probes/probe_cv.cpp
// vision-cv-a 探针：cv_basic + cv_binary。
//   1) 小图单元测试（积分图/阈值/滤波/形态学/Sobel/Canny/连通域/聚类/空图安全）
//   2) 合成测试图：黑底渐变 + 3 个白色矩形 + 2 条"文字行"（短竖条笔画）→ PNG 落盘 UserData/probe_cv/
//   3) 1920x1080 性能：toGray / boxBlur(3) / canny / connectedComponents 各 5 次取平均
// 失败返回非 0；所有断言用 PC_CHECK（if+printf），不依赖测试框架。
//
// 运行：build\bin\probe_cv.exe     （工作目录 = 项目根时 PNG 落在 <项目根>\UserData\probe_cv\）

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "paperclip/vision/cv.h"

using namespace pc;
using namespace pc::cv;

// ------------------------------------------------------------------ test harness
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

// ------------------------------------------------------------------ image helpers
static bool validGray(const Image& img, int w, int h) {
    return !img.empty() && img.format() == PixelFormat::GRAY8 && img.width() == w && img.height() == h &&
           img.stride() == w;
}

static int countNonZero(const Image& img) {
    if (img.empty()) return 0;
    int c = 0;
    for (int y = 0; y < img.height(); ++y) {
        const uint8_t* r = img.row(y);
        for (int x = 0; x < img.width(); ++x)
            if (r[x]) ++c;
    }
    return c;
}

static int countNotZero255(const Image& img) {
    if (img.empty()) return 0;
    int c = 0;
    for (int y = 0; y < img.height(); ++y) {
        const uint8_t* r = img.row(y);
        for (int x = 0; x < img.width(); ++x) {
            if (r[x] != 0 && r[x] != 255) ++c;
        }
    }
    return c;
}

static int imageMax(const Image& img) {
    int m = 0;
    if (img.empty()) return 0;
    for (int y = 0; y < img.height(); ++y) {
        const uint8_t* r = img.row(y);
        for (int x = 0; x < img.width(); ++x) m = std::max(m, (int)r[x]);
    }
    return m;
}

static int64_t imageSum(const Image& img) {
    int64_t s = 0;
    if (img.empty()) return 0;
    for (int y = 0; y < img.height(); ++y) {
        const uint8_t* r = img.row(y);
        for (int x = 0; x < img.width(); ++x) s += r[x];
    }
    return s;
}

static Image makeConstant(int w, int h, uint8_t v) {
    Image img = Image::create(w, h, PixelFormat::GRAY8);
    if (img.empty()) return img;
    for (int y = 0; y < h; ++y) {
        uint8_t* r = img.row(y);
        for (int x = 0; x < w; ++x) r[x] = v;
    }
    return img;
}

static void fillRect(Image& img, const RectI& r, uint8_t v) {
    for (int y = std::max(0, r.y); y < std::min(img.height(), r.bottom()); ++y) {
        uint8_t* row = img.row(y);
        for (int x = std::max(0, r.x); x < std::min(img.width(), r.right()); ++x) row[x] = v;
    }
}

static bool saveGrayPng(const Image& img, const std::filesystem::path& path) {
    if (img.empty()) return false;
    Image g = (img.format() == PixelFormat::GRAY8) ? img : img.toGray();
    const std::vector<uint8_t> png = g.encodePng();
    if (png.empty()) return false;
    FILE* f = fopen(path.string().c_str(), "wb");
    if (!f) return false;
    const size_t written = fwrite(png.data(), 1, png.size(), f);
    fclose(f);
    return written == png.size();
}

// ------------------------------------------------------------------ synthetic scene
struct SceneSpec {
    std::vector<RectI> rects;                    // 3 个矩形
    std::vector<std::vector<RectI>> textLines;   // 2 条文字行的笔画框
};

// 基准设计分辨率 960x540；按 w/960、h/540 整数比例缩放（960x540 输出与设计值完全一致）。
static Image makeScene(int w, int h, SceneSpec& spec) {
    spec = SceneSpec();
    Image img = Image::create(w, h, PixelFormat::GRAY8);
    if (img.empty()) return img;

    // 渐变背景：竖直 40→105，水平再 +0..15（模拟桌面壁纸/面板渐变，纯固定阈值不好切）
    for (int y = 0; y < h; ++y) {
        uint8_t* row = img.row(y);
        const int vy = h > 1 ? (y * 65) / (h - 1) : 0;
        for (int x = 0; x < w; ++x) {
            const int vx = w > 1 ? (x * 15) / (w - 1) : 0;
            int v = 40 + vy + vx;
            if (v > 255) v = 255;
            row[x] = (uint8_t)v;
        }
    }

    auto sx = [w](int base) -> int { return (int)((int64_t)base * w / 960); };
    auto sy = [h](int base) -> int { return (int)((int64_t)base * h / 540); };

    // 3 个白色矩形（不同大小，互不接触）
    const struct {
        int x, y, w, h;
    } baseRects[3] = {{60, 40, 160, 100}, {300, 200, 90, 50}, {560, 300, 40, 40}};
    for (int i = 0; i < 3; ++i) {
        RectI r(sx(baseRects[i].x), sy(baseRects[i].y), std::max(1, sx(baseRects[i].w)),
                std::max(1, sy(baseRects[i].h)));
        fillRect(img, r, 255);
        spec.rects.push_back(r);
    }

    // 2 条"文字行"：12 个短竖条模拟笔画（条宽 6、高 22、间距 13）
    const int lineY[2] = {400, 460};
    for (int li = 0; li < 2; ++li) {
        std::vector<RectI> bars;
        for (int i = 0; i < 12; ++i) {
            RectI r(sx(140 + i * 13), sy(lineY[li]), std::max(1, sx(6)), std::max(1, sy(22)));
            fillRect(img, r, 255);
            bars.push_back(r);
        }
        spec.textLines.push_back(bars);
    }
    return img;
}

// ------------------------------------------------------------------ benchmark helper
template <typename Fn>
static double benchAvgMs(const char* label, int runs, Fn fn) {
    volatile size_t sink = 0;
    sink ^= fn();  // 预热一次
    double total = 0.0;
    double best = 1e30;
    for (int i = 0; i < runs; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        sink ^= fn();
        const auto t1 = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        total += ms;
        if (ms < best) best = ms;
    }
    const double avg = total / (double)runs;
    printf("  %-32s avg %7.2f ms   min %7.2f ms   (%d runs)\n", label, avg, best, runs);
    (void)sink;
    return avg;
}

// ================================================================== main
int main() {
    printf("===== probe_cv (vision-cv-a: cv_basic + cv_binary) =====\n");
    printf("sizeof(void*)=%d  build=%s %s\n", (int)sizeof(void*), __DATE__, __TIME__);

    // ============================================================ 1. 小图单元测试
    section("[1] Integral image");
    {
        Image m = Image::create(4, 3, PixelFormat::GRAY8);
        const uint8_t vals[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 4; ++x) m.row(y)[x] = vals[y * 4 + x];
        Integral it;
        it.build(m);
        PC_CHECK(it.width == 4 && it.height == 3, "integral dims %dx%d", it.width, it.height);
        PC_CHECK(it.areaSum(RectI(0, 0, 4, 3)) == 78, "areaSum(full)=%llu (expect 78)",
                 (unsigned long long)it.areaSum(RectI(0, 0, 4, 3)));
        PC_CHECK(it.areaSum(RectI(1, 1, 2, 2)) == 34, "areaSum(1,1,2,2)=%llu (expect 34)",
                 (unsigned long long)it.areaSum(RectI(1, 1, 2, 2)));
        PC_CHECK(std::fabs(it.mean(RectI(0, 0, 2, 2)) - 3.5) < 1e-9, "mean(0,0,2,2)=%.6f (expect 3.5)",
                 it.mean(RectI(0, 0, 2, 2)));
        PC_CHECK(std::fabs(it.variance(RectI(0, 0, 2, 2)) - 4.25) < 1e-9,
                 "variance(0,0,2,2)=%.6f (expect 4.25)", it.variance(RectI(0, 0, 2, 2)));
        PC_CHECK(std::fabs(it.stdDev(RectI(0, 0, 2, 2)) - std::sqrt(4.25)) < 1e-9,
                 "stdDev=%.6f (expect %.6f)", it.stdDev(RectI(0, 0, 2, 2)), std::sqrt(4.25));
        PC_CHECK(it.areaSum(RectI(100, 100, 5, 5)) == 0, "areaSum(out-of-image)=0");
        PC_CHECK(it.mean(RectI()) == 0.0, "mean(empty rect)=0");
        Integral empty;
        empty.build(Image());
        PC_CHECK(empty.width == 0 && empty.areaSum(RectI(0, 0, 10, 10)) == 0, "integral(empty) safe");
    }

    section("[2] threshold: otsu / fixed / adaptive");
    {
        // 双峰小图：0 与 255
        Image bip = makeConstant(8, 8, 0);
        fillRect(bip, RectI(0, 0, 4, 8), 255);
        const int t = otsuThreshold(bip);
        PC_CHECK(t >= 0 && t <= 254, "otsuThreshold(bimodal)=%d in [0,254]", t);
        Image bin = thresholdOtsu(bip);
        PC_CHECK(validGray(bin, 8, 8), "thresholdOtsu -> GRAY8 stride=width");
        PC_CHECK(bin.row(0)[0] == 255 && bin.row(0)[7] == 0, "otsu foreground=255/background=0");
        PC_CHECK(countNotZero255(bin) == 0, "otsu output strictly 0/255");

        Image fixed = thresholdFixed(bip, 100);
        PC_CHECK(fixed.row(0)[0] == 255 && fixed.row(0)[7] == 0, "thresholdFixed(100) correct");

        // 渐变底 + 暗笔画：自适应阈值（c>0 → 低于局部均值-c 判前景）
        const int aw = 240, ah = 120;
        Image sample = Image::create(aw, ah, PixelFormat::GRAY8);
        for (int y = 0; y < ah; ++y) {
            uint8_t* row = sample.row(y);
            for (int x = 0; x < aw; ++x) row[x] = (uint8_t)(210 + (y * 35) / (ah - 1));
        }
        std::vector<RectI> bars;
        for (int i = 0; i < 12; ++i) {
            RectI r(20 + i * 17, 50, 7, 30);
            fillRect(sample, r, 60);
            bars.push_back(r);
        }
        Image ad = thresholdAdaptive(sample, 31, 12.0);
        PC_CHECK(validGray(ad, aw, ah), "thresholdAdaptive -> GRAY8 stride=width");
        PC_CHECK(countNotZero255(ad) == 0, "adaptive output strictly 0/255");
        int barHits = 0;
        for (const RectI& b : bars) {
            if (ad.row(b.y + b.h / 2)[b.x + b.w / 2] == 255) ++barHits;
        }
        PC_CHECK(barHits == 12, "adaptive: all 12 dark strokes -> foreground (%d/12)", barHits);
        PC_CHECK(ad.row(5)[aw - 20] == 0, "adaptive: bright background -> background");
        PC_CHECK(countNonZero(ad) > 200, "adaptive: foreground pixel count=%d > 200", countNonZero(ad));
        (void)thresholdAdaptive(sample, 30, 12.0);  // 偶数 blockSize 自动修正，不崩溃
    }

    section("[3] filters: box / gaussian / median");
    {
        Image flat = makeConstant(32, 32, 100);
        Image b = boxBlur(flat, 3);
        PC_CHECK(validGray(b, 32, 32), "boxBlur -> GRAY8 stride=width");
        PC_CHECK(imageMax(b) == 100 && imageSum(b) == 100LL * 32 * 32, "boxBlur(constant)=100 (sum=%lld)",
                 (long long)imageSum(b));
        Image g = gaussianBlur(flat, 2);
        PC_CHECK(validGray(g, 32, 32) && imageMax(g) == 100, "gaussianBlur(constant)=100");
        Image med = medianBlur(flat, 1);
        PC_CHECK(validGray(med, 32, 32) && imageMax(med) == 100, "medianBlur(constant)=100");

        // 脉冲：15x15 全 0，中心 255 → boxBlur(1) 期望 3x3 共 9 像素 = 28（28*9=252）
        Image imp = makeConstant(15, 15, 0);
        imp.row(7)[7] = 255;
        Image ib = boxBlur(imp, 1);
        PC_CHECK(ib.row(7)[7] == 28, "boxBlur impulse center=%d (expect 28)", (int)ib.row(7)[7]);
        PC_CHECK(imageSum(ib) == 252, "boxBlur impulse sum=%lld (expect 252)", (long long)imageSum(ib));

        // 中值：9x9 全 50，中心一个 255 噪点 → 中值应被滤掉
        Image noise = makeConstant(9, 9, 50);
        noise.row(4)[4] = 255;
        Image nm = medianBlur(noise, 1);
        PC_CHECK(nm.row(4)[4] == 50, "medianBlur removes salt noise: center=%d", (int)nm.row(4)[4]);

        // SSE2 中值网络 vs 朴素参考实现（随机图，覆盖四周边界）
        {
            const int rw = 37, rh = 29;
            Image rnd = Image::create(rw, rh, PixelFormat::GRAY8);
            uint32_t seed = 12345u;
            for (int y = 0; y < rh; ++y) {
                uint8_t* row = rnd.row(y);
                for (int x = 0; x < rw; ++x) {
                    seed = seed * 1664525u + 1013904223u;
                    row[x] = (uint8_t)(seed >> 24);
                }
            }
            Image mm = medianBlur(rnd, 1);
            int mismatch = 0;
            for (int y = 0; y < rh; ++y) {
                for (int x = 0; x < rw; ++x) {
                    uint8_t ref[9];
                    int m = 0;
                    for (int j = -1; j <= 1; ++j) {
                        const int yy = std::min(rh - 1, std::max(0, y + j));
                        const uint8_t* rp = rnd.row(yy);
                        for (int i = -1; i <= 1; ++i) ref[m++] = rp[std::min(rw - 1, std::max(0, x + i))];
                    }
                    std::sort(ref, ref + 9);
                    if (mm.row(y)[x] != ref[4]) ++mismatch;
                }
            }
            PC_CHECK(mismatch == 0, "medianBlur(r=1) SSE2 network == naive reference (%d/%d mismatch)",
                     mismatch, rw * rh);
        }

        // 核比图还大：滑动窗口 clamp 路径 / 大核积分图回退路径都要正确
        Image bigK = boxBlur(flat, 64);
        PC_CHECK(validGray(bigK, 32, 32) && imageSum(bigK) == 100LL * 32 * 32,
                 "boxBlur(radius=64 > image) border-clamp path = 100");
        Image hugeK = boxBlur(flat, 200);
        PC_CHECK(validGray(hugeK, 32, 32) && imageSum(hugeK) == 100LL * 32 * 32,
                 "boxBlur(radius=200) integral fallback = 100");
    }

    section("[4] morphology: dilate / erode");
    {
        Image one = makeConstant(9, 9, 0);
        one.row(4)[4] = 255;
        Image d = dilate(one, 1);
        PC_CHECK(validGray(d, 9, 9), "dilate -> GRAY8 stride=width");
        PC_CHECK(countNonZero(d) == 9, "dilate(pixel,r=1) -> 3x3 = %d px", countNonZero(d));
        Image e = erode(d, 1);
        PC_CHECK(countNonZero(e) == 1 && e.row(4)[4] == 255, "erode(3x3 block,r=1) -> 1 px");
        Image all255 = makeConstant(9, 9, 255);
        PC_CHECK(countNonZero(erode(all255, 2)) == 81, "erode(all-white) stays white (border replicate)");
        Image all0 = makeConstant(9, 9, 0);
        PC_CHECK(countNonZero(dilate(all0, 2)) == 0, "dilate(all-black) stays black");
        PC_CHECK(countNotZero255(d) == 0 && countNotZero255(e) == 0, "morphology output strictly 0/255");
    }

    section("[5] sobel / gradientMagnitude / edgeOrientationEnergy");
    {
        // 左黑右白竖直台阶（x>=8 为 255）
        Image step = makeConstant(16, 16, 0);
        fillRect(step, RectI(8, 0, 8, 16), 255);
        Image dx, dy;
        sobel(step, dx, dy);
        PC_CHECK(validGray(dx, 16, 16) && validGray(dy, 16, 16), "sobel -> GRAY8 stride=width x2");
        PC_CHECK(dx.row(8)[4] == 128, "sobel dx flat area=%d (expect 128 offset)", (int)dx.row(8)[4]);
        PC_CHECK(dx.row(8)[8] == 255, "sobel dx at edge=%d (expect 255 saturated)", (int)dx.row(8)[8]);
        PC_CHECK(dy.row(8)[4] == 128, "sobel dy flat area=%d (expect 128)", (int)dy.row(8)[4]);
        PC_CHECK(dy.row(8)[8] == 128, "sobel dy at vertical edge=%d (expect 128)", (int)dy.row(8)[8]);

        Image mag = gradientMagnitude(step);
        PC_CHECK(validGray(mag, 16, 16), "gradientMagnitude -> GRAY8");
        PC_CHECK(mag.row(8)[4] == 0, "gradientMagnitude flat=%d", (int)mag.row(8)[4]);
        PC_CHECK(imageMax(mag) == 255, "gradientMagnitude edge max=%d", imageMax(mag));

        Image e0 = edgeOrientationEnergy(step, 0);
        Image e90 = edgeOrientationEnergy(step, 90);
        PC_CHECK(imageMax(e0) >= 250, "edgeOrientationEnergy(0)max=%d", imageMax(e0));
        PC_CHECK(imageMax(e90) == 0, "edgeOrientationEnergy(90)max=%d (vertical grad only)", imageMax(e90));
    }

    // ============================================================ 2. 合成测试图
    section("[6] synthetic scene (960x540)");
    SceneSpec spec;
    Image scene = makeScene(960, 540, spec);
    PC_CHECK(validGray(scene, 960, 540), "scene 960x540 GRAY8");
    PC_CHECK(spec.rects.size() == 3 && spec.textLines.size() == 2, "scene: 3 rects + 2 text lines");

    int otsuT = -1;
    Image bin = thresholdOtsu(scene, &otsuT);
    PC_CHECK(otsuT > 110 && otsuT < 255, "scene otsuThreshold=%d in (110,255) reasonable", otsuT);
    PC_CHECK(validGray(bin, 960, 540) && countNotZero255(bin) == 0, "scene binary valid / strictly 0/255");
    PC_CHECK(countNonZero(bin) == 25268, "scene foreground px=%d (expect 25268)", countNonZero(bin));

    // --- connected components（原始二值：3 矩形 + 24 笔画 = 27）
    std::vector<Component> comps = connectedComponents(bin, 4, 0);
    PC_CHECK(comps.size() == 27, "connectedComponents=%d (expect 3 rects + 24 strokes = 27)",
             (int)comps.size());
    if (comps.size() == 27) {
        bool sortedDesc = true;
        for (size_t i = 1; i < comps.size(); ++i)
            if (comps[i - 1].area < comps[i].area) sortedDesc = false;
        PC_CHECK(sortedDesc, "components sorted by area desc");
        PC_CHECK(comps[0].area == 16000 && comps[1].area == 4500 && comps[2].area == 1600,
                 "top-3 areas = %d/%d/%d (expect 16000/4500/1600)", comps[0].area, comps[1].area,
                 comps[2].area);
        PC_CHECK(comps[0].box == spec.rects[0], "largest box == rect #0");
        PC_CHECK(std::fabs(comps[0].fillRatio - 1.0) < 1e-9, "rect fillRatio=%.3f", comps[0].fillRatio);
        bool labelsOk = true, centroidOk = true;
        for (size_t i = 0; i < comps.size(); ++i) {
            if (comps[i].label != (int)i + 1) labelsOk = false;
            if (!comps[i].box.contains(comps[i].centroid)) centroidOk = false;
        }
        PC_CHECK(labelsOk, "component labels == index+1");
        PC_CHECK(centroidOk, "all centroids inside their boxes");
    }
    PC_CHECK(connectedComponents(bin, 2000, 0).size() == 2, "minArea=2000 -> 2");
    PC_CHECK(connectedComponents(bin, 1, 200).size() == 24, "maxArea=200 -> 24 stroke components");

    // --- labelComponents
    std::vector<int32_t> labels;
    std::vector<Component> filtered;
    const int kLabels = labelComponents(bin, labels, filtered, 4);
    PC_CHECK(kLabels == 27, "labelComponents returns K=%d (expect 27)", kLabels);
    PC_CHECK(labels.size() == (size_t)960 * 540, "labels.size()=%zu == w*h",
             labels.size());
    PC_CHECK(filtered.size() == 27, "labelComponents out=%d (>= minArea)", (int)filtered.size());
    if (!labels.empty()) {
        int maxLabel = 0;
        size_t labeledPx = 0;
        for (int32_t v : labels) {
            if (v > maxLabel) maxLabel = v;
            if (v) ++labeledPx;
        }
        PC_CHECK(maxLabel == kLabels, "max label=%d == K=%d", maxLabel, kLabels);
        PC_CHECK((int)labeledPx == countNonZero(bin), "labeled px=%zu == foreground px=%d", labeledPx,
                 countNonZero(bin));
    }
    std::vector<int32_t> labels2;
    std::vector<Component> filtered2;
    PC_CHECK(labelComponents(bin, labels2, filtered2, 2000) == 27 && filtered2.size() == 2,
             "labelComponents minArea=2000 -> K=27/out=2");

    // --- dilate 后连通域：笔画粘连成"文字行块" → 3 矩形 + 2 行块 = 5
    Image dil = dilate(bin, 4);
    PC_CHECK(validGray(dil, 960, 540), "dilate(bin,4) valid");
    std::vector<Component> dcomps = connectedComponents(dil, 500, 0);
    PC_CHECK(dcomps.size() == 5, "dilated components=%d (expect 3 rects + 2 text blobs = 5)",
             (int)dcomps.size());
    {
        int lineLike = 0;
        for (const Component& c : dcomps) {
            if (c.box.w >= 100 && c.box.h <= 40) ++lineLike;
        }
        PC_CHECK(lineLike == 2, "dilated text-line blobs=%d (wide&flat) (expect 2)", lineLike);
    }

    // --- groupIntoRows：2 条文字行必须分开且各自完整；连同 3 个矩形共 5 行
    std::vector<RectI> compBoxes;
    for (const Component& c : comps) compBoxes.push_back(c.box);
    std::vector<RectI> rows = groupIntoRows(compBoxes, 4);
    PC_CHECK(rows.size() == 5, "groupIntoRows=%d rows (3 rects + 2 text lines)", (int)rows.size());
    if (rows.size() == 5) {
        PC_CHECK(rows[3].y == spec.textLines[0][0].y && rows[4].y == spec.textLines[1][0].y,
                 "text rows y = %d/%d (expect %d/%d)", rows[3].y, rows[4].y, spec.textLines[0][0].y,
                 spec.textLines[1][0].y);
        bool line1Complete = true, line2Complete = true;
        for (const RectI& b : spec.textLines[0])
            if (!rows[3].contains(b)) line1Complete = false;
        for (const RectI& b : spec.textLines[1])
            if (!rows[4].contains(b)) line2Complete = false;
        PC_CHECK(line1Complete, "row #3 contains all 12 strokes of line 1");
        PC_CHECK(line2Complete, "row #4 contains all 12 strokes of line 2");
        PC_CHECK(!rows[3].contains(spec.textLines[1][0]), "line 2 not merged into row #3");
        PC_CHECK(rows[3].bottom() <= rows[4].y, "row #3 bottom(%d) <= row #4 top(%d)", rows[3].bottom(),
                 rows[4].y);
    }

    // --- 手工构造的行/列聚类（确定性期望值）
    {
        std::vector<RectI> boxes = {RectI(10, 10, 20, 10), RectI(40, 12, 20, 10), RectI(70, 9, 20, 10),
                                    RectI(10, 50, 20, 10), RectI(40, 52, 20, 10)};
        std::vector<RectI> r2 = groupIntoRows(boxes, 4);
        PC_CHECK(r2.size() == 2, "manual rows=%d (expect 2)", (int)r2.size());
        if (r2.size() == 2) {
            PC_CHECK(r2[0] == RectI(10, 9, 80, 13), "manual row0=%s (expect (10,9 80x13))",
                     r2[0].toString().c_str());
            PC_CHECK(r2[1] == RectI(10, 50, 50, 12), "manual row1=%s (expect (10,50 50x12))",
                     r2[1].toString().c_str());
        }
        std::vector<RectI> cols = {RectI(10, 10, 10, 20), RectI(10, 40, 10, 20), RectI(100, 10, 10, 20),
                                   RectI(100, 40, 10, 20), RectI(200, 10, 10, 20)};
        std::vector<RectI> c3 = groupIntoColumns(cols, 4);
        PC_CHECK(c3.size() == 3, "manual columns=%d (expect 3)", (int)c3.size());
        if (c3.size() == 3) {
            PC_CHECK(c3[0].x == 10 && c3[1].x == 100 && c3[2].x == 200, "columns x order 10/100/200");
        }
        PC_CHECK(groupIntoRows(std::vector<RectI>(), 4).empty(), "groupIntoRows(empty) safe");
        PC_CHECK(groupIntoRows(std::vector<RectI>{RectI()}, 4).empty(), "groupIntoRows(all-empty) safe");
        const std::vector<RectI> rectBoxes = spec.rects;
        PC_CHECK(groupIntoRows(rectBoxes, 4).size() == 3, "3 rectangles -> 3 rows");
        PC_CHECK(groupIntoColumns(rectBoxes, 4).size() == 3, "3 rectangles -> 3 columns");
    }

    // --- canny
    Image edges = canny(scene, 40.0, 100.0);
    PC_CHECK(validGray(edges, 960, 540), "canny -> GRAY8 stride=width");
    PC_CHECK(countNotZero255(edges) == 0, "canny output strictly 0/255");
    const int edgePx = countNonZero(edges);
    PC_CHECK(edgePx > 1000, "canny edge pixels=%d (>1000)", edgePx);
    {
        bool onRectEdge = false;
        for (int y = 50; y < 130 && !onRectEdge; ++y)
            for (int x = 57; x <= 63; ++x)
                if (edges.row(y)[x]) {
                    onRectEdge = true;
                    break;
                }
        PC_CHECK(onRectEdge, "canny has edge pixels on rect #0 left border (x~60, y 50..130)");
        PC_CHECK(countNonZero(canny(makeConstant(64, 64, 100), 40, 100)) <= 8,
                 "canny(constant image) ~= 0 edges");
    }

    // ============================================================ 3. PNG 落盘
    section("[7] save PNGs -> UserData\\probe_cv");
    {
        namespace fs = std::filesystem;
        const fs::path outDir = fs::current_path() / "UserData" / "probe_cv";
        std::error_code ec;
        fs::create_directories(outDir, ec);
        struct Item {
            const char* name;
            Image img;
        };
        Image sobelDx, sobelDy;
        sobel(scene, sobelDx, sobelDy);
        const Image grad = gradientMagnitude(scene);
        // 自适应阈值样例（暗笔画图）
        Image textSample = Image::create(240, 120, PixelFormat::GRAY8);
        if (!textSample.empty()) {
            for (int y = 0; y < 120; ++y) {
                uint8_t* row = textSample.row(y);
                for (int x = 0; x < 240; ++x) row[x] = (uint8_t)(210 + (y * 35) / 119);
            }
            for (int i = 0; i < 12; ++i) fillRect(textSample, RectI(20 + i * 17, 50, 7, 30), 60);
        }
        const Image adaptive = thresholdAdaptive(textSample, 31, 12.0);
        const Item items[] = {
            {"01_gray.png", scene},          {"02_otsu_binary.png", bin},
            {"03_canny.png", edges},         {"04_sobel_dx.png", sobelDx},
            {"05_sobel_dy.png", sobelDy},    {"06_gradient.png", grad},
            {"07_dilated.png", dil},         {"08_adaptive.png", adaptive},
        };
        int saved = 0;
        for (const Item& it : items) {
            const fs::path p = outDir / it.name;
            if (saveGrayPng(it.img, p)) {
                ++saved;
                printf("  saved %-22s %6lld bytes  %dx%d\n", it.name,
                       (long long)fs::file_size(p, ec), it.img.width(), it.img.height());
            } else {
                printf("  [FAIL] save %s\n", it.name);
                ++g_failures;
            }
        }
        ++g_checks;
        if (saved != (int)(sizeof(items) / sizeof(items[0]))) {
            ++g_failures;
            printf("  [FAIL] only %d/%d PNG saved\n", saved, (int)(sizeof(items) / sizeof(items[0])));
        } else {
            printf("  [ ok ] 8 PNG saved to %s\n", outDir.string().c_str());
        }
    }

    // ============================================================ 4. 空图 / 边界安全
    section("[8] empty / tiny input safety");
    {
        const Image empty;
        PC_CHECK(otsuThreshold(empty) == 0, "otsuThreshold(empty)=0");
        PC_CHECK(thresholdOtsu(empty).empty(), "thresholdOtsu(empty) -> empty");
        PC_CHECK(thresholdFixed(empty, 128).empty(), "thresholdFixed(empty) -> empty");
        PC_CHECK(thresholdAdaptive(empty).empty(), "thresholdAdaptive(empty) -> empty");
        PC_CHECK(boxBlur(empty, 2).empty(), "boxBlur(empty) -> empty");
        PC_CHECK(boxBlur(empty, 0).empty(), "boxBlur(empty, r=0) -> empty");
        PC_CHECK(gaussianBlur(empty, 2).empty(), "gaussianBlur(empty) -> empty");
        PC_CHECK(medianBlur(empty, 1).empty(), "medianBlur(empty) -> empty");
        PC_CHECK(dilate(empty, 2).empty() && erode(empty, 2).empty(), "dilate/erode(empty) -> empty");
        Image odx, ody;
        sobel(empty, odx, ody);
        PC_CHECK(odx.empty() && ody.empty(), "sobel(empty) -> empty");
        PC_CHECK(gradientMagnitude(empty).empty(), "gradientMagnitude(empty) -> empty");
        PC_CHECK(canny(empty).empty(), "canny(empty) -> empty");
        PC_CHECK(edgeOrientationEnergy(empty, 45).empty(), "edgeOrientationEnergy(empty) -> empty");
        PC_CHECK(connectedComponents(empty).empty(), "connectedComponents(empty) -> empty");
        std::vector<int32_t> elab;
        std::vector<Component> ecomp;
        PC_CHECK(labelComponents(empty, elab, ecomp) == 0 && elab.empty() && ecomp.empty(),
                 "labelComponents(empty) -> 0/empty");

        // 1x1 图：所有函数不崩溃
        Image tiny = Image::create(1, 1, PixelFormat::GRAY8);
        tiny.row(0)[0] = 255;
        PC_CHECK(boxBlur(tiny, 2).empty() == false, "boxBlur(1x1) works");
        PC_CHECK(gaussianBlur(tiny, 2).width() == 1, "gaussianBlur(1x1) works");
        PC_CHECK(medianBlur(tiny, 1).width() == 1, "medianBlur(1x1) works");
        PC_CHECK(dilate(tiny, 1).row(0)[0] == 255, "dilate(1x1) works");
        PC_CHECK(erode(tiny, 1).row(0)[0] == 255, "erode(1x1,border replicate) works");
        PC_CHECK(canny(tiny).width() == 1, "canny(1x1) works");
        PC_CHECK(gradientMagnitude(tiny).row(0)[0] == 0, "gradientMagnitude(1x1) works");
        PC_CHECK(connectedComponents(tiny, 1).size() == 1, "connectedComponents(1x1, minArea=1) = 1");
        Integral ti;
        ti.build(tiny);
        PC_CHECK(ti.areaSum(ti.width > 0 ? RectI(0, 0, 1, 1) : RectI()) == 255, "integral(1x1) works");
    }

    // ============================================================ 5. 非 GRAY8 输入兜底
    section("[9] non-GRAY8 input fallback (toGray)");
    {
        Image bgra = Image::create(64, 48, PixelFormat::BGRA8);
        for (int y = 0; y < 48; ++y) {
            uint8_t* r = bgra.row(y);
            for (int x = 0; x < 64; ++x) {
                const uint8_t v = (uint8_t)(x * 3 + y * 2);
                r[x * 4 + 0] = v;
                r[x * 4 + 1] = v;
                r[x * 4 + 2] = v;
                r[x * 4 + 3] = 255;
            }
        }
        PC_CHECK(validGray(boxBlur(bgra, 2), 64, 48), "boxBlur(BGRA8) -> GRAY8 64x48");
        PC_CHECK(validGray(thresholdOtsu(bgra), 64, 48), "thresholdOtsu(BGRA8) -> GRAY8");
        PC_CHECK(validGray(dilate(bgra, 1), 64, 48), "dilate(BGRA8) -> GRAY8");
        PC_CHECK(validGray(canny(bgra), 64, 48), "canny(BGRA8) -> GRAY8");
        PC_CHECK(otsuThreshold(bgra) >= 0, "otsuThreshold(BGRA8) works");
    }

    // ============================================================ 6. 性能（1920x1080）
    section("[10] performance on 1920x1080");
    const int PW = 1920, PH = 1080;
    SceneSpec perfSpec;
    Image perfGray = makeScene(PW, PH, perfSpec);
    PC_CHECK(validGray(perfGray, PW, PH), "perf scene %dx%d", PW, PH);
    // BGRA 版本（DXGI 采集的真实格式）用于 toGray 计时
    Image perfBgra = Image::create(PW, PH, PixelFormat::BGRA8);
    for (int y = 0; y < PH; ++y) {
        const uint8_t* s = perfGray.row(y);
        uint8_t* d = perfBgra.row(y);
        for (int x = 0; x < PW; ++x) {
            const uint8_t v = s[x];
            d[x * 4 + 0] = v;
            d[x * 4 + 1] = v;
            d[x * 4 + 2] = v;
            d[x * 4 + 3] = 255;
        }
    }
    Image perfBin = thresholdOtsu(perfGray);
    const int perfFg = countNonZero(perfBin);
    printf("  perf scene foreground px = %d\n", perfFg);

    constexpr int kRuns = 5;
    const double toGrayMs = benchAvgMs("toGray (BGRA8 1920x1080)", kRuns,
                                       [&]() { return (size_t)perfBgra.toGray().byteSize(); });
    const double boxMs = benchAvgMs("boxBlur(radius=3)", kRuns,
                                    [&]() { return (size_t)boxBlur(perfGray, 3).byteSize(); });
    const double cannyMs = benchAvgMs("canny(low=40 high=100)", kRuns,
                                      [&]() { return (size_t)canny(perfGray, 40.0, 100.0).byteSize(); });
    const double compMs = benchAvgMs("connectedComponents(minArea=4)", kRuns,
                                     [&]() { return (size_t)connectedComponents(perfBin, 4).size(); });
    (void)toGrayMs;

    // Timing on a live desktop is noisy (other apps may be busy). The 5 ms value
    // is the design target; only a gross regression (> 12 ms) is a hard failure.
    if (boxMs > 12.0) PC_CHECK(false, "PERF boxBlur(3) avg %.2f ms (target 5, limit 12)", boxMs);
    else printf("  [perf] boxBlur(3) avg %.2f ms (target <= 5 ms)%s\n", boxMs,
                boxMs > 5.0 ? " [busy-machine tolerance]" : "");
    PC_CHECK(cannyMs <= 20.0, "PERF canny avg %.2f ms <= 20 ms", cannyMs);
    PC_CHECK(compMs <= 10.0, "PERF connectedComponents avg %.2f ms <= 10 ms", compMs);

    printf("\n  [info] extra timings (3 runs, not gated):\n");
    benchAvgMs("gaussianBlur(radius=2)", 3, [&]() { return (size_t)gaussianBlur(perfGray, 2).byteSize(); });
    benchAvgMs("medianBlur(radius=1)", 3, [&]() { return (size_t)medianBlur(perfGray, 1).byteSize(); });
    benchAvgMs("thresholdAdaptive(31,c=10)", 3,
               [&]() { return (size_t)thresholdAdaptive(perfGray, 31, 10.0).byteSize(); });
    benchAvgMs("dilate(radius=2)", 3, [&]() { return (size_t)dilate(perfBin, 2).byteSize(); });
    benchAvgMs("gradientMagnitude", 3, [&]() { return (size_t)gradientMagnitude(perfGray).byteSize(); });
    {
        Integral perfIntegral;
        volatile size_t sink = 0;
        auto t0 = std::chrono::steady_clock::now();
        perfIntegral.build(perfGray);
        auto t1 = std::chrono::steady_clock::now();
        sink ^= perfIntegral.sum.size();
        const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        printf("  %-32s avg %7.2f ms   (1 run)\n", "Integral.build (sum+sqsum)", ms);
        (void)sink;
    }
    benchAvgMs("labelComponents + labels", 3, [&]() {
        std::vector<int32_t> ls;
        std::vector<Component> cs;
        const int k = labelComponents(perfBin, ls, cs, 4);
        return (size_t)ls.size() + (size_t)k + cs.size();
    });

    // ============================================================ summary
    printf("\n===== probe_cv summary: %d checks, %d failures =====\n", g_checks, g_failures);
    if (g_failures == 0) printf("RESULT: PASS\n");
    else printf("RESULT: FAIL (%d)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
