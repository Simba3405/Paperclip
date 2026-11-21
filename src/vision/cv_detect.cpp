// paperclip/src/vision/cv_detect.cpp
// Structural detection for UI understanding: rectangle containers (buttons /
// cards / inputs / panels), text lines (SWT style), dominant colour, flatness
// and saliency.
//
// Owner: vision-cv-b.
// This translation unit is deliberately self-contained: the low level helpers
// (Sobel, Otsu, morphology-ish run analysis, connected components) live in an
// anonymous namespace instead of calling the public pc::cv primitives from
// cv_basic.cpp / cv_binary.cpp. That keeps the file independently linkable and
// testable while cv_a is still landing, and it lets us tune the primitives for
// UI screenshots (e.g. a very sensitive Sobel normalisation for 1px borders).

#include "paperclip/vision/cv.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "paperclip/core/log.h"

namespace pc {
namespace cv {

namespace {

// ------------------------------------------------------------------ helpers
inline int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
inline double clamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }

// Diagnostics switch: set PC_CV_TRACE=1 to print phase timings / counters.
inline bool cvTraceEnabled() {
    static int cached = -1;
    if (cached < 0) cached = std::getenv("PC_CV_TRACE") != nullptr ? 1 : 0;
    return cached == 1;
}
inline double nowMs() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

Image grayOf(const Image& img) {
    if (img.empty()) return Image();
    if (img.format() == PixelFormat::GRAY8) return img;
    return img.toGray();
}

// 256-bin Otsu. Returns the threshold that best separates the histogram.
int otsuFromHist(const int* hist, long long total) {
    if (total <= 0) return 0;
    double sumAll = 0;
    for (int i = 0; i < 256; i++) sumAll += (double)i * (double)hist[i];
    double sumB = 0;
    long long wB = 0;
    double bestVar = -1.0;
    int best = 0;
    for (int i = 0; i < 256; i++) {
        wB += hist[i];
        if (wB == 0) continue;
        long long wF = total - wB;
        if (wF == 0) break;
        sumB += (double)i * (double)hist[i];
        double mB = sumB / (double)wB;
        double mF = (sumAll - sumB) / (double)wF;
        double d = mB - mF;
        double var = (double)wB * (double)wF * d * d;
        if (var > bestVar) {
            bestVar = var;
            best = i;
        }
    }
    return best;
}

// ---------------------------------------------------------------------------
// Sobel gradient field over an arbitrary rectangle.
// magnitude = (|gx| + |dy|) / 2 saturated to 255. This is ~4x more sensitive
// than the classic sqrt(gx^2+gy^2)/4 normalisation, which is what lets us see
// 1px #E0E0E0 borders on a #FFFFFF panel while flat DXGI areas stay at exactly
// 0 (frames are pixel exact, no sensor noise).
// ---------------------------------------------------------------------------
struct GradField {
    int ox = 0, oy = 0, w = 0, h = 0;
    Image mag;
    std::vector<int16_t> gx, gy;   // optional, filled when wantDirs
    bool hasDirs = false;

    void build(const Image& gray, const RectI& area, bool wantDirs) {
        ox = area.x;
        oy = area.y;
        w = area.w;
        h = area.h;
        hasDirs = wantDirs;
        mag = Image::create(w, h, PixelFormat::GRAY8);
        if (mag.empty()) {
            w = h = 0;
            return;
        }
        if (wantDirs) {
            gx.assign((size_t)w * h, 0);
            gy.assign((size_t)w * h, 0);
        }
        const int W = gray.width(), H = gray.height();
        for (int y = 0; y < h; y++) {
            const int sy = oy + y;
            const uint8_t* r0 = gray.row(sy > 0 ? sy - 1 : 0);
            const uint8_t* r1 = gray.row(sy);
            const uint8_t* r2 = gray.row(sy + 1 < H ? sy + 1 : H - 1);
            uint8_t* mrow = mag.row(y);
            int16_t* gxr = wantDirs ? &gx[(size_t)y * w] : nullptr;
            int16_t* gyr = wantDirs ? &gy[(size_t)y * w] : nullptr;
            // Fast interior: no clamping needed when the ROI does not touch the
            // image border (the common full frame case only clamps 2 columns).
            const int xFast0 = (ox == 0) ? 1 : 0;
            const int xFast1 = (ox + w == W) ? w - 1 : w;
            for (int x = 0; x < xFast0; x++) {
                const int xl = 0, xr = ox + x + 1 < W ? ox + x + 1 : W - 1;
                const int sx = ox + x;
                int dx = (int)r0[xr] - (int)r0[xl] + 2 * ((int)r1[xr] - (int)r1[xl]) +
                         (int)r2[xr] - (int)r2[xl];
                int dy = (int)r2[xl] - (int)r0[xl] + 2 * ((int)r2[sx] - (int)r0[sx]) +
                         (int)r2[xr] - (int)r0[xr];
                int m = (std::abs(dx) + std::abs(dy)) >> 1;
                mrow[x] = (uint8_t)(m > 255 ? 255 : m);
                if (gxr) { gxr[x] = (int16_t)dx; gyr[x] = (int16_t)dy; }
            }
            for (int x = std::max(xFast0, 0); x < xFast1; x++) {
                const int sx = ox + x;
                const int a = r0[sx - 1], b = r0[sx], c = r0[sx + 1];
                const int d = r1[sx - 1], f = r1[sx + 1];
                const int g = r2[sx - 1], hh = r2[sx], i = r2[sx + 1];
                const int dx = (c - a) + 2 * (f - d) + (i - g);
                const int dy = (g - a) + 2 * (hh - b) + (i - c);
                int m = (std::abs(dx) + std::abs(dy)) >> 1;
                mrow[x] = (uint8_t)(m > 255 ? 255 : m);
                if (gxr) { gxr[x] = (int16_t)dx; gyr[x] = (int16_t)dy; }
            }
            for (int x = xFast1; x < w; x++) {
                const int sx = ox + x;
                const int xl = sx > 0 ? sx - 1 : 0;
                int xr;
                int dx, dy;
                if (ox + x + 1 < W) {
                    xr = ox + x + 1;
                    dx = (int)r0[xr] - (int)r0[xl] + 2 * ((int)r1[xr] - (int)r1[xl]) +
                         (int)r2[xr] - (int)r2[xl];
                    dy = (int)r2[xl] - (int)r0[xl] + 2 * ((int)r2[sx] - (int)r0[sx]) +
                         (int)r2[xr] - (int)r0[xr];
                } else {
                    // Right border of the image: replicate the last column
                    // (xr == sx), so also replicate the 3x3 right samples.
                    xr = W - 1;
                    dx = (int)r0[xr] - (int)r0[xl] + 2 * ((int)r1[xr] - (int)r1[xl]) +
                         (int)r2[xr] - (int)r2[xl];
                    dy = (int)r2[xl] - (int)r0[xl] + 2 * ((int)r2[sx] - (int)r0[sx]);
                }
                int m = (std::abs(dx) + std::abs(dy)) >> 1;
                mrow[x] = (uint8_t)(m > 255 ? 255 : m);
                if (gxr) { gxr[x] = (int16_t)dx; gyr[x] = (int16_t)dy; }
            }
        }
    }
};

// ---------------------------------------------------------------------------
// Horizontal line-segment extraction from a binary edge map.
// A horizontal run of >= minLen pixels becomes one segment; runs on adjacent
// rows with >= 60% x-overlap are merged into one thicker segment (2-3px borders
// / anti-aliased 1px borders collapse to a single line with a centre y).
// ---------------------------------------------------------------------------
struct HSeg {
    int x0 = 0;        // inclusive
    int x1 = 0;        // exclusive
    int y = 0;         // centre row
    int thick = 1;
    int lastRow = -1;
    int len() const { return x1 - x0; }
};

void extractHSegs(const Image& edge, int minLen, std::vector<HSeg>& out) {
    out.clear();
    const int w = edge.width(), h = edge.height();
    std::vector<HSeg> active;
    for (int y = 0; y < h; y++) {
        const uint8_t* row = edge.row(y);
        int x = 0;
        while (x < w) {
            while (x < w && row[x] == 0) x++;
            if (x >= w) break;
            const int x0 = x;
            while (x < w && row[x] != 0) x++;
            const int x1 = x;
            if (x1 - x0 < minLen) continue;
            int best = -1;
            int bestOv = 0;
            for (size_t i = 0; i < active.size(); i++) {
                const HSeg& s = active[i];
                const int ov = std::min(x1, s.x1) - std::max(x0, s.x0);
                if (ov <= bestOv) continue;
                const int uni = std::max(x1, s.x1) - std::min(x0, s.x0);
                if (uni > 0 && (double)ov / (double)uni >= 0.60) {
                    best = (int)i;
                    bestOv = ov;
                }
            }
            if (best >= 0) {
                HSeg& s = active[(size_t)best];
                const int n = s.thick + 1;
                s.y = (int)std::lround((s.y * (double)s.thick + (double)y) / (double)n);
                s.thick = n;
                s.x0 = std::min(s.x0, x0);
                s.x1 = std::max(s.x1, x1);
                s.lastRow = y;
            } else {
                HSeg s;
                s.x0 = x0;
                s.x1 = x1;
                s.y = y;
                s.thick = 1;
                s.lastRow = y;
                active.push_back(s);
            }
        }
        for (size_t i = 0; i < active.size();) {
            if (active[i].lastRow < y - 1) {
                out.push_back(active[i]);
                active.erase(active.begin() + (long)i);
            } else {
                ++i;
            }
        }
    }
    out.insert(out.end(), active.begin(), active.end());
}

// ---------------------------------------------------------------------------
// Box appearance statistics used for scoring.
// ---------------------------------------------------------------------------
struct BoxStats {
    int inMean = 0;
    int outMean = 0;
    int domLuma = 0;
    double fillFrac = 0;          // fraction of interior close to the dominant luma
    double interiorEdgeFrac = 0;  // fraction of interior pixels that are edges
    int borderStrength = 0;       // mean gradient magnitude sampled on the 4 sides
    int roundedVotes = 0;         // 0..4 corners that look rounded
};

void computeBoxStats(const Image& g, const GradField& f, int edgeThr, const RectI& box,
                     BoxStats& st) {
    const int pad = clampi(std::min(box.w, box.h) / 10, 2, 6);
    RectI inner(box.x + pad, box.y + pad, box.w - pad * 2, box.h - pad * 2);
    inner = inner.intersect(RectI(f.ox, f.oy, f.w, f.h));
    if (inner.w < 2) inner.w = 2;
    if (inner.h < 2) inner.h = 2;
    if (inner.right() > f.ox + f.w) inner.x = f.ox + f.w - inner.w;
    if (inner.bottom() > f.oy + f.h) inner.y = f.oy + f.h - inner.h;
    if (inner.x < f.ox) inner.x = f.ox;
    if (inner.y < f.oy) inner.y = f.oy;

    int hist[64] = {0};
    long long count = 0;
    long long sum = 0;
    long long edgeCount = 0;
    // Sampled statistics for big boxes: exact for buttons/inputs, a regular
    // subsample for cards/panels/windows. Keeps the per-candidate cost bounded
    // even on a 4K full-window candidate.
    const int innerArea = inner.area();
    int step = 1;
    while (step < 8 && innerArea / (step * step) > 12000) ++step;
    for (int y = inner.y; y < inner.bottom(); y += step) {
        const uint8_t* row = g.row(y);
        const uint8_t* magRow = f.mag.row(y - f.oy);
        for (int x = inner.x; x < inner.right(); x += step) {
            const int v = row[x];
            hist[(v >> 2) & 63]++;
            sum += v;
            ++count;
            if (magRow[x - f.ox] >= edgeThr) ++edgeCount;
        }
    }
    if (count <= 0) return;
    int domBin = 0;
    for (int i = 1; i < 64; i++) {
        if (hist[i] > hist[domBin]) domBin = i;
    }
    st.inMean = (int)(sum / count);
    st.domLuma = domBin * 4 + 2;
    long long near = 0;
    for (int i = std::max(0, domBin - 5); i <= std::min(63, domBin + 5); i++) near += hist[i];
    st.fillFrac = (double)near / (double)count;
    st.interiorEdgeFrac = (double)edgeCount / (double)count;

    // Exterior ring: box expanded by a few pixels minus the box itself.
    const int ring = 5;
    RectI outer = box.expanded(ring).intersect(RectI(f.ox, f.oy, f.w, f.h));
    long long outSum = 0, outCount = 0;
    const int innerExpand = 1;
    const RectI skip = box.expanded(innerExpand);
    const int rstep = outer.area() > 8000 ? 2 : 1;
    for (int y = outer.y; y < outer.bottom(); y += rstep) {
        const uint8_t* row = g.row(y);
        for (int x = outer.x; x < outer.right(); x += rstep) {
            if (x >= skip.x && x < skip.right() && y >= skip.y && y < skip.bottom()) continue;
            outSum += row[x];
            ++outCount;
        }
    }
    st.outMean = outCount > 0 ? (int)(outSum / outCount) : st.inMean;

    // Border strength: max magnitude within +-1 px of each side line.
    long long bSum = 0;
    long long bCount = 0;
    const int localX0 = box.x - f.ox, localX1 = box.right() - 1 - f.ox;
    const int localY0 = box.y - f.oy, localY1 = box.bottom() - 1 - f.oy;
    const int sstep = (box.w > 500 || box.h > 500) ? 4 : 2;
    // top / bottom sides (sample along x)
    for (int side = 0; side < 2; side++) {
        const int ly = side == 0 ? localY0 : localY1;
        if (ly < 0 || ly >= f.h) continue;
        for (int lx = localX0 + 2; lx <= localX1 - 2; lx += sstep) {
            int m = 0;
            for (int dy = -1; dy <= 1; dy++) {
                const int yy = ly + dy;
                if (yy < 0 || yy >= f.h) continue;
                const int xx = clampi(lx, 0, f.w - 1);
                m = std::max(m, (int)f.mag.row(yy)[xx]);
            }
            bSum += m;
            ++bCount;
        }
    }
    // left / right sides (sample along y)
    for (int side = 0; side < 2; side++) {
        const int lx = side == 0 ? localX0 : localX1;
        if (lx < 0 || lx >= f.w) continue;
        for (int ly = localY0 + 2; ly <= localY1 - 2; ly += sstep) {
            int m = 0;
            for (int dx = -1; dx <= 1; dx++) {
                const int xx = lx + dx;
                if (xx < 0 || xx >= f.w) continue;
                const int yy = clampi(ly, 0, f.h - 1);
                m = std::max(m, (int)f.mag.row(yy)[xx]);
            }
            bSum += m;
            ++bCount;
        }
    }
    st.borderStrength = bCount > 0 ? (int)(bSum / bCount) : 0;

    // Rounded corners: compare the corner patch with the interior fill colour
    // and the exterior background.
    st.roundedVotes = 0;
    if (box.w >= 16 && box.h >= 16 && std::abs(st.inMean - st.outMean) >= 8) {
        const int k = clampi(std::min(box.w, box.h) / 8, 3, 6);
        const int cs[4][2] = {{box.x, box.y},
                              {box.right() - 1 - k, box.y},
                              {box.x, box.bottom() - 1 - k},
                              {box.right() - 1 - k, box.bottom() - 1 - k}};
        int votes = 0;
        for (int c = 0; c < 4; c++) {
            int x0 = cs[c][0] + 1;
            int y0 = cs[c][1] + 1;
            int outside = 0, total = 0;
            for (int yy = y0; yy < y0 + k - 1; yy++) {
                if (yy < 0 || yy >= g.height()) continue;
                const uint8_t* row = g.row(yy);
                for (int xx = x0; xx < x0 + k - 1; xx++) {
                    if (xx < 0 || xx >= g.width()) continue;
                    const int v = row[xx];
                    if (std::abs(v - st.outMean) < std::abs(v - st.domLuma)) ++outside;
                    ++total;
                }
            }
            if (total > 0 && (double)outside / (double)total >= 0.5) ++votes;
        }
        st.roundedVotes = votes;
    }
}

// Search for a vertical border column inside [lo,hi] (local coords) using the
// x-gradient energy over the row band. Handles square buttons (border exactly
// at the segment end) as well as rounded / pill buttons (border pulled inward
// by the corner radius, where no long straight vertical run exists).
void findVerticalEdge(const GradField& f, int ly0, int ly1, int lo, int hi, int covThr,
                      int& outX, double& outCoverage, int& outEnergy) {
    outX = -1;
    outCoverage = 0;
    outEnergy = 0;
    lo = std::max(0, lo);
    hi = std::min(f.w - 1, hi);
    ly0 = clampi(ly0, 0, f.h - 1);
    ly1 = clampi(ly1, 0, f.h - 1);
    if (lo > hi || ly1 <= ly0) return;
    // Hard cap on rows scanned so a full-window candidate cannot make this
    // O(height * searchWidth) blow up on a busy screenshot.
    const int totalRows = ly1 - ly0 + 1;
    const int ystep = totalRows > 240 ? (totalRows + 239) / 240 : 1;
    int sampleCount = 0;
    for (int y = ly0; y <= ly1; y += ystep) ++sampleCount;
    if (sampleCount <= 0) return;
    for (int x = lo; x <= hi; x++) {
        long long energy = 0;
        int covered = 0;
        for (int y = ly0; y <= ly1; y += ystep) {
            const int e = (int)f.mag.row(y)[x];
            energy += e;
            if (e >= covThr) ++covered;
        }
        if (energy > outEnergy) {
            outEnergy = (int)(energy / sampleCount);
            outX = x;
            outCoverage = (double)covered / (double)sampleCount;
        }
    }
}

// ---------------------------------------------------------------------------
// SWT-style text line detection on an already cropped / scaled grayscale image.
// ---------------------------------------------------------------------------
struct CharComp {
    RectI box;
    int area = 0;
    float meanSW = 0;
};

struct LineGroup {
    std::vector<int> ids;
    RectI box;
};

std::vector<TextLine> swtTextLines(const Image& scan, int minH, int maxH) {
    std::vector<TextLine> out;
    if (scan.empty()) return out;
    const int W = scan.width(), H = scan.height();
    if (W < 6 || H < 6) return out;

    const bool trace = cvTraceEnabled();
    const double ts0 = trace ? nowMs() : 0.0;
    const double tStart = nowMs();   // always-on budget clock
    double tsGrad = 0, tsSwt = 0, tsComp = 0;
    long long edgePixels = 0;
    bool truncated = false;
    const long long kMaxEdgePixels = 200000;

    GradField f;
    f.build(scan, scan.bounds(), true);
    if (f.mag.empty()) return out;
    if (trace) tsGrad = nowMs();

    int hist[256] = {0};
    for (int y = 0; y < H; y++) {
        const uint8_t* row = f.mag.row(y);
        for (int x = 0; x < W; x++) hist[row[x]]++;
    }
    const int otsu = otsuFromHist(hist, (long long)W * H);
    const int thr = clampi(otsu, 24, 120);

    const int maxStroke = clampi(maxH / 4, 2, 20);
    const int maxRay = std::min(maxH + 2, maxStroke + 3);
    if (maxRay < 3) return out;

    std::vector<uint8_t> sw((size_t)W * H, 0);

    for (int y = 1; y < H - 1; y++) {
        if ((y & 31) == 31) {
            if (edgePixels > kMaxEdgePixels || nowMs() - tStart > 22.0) {
                truncated = true;
                break;
            }
        }
        const uint8_t* magRow = f.mag.row(y);
        const int16_t* gxRow = &f.gx[(size_t)y * W];
        const int16_t* gyRow = &f.gy[(size_t)y * W];
        for (int x = 1; x < W - 1; x++) {
            if (magRow[x] < (uint8_t)thr) continue;
            ++edgePixels;
            const int dx = gxRow[x];
            const int dy = gyRow[x];
            const int alen = std::abs(dx) + std::abs(dy);
            if (alen < 10) continue;
            const double inv = 1.0 / std::sqrt((double)dx * (double)dx + (double)dy * (double)dy);
            // Fixed-point (1/256 px) ray direction: avoids a lround per step.
            const int stepX = (int)std::lround((double)dx * inv * 256.0);
            const int stepY = (int)std::lround((double)dy * inv * 256.0);
            for (int t = 2; t <= maxRay; t++) {
                const int qx = x + (stepX * t >> 8);
                const int qy = y + (stepY * t >> 8);
                if (qx <= 0 || qy <= 0 || qx >= W - 1 || qy >= H - 1) break;
                if (f.mag.row(qy)[qx] < (uint8_t)thr) continue;
                const int16_t* qgx = &f.gx[(size_t)qy * W];
                const int16_t* qgy = &f.gy[(size_t)qy * W];
                const int dot = dx * (int)qgx[qx] + dy * (int)qgy[qx];
                if (dot > 0) break;   // same direction: not the opposite stroke edge
                if (t > maxStroke) break;
                const uint8_t width = (uint8_t)clampi(t, 1, 255);
                for (int u = 1; u <= t; u++) {
                    const int fx = x + (stepX * u >> 8);
                    const int fy = y + (stepY * u >> 8);
                    if (fx <= 0 || fy <= 0 || fx >= W - 1 || fy >= H - 1) break;
                    uint8_t& v = sw[(size_t)fy * W + fx];
                    if (v == 0 || width < v) v = width;
                }
                break;
            }
        }
    }

    // Stroke components (8-connected).
    if (trace) tsSwt = nowMs();
    std::vector<uint8_t> seen((size_t)W * H, 0);
    std::vector<int> stack;
    std::vector<CharComp> comps;
    for (int y = 0; y < H; y++) {
        if ((y & 63) == 63 && nowMs() - tStart > 30.0) {
            truncated = true;
            break;
        }
        const uint8_t* swRow = &sw[(size_t)y * W];
        for (int x = 0; x < W; x++) {
            const size_t idx = (size_t)y * W + x;
            if (swRow[x] == 0 || seen[idx]) continue;
            int minx = x, maxx = x, miny = y, maxy = y;
            int count = 0;
            long long sumSW = 0;
            stack.clear();
            stack.push_back((int)idx);
            seen[idx] = 1;
            while (!stack.empty()) {
                const int p = stack.back();
                stack.pop_back();
                const int px = p % W, py = p / W;
                ++count;
                sumSW += sw[(size_t)p];
                if (px < minx) minx = px;
                if (px > maxx) maxx = px;
                if (py < miny) miny = py;
                if (py > maxy) maxy = py;
                for (int dy = -1; dy <= 1; dy++) {
                    const int ny = py + dy;
                    if (ny < 0 || ny >= H) continue;
                    for (int dx = -1; dx <= 1; dx++) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = px + dx;
                        if (nx < 0 || nx >= W) continue;
                        const size_t ni = (size_t)ny * W + nx;
                        if (seen[ni] || sw[ni] == 0) continue;
                        seen[ni] = 1;
                        stack.push_back((int)ni);
                    }
                }
            }
            const int bw = maxx - minx + 1;
            const int bh = maxy - miny + 1;
            if (count < 3) continue;
            if (bh < std::max(2, minH * 45 / 100)) continue;
            if (bh > maxH * 3 / 2) continue;
            if (bw > maxH * 3) continue;
            const double fill = (double)count / (double)(bw * bh);
            if (fill > 0.88) continue;   // solid blob, not a stroke
            const double meanSW = (double)sumSW / (double)count;
            if (meanSW > maxStroke + 1) continue;
            CharComp cc;
            cc.box = RectI(minx, miny, bw, bh);
            cc.area = count;
            cc.meanSW = (float)meanSW;
            comps.push_back(cc);
            if (comps.size() >= 12000) {
                truncated = true;
                break;
            }
        }
        if (comps.size() >= 12000) break;
    }
    if (comps.size() < 2) return out;
    if (trace) tsComp = nowMs();

    std::sort(comps.begin(), comps.end(), [](const CharComp& a, const CharComp& b) {
        if (a.box.y != b.box.y) return a.box.y < b.box.y;
        return a.box.x < b.box.x;
    });

    // Cluster strokes into text lines: vertical overlap + similar height + a
    // small horizontal gap.
    std::vector<LineGroup> lines;
    for (size_t ci = 0; ci < comps.size(); ci++) {
        if ((ci & 255) == 255 && nowMs() - tStart > 36.0) {
            truncated = true;
            break;
        }
        const CharComp& c = comps[ci];
        int bestLine = -1;
        double bestGap = 1e18;
        for (size_t li = 0; li < lines.size(); li++) {
            const LineGroup& lg = lines[li];
            const int oy0 = std::max(lg.box.y, c.box.y);
            const int oy1 = std::min(lg.box.bottom(), c.box.bottom());
            const int ov = oy1 - oy0;
            if (ov <= 0) continue;
            const double refH = (double)std::min(lg.box.h, c.box.h);
            if ((double)ov < 0.45 * refH) continue;
            const double hr = (double)std::max(lg.box.h, c.box.h) / (double)std::max(1, std::min(lg.box.h, c.box.h));
            if (hr > 1.9) continue;
            // Keep strokes vertically centred on the line: prevents two
            // adjacent text lines being glued into one tall box.
            const int cc = c.box.y + c.box.h / 2;
            const int lc = lg.box.y + lg.box.h / 2;
            if (std::abs(cc - lc) > (int)(0.42 * (double)std::max(lg.box.h, c.box.h))) continue;
            int gap;
            if (c.box.x >= lg.box.right()) gap = c.box.x - lg.box.right();
            else if (lg.box.x >= c.box.right()) gap = lg.box.x - c.box.right();
            else gap = 0;
            const int maxGap = std::max(6, (int)(0.72 * (double)lg.box.h));
            if (gap > maxGap) continue;
            if ((double)gap < bestGap) {
                bestGap = (double)gap;
                bestLine = (int)li;
            }
        }
        if (bestLine < 0) {
            LineGroup lg;
            lg.ids.push_back((int)ci);
            lg.box = c.box;
            lines.push_back(lg);
        } else {
            LineGroup& lg = lines[(size_t)bestLine];
            lg.ids.push_back((int)ci);
            lg.box = lg.box.united(c.box);
        }
    }

    // Merge lines that were split by a word gap.
    bool merged = true;
    while (merged) {
        if (nowMs() - tStart > 40.0) {
            truncated = true;
            break;
        }
        merged = false;
        for (size_t i = 0; i < lines.size() && !merged; i++) {
            for (size_t j = i + 1; j < lines.size(); j++) {
                LineGroup& a = lines[i];
                LineGroup& b = lines[j];
                const int oy0 = std::max(a.box.y, b.box.y);
                const int oy1 = std::min(a.box.bottom(), b.box.bottom());
                const int ov = oy1 - oy0;
                if (ov <= 0) continue;
                if ((double)ov < 0.5 * (double)std::min(a.box.h, b.box.h)) continue;
                const double hr = (double)std::max(a.box.h, b.box.h) /
                                  (double)std::max(1, std::min(a.box.h, b.box.h));
                if (hr > 1.7) continue;
                int gap;
                if (b.box.x >= a.box.right()) gap = b.box.x - a.box.right();
                else if (a.box.x >= b.box.right()) gap = a.box.x - b.box.right();
                else gap = 0;
                const int maxGap = std::max(8, (int)(0.85 * (double)std::max(a.box.h, b.box.h)));
                if (gap > maxGap) continue;
                a.ids.insert(a.ids.end(), b.ids.begin(), b.ids.end());
                a.box = a.box.united(b.box);
                lines.erase(lines.begin() + (long)j);
                merged = true;
                break;
            }
        }
    }

    // Classify / filter lines.
    int classified = 0;
    for (const LineGroup& lg : lines) {
        if ((classified & 255) == 255 && nowMs() - tStart > 48.0) {
            truncated = true;
            break;
        }
        ++classified;
        if (classified > 4000) break;
        const int n = (int)lg.ids.size();
        if (n < 1) continue;
        const int bw = lg.box.w;
        const int bh = lg.box.h;
        if (bh < minH / 2 || bh > maxH * 3 / 2) continue;
        if (bw < 4) continue;
        const double estH = (double)bh * 0.90;   // glyph height minus vertical padding
        if (bw < (int)(estH * 0.40)) continue;

        // Sorted horizontally for word splitting / coverage.
        std::vector<int> ids = lg.ids;
        std::sort(ids.begin(), ids.end(), [&](int a, int b) { return comps[(size_t)a].box.x < comps[(size_t)b].box.x; });
        double areaSum = 0;
        double hSum = 0;
        double swSum = 0;
        int maxCompH = 0;
        for (int id : ids) {
            const CharComp& c = comps[(size_t)id];
            areaSum += (double)c.area;
            hSum += (double)c.box.h * (double)c.area;
            swSum += (double)c.meanSW * (double)c.area;
            maxCompH = std::max(maxCompH, c.box.h);
        }
        const double fill = areaSum / (double)(bw * bh);
        if (fill < 0.03 || fill > 0.62) continue;
        const int charCount = n;
        const double density = fill;
        int words = 1;
        for (size_t k = 1; k < ids.size(); k++) {
            const int gap = comps[(size_t)ids[k]].box.x - comps[(size_t)ids[k - 1]].box.right();
            if (gap > (int)(0.45 * estH)) ++words;
        }
        (void)density;
        // Vertical consistency: tall strokes should agree with the line box.
        if (maxCompH < estH * 0.60) continue;

        TextLine tl;
        tl.box = lg.box;
        tl.estHeight = (int)std::lround(estH);
        tl.wordCount = std::max(1, words);
        const double meanSW = areaSum > 0 ? swSum / areaSum : 1.0;
        tl.bold = meanSW / std::max(1.0, estH) > 0.20;
        // Confidence: more glyph pieces, tight height spread, high vertical
        // coverage and plausible fill all help.
        double conf = 0.34;
        conf += 0.18 * clamp01((double)charCount / 6.0);
        conf += 0.16 * clamp01((double)maxCompH / std::max(1.0, estH));
        conf += 0.14 * clamp01((double)charCount / (double)std::max(1, bw / 3));
        conf += 0.12 * clamp01(1.0 - std::abs(fill - 0.16) / 0.5);
        if (charCount < 2 && bw < estH * 0.75) conf -= 0.12;
        tl.confidence = (float)clamp01(conf);
        if (tl.confidence < 0.34f) continue;
        if (tl.estHeight < minH) continue;
        if (tl.estHeight > maxH) continue;
        out.push_back(tl);
        if (out.size() >= 400) break;
    }
    if (truncated) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            PC_LOGW("vision",
                    "detectTextLines budget hit on %dx%d: edges=%lld comps=%d -> partial results",
                    W, H, edgePixels, (int)comps.size());
        }
    }
    if (trace) {
        const double now = nowMs();
        std::printf(
            "[cv_detect] text %dx%d thr=%d: grad=%.2f swt=%.2f comps=%.2fms group=%.2fms | "
            "edges=%lld strokeComps=%d lines=%d trunc=%d total=%.2fms\n",
            W, H, thr, tsGrad - ts0, tsSwt - tsGrad, tsComp - tsSwt, now - tsComp, edgePixels,
            (int)comps.size(), (int)out.size(), (int)truncated, now - ts0);
    }
    return out;
}

// Nearest-neighbour half-size copy (kept private; placeholder while cv_a's
// area averaging is not available).
Image halfImage(const Image& src) {
    if (src.empty()) return Image();
    const int nw = std::max(1, src.width() / 2);
    const int nh = std::max(1, src.height() / 2);
    Image dst = Image::create(nw, nh, src.format());
    if (dst.empty()) return dst;
    const int bpp = src.channels();
    for (int y = 0; y < nh; y++) {
        const uint8_t* r0 = src.row(y * 2);
        const uint8_t* r1 = src.row(std::min(src.height() - 1, y * 2 + 1));
        uint8_t* d = dst.row(y);
        for (int x = 0; x < nw; x++) {
            const int sx0 = x * 2;
            const int sx1 = std::min(src.width() - 1, sx0 + 1);
            for (int c = 0; c < bpp; c++) {
                const int v = r0[(size_t)sx0 * bpp + c] + r0[(size_t)sx1 * bpp + c] +
                              r1[(size_t)sx0 * bpp + c] + r1[(size_t)sx1 * bpp + c];
                d[(size_t)x * bpp + c] = (uint8_t)(v / 4);
            }
        }
    }
    return dst;
}

}  // namespace

// ===========================================================================
// detectRectangles
// ===========================================================================
std::vector<RectCandidate> detectRectangles(const Image& gray, const RectI& roi, int minSize,
                                            int maxSize) {
    std::vector<RectCandidate> out;
    Image g = grayOf(gray);
    if (g.empty()) return out;
    minSize = std::max(2, minSize);
    maxSize = std::max(minSize, maxSize);
    RectI area = roi.empty() ? g.bounds() : roi.intersect(g.bounds());
    if (area.w < minSize || area.h < minSize) return out;

    // 1080p+ frames: detect on a half-resolution copy and map the boxes back.
    // This keeps detectRectangles within its <=25ms budget on full frames; the
    // returned boxes are accurate to ~+-2px, which is plenty for candidate
    // localisation (grounding/verification refine the exact click point).
    if ((long long)area.w * (long long)area.h > 1500000) {
        Image crop = (area == g.bounds()) ? g : g.crop(area);
        Image small = halfImage(crop);
        if (!small.empty() && small.width() >= minSize && small.height() >= minSize) {
            const int smin = std::max(2, minSize / 2);
            const int smax = std::max(smin + 1, maxSize / 2);
            std::vector<RectCandidate> sub = detectRectangles(small, RectI(), smin, smax);
            out.reserve(sub.size());
            for (const RectCandidate& c : sub) {
                RectCandidate m = c;
                m.box = RectI(c.box.x * 2 + area.x, c.box.y * 2 + area.y, c.box.w * 2,
                              c.box.h * 2);
                out.push_back(m);
            }
            return out;
        }
    }

    const bool trace = cvTraceEnabled();
    static int rectTraceCall = 0;
    const bool dumpDetail = trace && (rectTraceCall++ == 0);
    const double ts0 = trace ? nowMs() : 0.0;
    double tsGrad = 0, tsEdge = 0, tsSeg = 0;
    long long pairsTried = 0, pairsPassed = 0, statsComputed = 0;

    GradField f;
    f.build(g, area, false);
    if (f.mag.empty()) return out;
    if (trace) tsGrad = nowMs();

    // Edge threshold: Otsu on the magnitude histogram, clamped to a LOW band.
    // Desktop UI borders are often only 30-40 luma away from their background
    // (e.g. #D0D0D4 separator on #F3F3F3 chrome -> magnitude ~70), while a
    // strong bimodal histogram (text / saturated edges) drives Otsu far above
    // that. Clamping to <= 48 keeps faint 1px borders; flat DXGI pixels are
    // exactly 0 so there is no noise floor to fight.
    int hist[256] = {0};
    for (int y = 0; y < f.h; y += 2) {
        const uint8_t* row = f.mag.row(y);
        for (int x = 0; x < f.w; x += 2) hist[row[x]]++;
    }
    long long total = 0;
    for (int i = 0; i < 256; i++) total += hist[i];
    int thr = clampi(otsuFromHist(hist, total), 20, 48);

    Image edge = Image::create(f.w, f.h, PixelFormat::GRAY8);
    if (edge.empty()) return out;
    for (int y = 0; y < f.h; y++) {
        const uint8_t* src = f.mag.row(y);
        uint8_t* dst = edge.row(y);
        for (int x = 0; x < f.w; x++) dst[x] = src[x] >= thr ? (uint8_t)255 : (uint8_t)0;
    }

    const int minSeg = std::max(6, std::min(minSize * 2, 14));
    std::vector<HSeg> hs;
    if (trace) tsEdge = nowMs();
    extractHSegs(edge, minSeg, hs);
    if (trace) tsSeg = nowMs();
    if (hs.size() < 2) return out;
    // Hard cap: text-heavy / photo backgrounds can produce tens of thousands of
    // 1px runs. Real UI containers are bounded by the longest lines, so keeping
    // the longest 1500 segments preserves them and bounds the pairing cost.
    bool segTruncated = false;
    if (hs.size() > 1500) {
        std::partial_sort(hs.begin(), hs.begin() + 1500, hs.end(),
                          [](const HSeg& a, const HSeg& b) { return a.len() > b.len(); });
        hs.resize(1500);
        std::sort(hs.begin(), hs.end(), [](const HSeg& a, const HSeg& b) { return a.y < b.y; });
        segTruncated = true;
    }
    if (trace) {
        if (dumpDetail) {
            for (const HSeg& s : hs) {
                if (s.len() >= 100)
                    std::printf("  hseg y=%d x0=%d x1=%d len=%d thick=%d\n", s.y, s.x0, s.x1,
                                s.len(), s.thick);
            }
        }
    }

    // Work order: longest horizontal segments first. Real UI containers
    // (window chrome, panels, buttons) have long straight borders, while text
    // glyph fragments are short. If the time budget truncates the search, we
    // want the meaningful containers already collected.
    std::sort(hs.begin(), hs.end(), [](const HSeg& a, const HSeg& b) {
        if (a.len() != b.len()) return a.len() > b.len();
        return a.y < b.y;
    });

    // Hard work budgets: the pairing stage is O(segments^2) in the worst case.
    // These caps guarantee detectRectangles returns (with partial results)
    // instead of stalling on pathological screenshots.
    const double kPairBudgetMs = 14.0;
    const long long kMaxPairs = 260000;
    const long long kMaxStats = 800;
    const double tPairStart = nowMs();
    bool workTruncated = false;

    const int covThr = std::max(16, thr * 2);
    std::vector<RectCandidate> cands;
    const int n = (int)hs.size();
    bool stop = false;
    for (int i = 0; i < n && !stop; i++) {
        const HSeg& top = hs[(size_t)i];
        if (top.len() < minSeg) continue;
        for (int j = i + 1; j < n; j++) {
            ++pairsTried;
            if ((pairsTried & 1023) == 0) {
                if (pairsTried > kMaxPairs || nowMs() - tPairStart > kPairBudgetMs) {
                    workTruncated = true;
                    stop = true;
                    break;
                }
            }
            const HSeg& bot = hs[(size_t)j];
            const int hgt = bot.y - top.y;
            if (hgt < minSize) continue;
            if (hgt > maxSize) continue;   // segments are not y-sorted any more
            const int ov0 = std::max(top.x0, bot.x0);
            const int ov1 = std::min(top.x1, bot.x1);
            if (ov1 <= ov0) continue;
            const int uni = std::max(top.x1, bot.x1) - std::min(top.x0, bot.x0);
            if (uni <= 0 || (double)(ov1 - ov0) / (double)uni < 0.55) continue;
            const int spanX0 = std::min(top.x0, bot.x0);
            const int spanX1 = std::max(top.x1, bot.x1);
            const int spanW = spanX1 - spanX0;
            if (spanW < minSize || spanW > maxSize) continue;
            // Reject line pairs whose lengths differ a lot (different widgets).
            const double lenRatio = (double)std::min(top.len(), bot.len()) /
                                    (double)std::max(1, std::max(top.len(), bot.len()));
            if (lenRatio < 0.62) continue;
            if (top.len() < std::max(minSeg, spanW / 3)) continue;
            // Cheap coverage estimate from the two horizontal segments. Real
            // containers have lines spanning most of their width; this prunes
            // most text/photo line pairs before the expensive per-pair work.
            {
                const double covEst =
                    ((double)top.len() + (double)bot.len()) / (2.0 * (double)spanW);
                if (covEst < 0.60) continue;
            }

            const int maxRad = clampi(hgt / 2 + 3, 4, 40);
            const int ly0 = top.y + 1;
            const int ly1 = bot.y - 1;
            if (ly1 <= ly0) continue;
            int leftX = -1, rightX = -1;
            double leftCov = 0, rightCov = 0;
            int leftEnergy = 0, rightEnergy = 0;
            findVerticalEdge(f, ly0 - f.oy, ly1 - f.oy, spanX0 - maxRad - f.ox, spanX0 + 2 - f.ox,
                             covThr, leftX, leftCov, leftEnergy);
            // right search: from spanX1 - 2 to spanX1 + maxRad
            {
                int rx = -1;
                double rc = 0;
                int re = 0;
                findVerticalEdge(f, ly0 - f.oy, ly1 - f.oy, spanX1 - 2 - f.ox, spanX1 + maxRad - f.ox,
                                 covThr, rx, rc, re);
                rightX = rx;
                rightCov = rc;
                rightEnergy = re;
            }
            if (leftX < 0 || rightX < 0) continue;
            const int bx0 = leftX + f.ox;
            const int bx1 = rightX + f.ox;
            const int bw = bx1 - bx0 + 1;
            if (bw < minSize || bw > maxSize) continue;
            if (bw < spanW * 0.85) continue;
            // The horizontal segments must live inside the candidate box.
            if (bx0 > top.x0 + 2 || bx1 < top.x1 - 3) continue;
            RectI box(bx0, top.y, bw, bot.y - top.y + 1);
            if (box.w < minSize || box.h < minSize) continue;
            if (statsComputed >= kMaxStats) {
                workTruncated = true;
                stop = true;
                break;
            }
            ++pairsPassed;

            BoxStats st;
            ++statsComputed;
            computeBoxStats(g, f, thr, box, st);
            if (st.interiorEdgeFrac > 0.36) continue;   // dense text / texture
            if (st.fillFrac < 0.30) continue;
            const int contrast = std::abs(st.inMean - st.outMean);
            const int topThick = top.thick;
            const int botThick = bot.thick;
            const double thickRatio = (double)(topThick + botThick) * 0.5 /
                                      (double)std::max(1, std::min(box.w, box.h));
            if (std::min(box.w, box.h) < 20 && thickRatio > 0.10 && contrast < 25) continue;

            const double covTop = clamp01((double)top.len() / (double)bw);
            const double covBot = clamp01((double)bot.len() / (double)bw);
            const double covLeft = clamp01(leftCov);
            const double covRight = clamp01(rightCov);
            const double cov = 0.25 * (covTop + covBot + covLeft + covRight);
            const double fillAdj = clamp01((st.fillFrac - 0.30) / 0.65);
            const double contrastScore = clamp01((double)contrast / 35.0);
            const double strengthScore = clamp01((double)st.borderStrength / 80.0);
            const double aspect = (double)box.w / (double)box.h;
            double shapeScore = 1.0;
            if (aspect < 0.12 || aspect > 14.0) shapeScore = 0.4;
            if (box.area() < minSize * minSize * 2) shapeScore *= 0.7;
            double score = 0.34 * cov + 0.22 * fillAdj + 0.16 * contrastScore +
                           0.16 * strengthScore + 0.12 * shapeScore;
            // Rounded corners lose a bit of straight-line coverage; do not
            // penalise them twice.
            if (st.roundedVotes >= 3) score += 0.02;
            score = clamp01(score);
            if (dumpDetail && box.area() > 12000) {
                std::printf(
                    "  cand %-18s cov=%.2f (t%.2f b%.2f l%.2f r%.2f) fill=%.2f edge=%.2f "
                    "con=%d str=%d score=%.2f\n",
                    box.toString().c_str(), cov, covTop, covBot, covLeft, covRight, st.fillFrac,
                    st.interiorEdgeFrac, contrast, st.borderStrength, score);
            }
            if (score < 0.30) continue;

            RectCandidate rc;
            rc.box = box;
            rc.score = (float)score;
            rc.borderStrength = st.borderStrength;
            rc.filled = st.fillFrac >= 0.55;
            rc.rounded = st.roundedVotes >= 3;
            cands.push_back(rc);
            if (cands.size() >= 2000) {
                workTruncated = true;
                stop = true;
                break;
            }
        }
    }
    if (segTruncated || workTruncated) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            PC_LOGW("vision",
                    "detectRectangles budget hit on %dx%d: segs=%d pairs=%lld stats=%lld -> "
                    "partial results (%d candidates)",
                    f.w, f.h, (int)hs.size(), pairsTried, statsComputed, (int)cands.size());
        }
    }
    if (cands.empty()) return out;

    std::sort(cands.begin(), cands.end(),
              [](const RectCandidate& a, const RectCandidate& b) { return a.score > b.score; });
    for (const RectCandidate& c : cands) {
        bool dup = false;
        for (const RectCandidate& a : out) {
            if (rectIoU(a.box, c.box) > 0.70) {
                dup = true;
                break;
            }
        }
        if (!dup) out.push_back(c);
        if (out.size() >= 128) break;
    }
    if (trace) {
        const double now = nowMs();
        std::printf(
            "[cv_detect] rect %.0fx%.0f: grad=%.2f edge=%.2f segs=%.2f pair+stats=%.2fms | "
            "segs=%d pairs=%lld passed=%lld stats=%lld cands=%d kept=%d trunc=%d%d total=%.2fms\n",
            (double)f.w, (double)f.h, tsGrad - ts0, tsEdge - tsGrad, tsSeg - tsEdge, now - tsSeg,
            (int)hs.size(), pairsTried, pairsPassed, statsComputed, (int)cands.size(),
            (int)out.size(), (int)segTruncated, (int)workTruncated, now - ts0);
    }
    return out;
}

// ===========================================================================
// detectTextLines
// ===========================================================================
std::vector<TextLine> detectTextLines(const Image& gray, const RectI& roi, int minHeight,
                                      int maxHeight) {
    std::vector<TextLine> out;
    Image g = grayOf(gray);
    if (g.empty()) return out;
    const int minH = std::max(2, minHeight);
    const int maxH = std::max(minH + 1, maxHeight);
    RectI area = roi.empty() ? g.bounds() : roi.intersect(g.bounds());
    if (area.w < 6 || area.h < 6) return out;

    Image scan = (area == g.bounds()) ? g : g.crop(area);
    if (scan.empty()) return out;
    int scale = 1;
    const long long px = (long long)area.w * (long long)area.h;
    // 1080p+ frames: text lines are still comfortably detectable at half
    // resolution (the header explicitly allows this) and it keeps the whole
    // detector within the 30ms budget.
    if (px > 1200000) {
        scan = halfImage(scan);
        scale = 2;
        if (scan.empty()) return out;
    }

    const int scanMinH = std::max(2, minH / scale);
    const int scanMaxH = std::max(scanMinH + 1, maxH / scale);
    std::vector<TextLine> lines = swtTextLines(scan, scanMinH, scanMaxH);

    const int ox = area.x;
    const int oy = area.y;
    for (const TextLine& tl : lines) {
        TextLine r = tl;
        r.box = RectI(tl.box.x * scale + ox, tl.box.y * scale + oy, tl.box.w * scale,
                      tl.box.h * scale);
        r.estHeight = tl.estHeight * scale;
        if (r.estHeight < minH || r.estHeight > maxH) continue;
        r.confidence = tl.confidence;
        out.push_back(r);
        if (out.size() >= 400) break;
    }
    std::sort(out.begin(), out.end(), [](const TextLine& a, const TextLine& b) {
        if (a.box.y != b.box.y) return a.box.y < b.box.y;
        return a.box.x < b.box.x;
    });
    return out;
}

// ===========================================================================
// dominantColor
// ===========================================================================
uint32_t dominantColor(const Image& img, const RectI& r) {
    if (img.empty()) return 0;
    RectI area = r.empty() ? img.bounds() : r.intersect(img.bounds());
    if (area.empty()) return 0;
    struct Bin {
        uint32_t n = 0;
        uint64_t sumR = 0, sumG = 0, sumB = 0;
    };
    std::vector<Bin> bins(4096);
    const int bpp = img.channels();
    for (int y = area.y; y < area.bottom(); y++) {
        const uint8_t* row = img.row(y);
        switch (img.format()) {
            case PixelFormat::BGRA8:
                for (int x = area.x; x < area.right(); x++) {
                    const uint8_t* p = row + (size_t)x * 4;
                    if (p[3] < 16) continue;
                    const uint32_t key = ((uint32_t)(p[2] >> 4) << 8) |
                                         ((uint32_t)(p[1] >> 4) << 4) | (uint32_t)(p[0] >> 4);
                    Bin& b = bins[key];
                    b.n++;
                    b.sumR += p[2];
                    b.sumG += p[1];
                    b.sumB += p[0];
                }
                break;
            case PixelFormat::RGBA8:
                for (int x = area.x; x < area.right(); x++) {
                    const uint8_t* p = row + (size_t)x * 4;
                    if (p[3] < 16) continue;
                    const uint32_t key = ((uint32_t)(p[0] >> 4) << 8) |
                                         ((uint32_t)(p[1] >> 4) << 4) | (uint32_t)(p[2] >> 4);
                    Bin& b = bins[key];
                    b.n++;
                    b.sumR += p[0];
                    b.sumG += p[1];
                    b.sumB += p[2];
                }
                break;
            case PixelFormat::RGB24:
                for (int x = area.x; x < area.right(); x++) {
                    const uint8_t* p = row + (size_t)x * 3;
                    const uint32_t key = ((uint32_t)(p[0] >> 4) << 8) |
                                         ((uint32_t)(p[1] >> 4) << 4) | (uint32_t)(p[2] >> 4);
                    Bin& b = bins[key];
                    b.n++;
                    b.sumR += p[0];
                    b.sumG += p[1];
                    b.sumB += p[2];
                }
                break;
            case PixelFormat::GRAY8:
                for (int x = area.x; x < area.right(); x++) {
                    const int v = row[x];
                    const uint32_t q = (uint32_t)(v >> 4);
                    const uint32_t key = (q << 8) | (q << 4) | q;
                    Bin& b = bins[key];
                    b.n++;
                    b.sumR += (uint64_t)v;
                    b.sumG += (uint64_t)v;
                    b.sumB += (uint64_t)v;
                }
                break;
        }
    }
    (void)bpp;
    uint32_t best = 0;
    for (uint32_t i = 1; i < bins.size(); i++) {
        if (bins[i].n > bins[best].n) best = i;
    }
    if (bins[best].n == 0) return 0;
    const uint32_t n = bins[best].n;
    const uint32_t rr = (uint32_t)(bins[best].sumR / n);
    const uint32_t gg = (uint32_t)(bins[best].sumG / n);
    const uint32_t bb = (uint32_t)(bins[best].sumB / n);
    return 0xFF000000u | (rr << 16) | (gg << 8) | bb;
}

// ===========================================================================
// isFlatRegion
// ===========================================================================
bool isFlatRegion(const Image& img, const RectI& r, double maxStdDev) {
    if (img.empty()) return false;
    RectI area = r.empty() ? img.bounds() : r.intersect(img.bounds());
    if (area.empty()) return false;
    Image crop = img.crop(area);
    if (crop.empty()) return false;
    Image g = grayOf(crop);
    if (g.empty()) return false;
    double sum = 0, sq = 0;
    long long n = 0;
    for (int y = 0; y < g.height(); y++) {
        const uint8_t* row = g.row(y);
        for (int x = 0; x < g.width(); x++) {
            const double v = (double)row[x];
            sum += v;
            sq += v * v;
            ++n;
        }
    }
    if (n <= 0) return false;
    const double mean = sum / (double)n;
    double var = sq / (double)n - mean * mean;
    if (var < 0) var = 0;
    return std::sqrt(var) <= maxStdDev;
}

// ===========================================================================
// saliencyMap
// ===========================================================================
Image saliencyMap(const Image& img) {
    if (img.empty()) return Image();
    Image g = grayOf(img);
    if (g.empty()) return Image();
    const int fullW = g.width(), fullH = g.height();

    int scale = 1;
    Image work = g;
    if ((long long)fullW * fullH > 400000) {
        work = halfImage(g);
        scale = 2;
        if (work.empty()) return Image();
    }
    const int w = work.width(), h = work.height();
    if (w < 4 || h < 4) {
        Image flat = Image::create(fullW, fullH, PixelFormat::GRAY8);
        return flat;
    }

    GradField f;
    f.build(work, work.bounds(), false);
    if (f.mag.empty()) return Image();

    double lumaSum = 0;
    for (int y = 0; y < h; y++) {
        const uint8_t* row = work.row(y);
        for (int x = 0; x < w; x++) lumaSum += (double)row[x];
    }
    const double globalMean = lumaSum / (double)(w * h);

    const int radius = 7;
    std::vector<int64_t> colSum(w, 0);    // luma column sums for the vertical window
    std::vector<int64_t> colSq(w, 0);     // squared luma column sums
    std::vector<int64_t> colMag(w, 0);    // magnitude column sums
    std::vector<uint16_t> score((size_t)w * h, 0);
    uint16_t maxScore = 0;

    for (int y = 0; y < h; y++) {
        const int addY = y + radius;
        const int subY = y - radius - 1;
        if (addY < h) {
            const uint8_t* gr = work.row(addY);
            const uint8_t* mr = f.mag.row(addY);
            for (int x = 0; x < w; x++) {
                const int64_t v = gr[x];
                colSum[x] += v;
                colSq[x] += v * v;
                colMag[x] += mr[x];
            }
        }
        if (subY >= 0) {
            const uint8_t* gr = work.row(subY);
            const uint8_t* mr = f.mag.row(subY);
            for (int x = 0; x < w; x++) {
                const int64_t v = gr[x];
                colSum[x] -= v;
                colSq[x] -= v * v;
                colMag[x] -= mr[x];
            }
        }
        const int x0 = std::max(0, 0 - radius);
        (void)x0;
        int64_t s = 0, sq = 0, mg = 0;
        int cnt = 0;
        const int firstX1 = std::min(w - 1, radius);
        for (int x = 0; x <= firstX1; x++) {
            s += colSum[x];
            sq += colSq[x];
            mg += colMag[x];
            ++cnt;
        }
        for (int x = 0; x < w; x++) {
            if (x > 0) {
                const int addX = x + radius;
                const int subX = x - radius - 1;
                if (addX < w) {
                    s += colSum[addX];
                    sq += colSq[addX];
                    mg += colMag[addX];
                    ++cnt;
                }
                if (subX >= 0) {
                    s -= colSum[subX];
                    sq -= colSq[subX];
                    mg -= colMag[subX];
                    --cnt;
                }
            }
            const uint8_t* row = work.row(y);
            const double mean = (double)s / (double)std::max(1, cnt);
            const double var = (double)sq / (double)std::max(1, cnt) - mean * mean;
            const double localStd = var > 0 ? std::sqrt(var) : 0.0;
            const double edgeDensity = (double)mg / (double)std::max(1, cnt) / 255.0;
            const double diff = std::abs((double)row[x] - globalMean) / 255.0;
            const double sc = 0.50 * clamp01(edgeDensity) + 0.30 * clamp01(diff) +
                              0.20 * clamp01(localStd / 128.0);
            const uint16_t q = (uint16_t)clampi((int)std::lround(clamp01(sc) * 65535.0), 0, 65535);
            score[(size_t)y * w + x] = q;
            if (q > maxScore) maxScore = q;
        }
    }

    Image out = Image::create(fullW, fullH, PixelFormat::GRAY8);
    if (out.empty()) return out;
    if (maxScore == 0) return out;
    const double norm = 255.0 / (double)maxScore;
    if (scale == 1) {
        for (int y = 0; y < h; y++) {
            const uint16_t* sr = &score[(size_t)y * w];
            uint8_t* dr = out.row(y);
            for (int x = 0; x < w; x++) dr[x] = (uint8_t)clampi((int)std::lround(sr[x] * norm), 0, 255);
        }
    } else {
        // Bilinear upsample of the heat map.
        for (int y = 0; y < fullH; y++) {
            const double fy = ((double)y + 0.5) / 2.0 - 0.5;
            int y0 = (int)std::floor(fy);
            double wy = fy - (double)y0;
            int y1 = std::min(y0 + 1, h - 1);
            if (y0 < 0) { y0 = 0; wy = 0; }
            uint8_t* dr = out.row(y);
            for (int x = 0; x < fullW; x++) {
                const double fx = ((double)x + 0.5) / 2.0 - 0.5;
                int x0 = (int)std::floor(fx);
                double wx = fx - (double)x0;
                int x1 = std::min(x0 + 1, w - 1);
                if (x0 < 0) { x0 = 0; wx = 0; }
                const double top = (double)score[(size_t)y0 * w + x0] * (1.0 - wx) +
                                   (double)score[(size_t)y0 * w + x1] * wx;
                const double bot = (double)score[(size_t)y1 * w + x0] * (1.0 - wx) +
                                   (double)score[(size_t)y1 * w + x1] * wx;
                dr[x] = (uint8_t)clampi((int)std::lround((top * (1.0 - wy) + bot * wy) * norm), 0, 255);
            }
        }
    }
    return out;
}

}  // namespace cv
}  // namespace pc
