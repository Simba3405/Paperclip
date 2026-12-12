// paperclip/src/vision/cv_diff.cpp
// Frame differencing / change verification primitives. These are the building
// blocks the action verifier uses to decide "did the click actually change the
// screen?".
//
// Owner: vision-cv-b.
// Self-contained: the luma difference is fused into the diff loop as
//      |77*dR + 150*dG + 29*dB| >> 8   (one pass, no full grayscale copy)
// so a 1080p BGRA pair is compared in ~8ms. Connected components and binary
// morphology are private helpers (anonymous namespace) because the public ones
// belong to cv_binary.cpp.

#include "paperclip/vision/cv.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace pc {
namespace cv {

namespace {

inline int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

Image grayOf(const Image& img) {
    if (img.empty()) return Image();
    if (img.format() == PixelFormat::GRAY8) return img;
    return img.toGray();
}

struct DiffAccum {
    long long count = 0;
    int minX = INT_MAX;
    int minY = INT_MAX;
    int maxX = -1;
    int maxY = -1;
    inline void hit(int x, int y) {
        ++count;
        if (x < minX) minX = x;
        if (x > maxX) maxX = x;
        if (y < minY) minY = y;
        if (y > maxY) maxY = y;
    }
};

// Width (in bytes) of one pixel for a given format.
template <PixelFormat F>
constexpr int pxBytes() {
    if constexpr (F == PixelFormat::GRAY8) return 1;
    if constexpr (F == PixelFormat::RGB24) return 3;
    return 4;
}

// Luma difference of the same-format pair from channel differences, in one
// pass. |77*dR + 150*dG + 29*dB| >> 8 is within ~1 of the exact difference of
// the two (rounded) luminance values - irrelevant for a 24-level threshold.
template <PixelFormat F>
inline int lumaDiff(const uint8_t* pa, const uint8_t* pb) {
    if constexpr (F == PixelFormat::GRAY8) {
        return std::abs((int)pa[0] - (int)pb[0]);
    } else if constexpr (F == PixelFormat::BGRA8) {
        const int d = 77 * ((int)pa[2] - (int)pb[2]) + 150 * ((int)pa[1] - (int)pb[1]) +
                      29 * ((int)pa[0] - (int)pb[0]);
        return std::abs(d) >> 8;
    } else if constexpr (F == PixelFormat::RGBA8) {
        const int d = 77 * ((int)pa[0] - (int)pb[0]) + 150 * ((int)pa[1] - (int)pb[1]) +
                      29 * ((int)pa[2] - (int)pb[2]);
        return std::abs(d) >> 8;
    } else {   // RGB24
        const int d = 77 * ((int)pa[0] - (int)pb[0]) + 150 * ((int)pa[1] - (int)pb[1]) +
                      29 * ((int)pa[2] - (int)pb[2]);
        return std::abs(d) >> 8;
    }
}

// Full diff pass: writes changed mask pixels and accumulates count + bbox.
template <PixelFormat F>
void diffMasked(const Image& a, const Image& b, const RectI& area, int thr, Image& mask,
                DiffAccum& acc) {
    const int bpp = pxBytes<F>();
    for (int y = area.y; y < area.bottom(); y++) {
        const uint8_t* ra = a.row(y);
        const uint8_t* rb = b.row(y);
        uint8_t* dst = mask.row(y);
        if constexpr (F == PixelFormat::GRAY8) {
            for (int x = area.x; x < area.right(); x++) {
                if (std::abs((int)ra[x] - (int)rb[x]) > thr) {
                    dst[x] = 255;
                    acc.hit(x, y);
                }
            }
        } else {
            const uint8_t* pa = ra + (size_t)area.x * bpp;
            const uint8_t* pb = rb + (size_t)area.x * bpp;
            for (int x = area.x; x < area.right(); x++, pa += bpp, pb += bpp) {
                if (lumaDiff<F>(pa, pb) > thr) {
                    dst[x] = 255;
                    acc.hit(x, y);
                }
            }
        }
    }
}

// Count-only diff pass (changedRatio): no mask writes.
template <PixelFormat F>
long long diffCount(const Image& a, const Image& b, const RectI& area, int thr) {
    const int bpp = pxBytes<F>();
    long long count = 0;
    for (int y = area.y; y < area.bottom(); y++) {
        const uint8_t* ra = a.row(y);
        const uint8_t* rb = b.row(y);
        if constexpr (F == PixelFormat::GRAY8) {
            for (int x = area.x; x < area.right(); x++) {
                if (std::abs((int)ra[x] - (int)rb[x]) > thr) ++count;
            }
        } else {
            const uint8_t* pa = ra + (size_t)area.x * bpp;
            const uint8_t* pb = rb + (size_t)area.x * bpp;
            for (int x = area.x; x < area.right(); x++, pa += bpp, pb += bpp) {
                if (lumaDiff<F>(pa, pb) > thr) ++count;
            }
        }
    }
    return count;
}

// ---------------------------------------------------------------------------
// 8-connected component labelling on a GRAY8 binary image (0 = background).
// `limit` bounds the scan (all change pixels live inside the diff bbox, so this
// turns the full-frame scan into a tiny local one).
// ---------------------------------------------------------------------------
std::vector<Component> components8(const Image& bin, int minArea, int maxArea, const RectI& limit) {
    std::vector<Component> out;
    if (bin.empty()) return out;
    const int w = bin.width(), h = bin.height();
    RectI scan = (limit.empty() ? bin.bounds() : limit.intersect(bin.bounds()));
    if (scan.empty()) return out;
    std::vector<uint8_t> seen((size_t)scan.w * scan.h, 0);
    std::vector<int> stack;
    for (int y = scan.y; y < scan.bottom(); y++) {
        const uint8_t* row = bin.row(y);
        for (int x = scan.x; x < scan.right(); x++) {
            const size_t idx = (size_t)(y - scan.y) * scan.w + (x - scan.x);
            if (row[x] == 0 || seen[idx]) continue;
            int minX = x, maxX = x, minY = y, maxY = y;
            long long area = 0;
            long long sumX = 0, sumY = 0;
            stack.clear();
            stack.push_back(idx > (size_t)INT_MAX ? INT_MAX : (int)idx);
            seen[idx] = 1;
            while (!stack.empty()) {
                const int p = stack.back();
                stack.pop_back();
                const int px = scan.x + p % scan.w;
                const int py = scan.y + p / scan.w;
                ++area;
                sumX += px;
                sumY += py;
                if (px < minX) minX = px;
                if (px > maxX) maxX = px;
                if (py < minY) minY = py;
                if (py > maxY) maxY = py;
                for (int dy = -1; dy <= 1; dy++) {
                    const int ny = py + dy;
                    if (ny < scan.y || ny >= scan.bottom()) continue;
                    const uint8_t* nrow = bin.row(ny);
                    for (int dx = -1; dx <= 1; dx++) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = px + dx;
                        if (nx < scan.x || nx >= scan.right()) continue;
                        const size_t ni = (size_t)(ny - scan.y) * scan.w + (nx - scan.x);
                        if (seen[ni] || nrow[nx] == 0) continue;
                        seen[ni] = 1;
                        stack.push_back(ni > (size_t)INT_MAX ? INT_MAX : (int)ni);
                    }
                }
            }
            if (area < (long long)minArea) continue;
            if (maxArea > 0 && area > (long long)maxArea) continue;
            Component c;
            c.box = RectI(minX, minY, maxX - minX + 1, maxY - minY + 1);
            c.area = (int)area;
            c.label = (int)out.size() + 1;
            c.fillRatio = c.box.area() > 0 ? (double)area / (double)c.box.area() : 0.0;
            c.centroid = PointI((int)(sumX / area), (int)(sumY / area));
            out.push_back(c);
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Binary morphology helpers for cleanBinary: horizontal run-length passes (O(n))
// and vertical window passes with early exit (masks are usually sparse).
// Only 0 / non-zero are considered; output is always 0 / 255.
// ---------------------------------------------------------------------------
void morphH(const Image& in, Image& out, int r, bool erode) {
    const int w = in.width(), h = in.height();
    for (int y = 0; y < h; y++) {
        const uint8_t* src = in.row(y);
        uint8_t* dst = out.row(y);
        memset(dst, 0, (size_t)w);
        int x = 0;
        while (x < w) {
            while (x < w && src[x] == 0) x++;
            if (x >= w) break;
            const int a = x;
            while (x < w && src[x] != 0) x++;
            const int b = x - 1;
            int na, nb;
            if (erode) {
                na = a + r;
                nb = b - r;
            } else {
                na = a - r;
                nb = b + r;
            }
            na = clampi(na, 0, w - 1);
            nb = clampi(nb, 0, w - 1);
            if (nb >= na) memset(dst + na, 255, (size_t)(nb - na + 1));
        }
    }
}

void morphV(const Image& in, Image& out, int r, bool erode) {
    const int w = in.width(), h = in.height();
    for (int y = 0; y < h; y++) {
        uint8_t* dst = out.row(y);
        const int y0 = std::max(0, y - r);
        const int y1 = std::min(h - 1, y + r);
        for (int x = 0; x < w; x++) {
            int acc = erode ? 255 : 0;
            for (int yy = y0; yy <= y1; yy++) {
                const int v = in.row(yy)[x];
                if (erode) {
                    if (v == 0) {
                        acc = 0;
                        break;
                    }
                } else if (v != 0) {
                    acc = 255;
                    break;
                }
            }
            dst[x] = (uint8_t)acc;
        }
    }
}

}  // namespace

// ===========================================================================
// DiffResult::significant
// ===========================================================================
bool DiffResult::significant(double minRatio, int minPixels) const {
    if (mask.empty()) return false;
    if (changedRatio < minRatio) return false;
    if (minPixels <= 0) return true;
    // Count mask pixels with an early exit as soon as the pixel floor is met.
    long long count = 0;
    for (int y = 0; y < mask.height(); y++) {
        const uint8_t* row = mask.row(y);
        for (int x = 0; x < mask.width(); x++) {
            if (row[x] != 0) {
                ++count;
                if (count >= (long long)minPixels) return true;
            }
        }
    }
    return false;
}

// ===========================================================================
// frameDiff
// ===========================================================================
DiffResult frameDiff(const Image& a, const Image& b, int lumaThreshold, const RectI& roi) {
    DiffResult out;
    if (a.empty() || b.empty()) return out;
    if (a.width() != b.width() || a.height() != b.height()) return out;
    RectI area = roi.empty() ? a.bounds() : roi.intersect(a.bounds());
    if (area.empty()) return out;

    // Mask keeps full-frame coordinates so mask(x,y) aligns with bbox space.
    out.mask = Image::create(a.width(), a.height(), PixelFormat::GRAY8);
    if (out.mask.empty()) return out;

    DiffAccum acc;
    const PixelFormat fa = a.format();
    const PixelFormat fb = b.format();
    bool done = false;
    if (fa == fb) {
        switch (fa) {
            case PixelFormat::GRAY8: diffMasked<PixelFormat::GRAY8>(a, b, area, lumaThreshold, out.mask, acc); done = true; break;
            case PixelFormat::BGRA8: diffMasked<PixelFormat::BGRA8>(a, b, area, lumaThreshold, out.mask, acc); done = true; break;
            case PixelFormat::RGBA8: diffMasked<PixelFormat::RGBA8>(a, b, area, lumaThreshold, out.mask, acc); done = true; break;
            case PixelFormat::RGB24: diffMasked<PixelFormat::RGB24>(a, b, area, lumaThreshold, out.mask, acc); done = true; break;
        }
    }
    if (!done) {
        // Mixed formats: fall back to two grayscale conversions (rare).
        Image ga = grayOf(a);
        Image gb = grayOf(b);
        if (ga.empty() || gb.empty()) return out;
        diffMasked<PixelFormat::GRAY8>(ga, gb, area, lumaThreshold, out.mask, acc);
    }

    if (acc.count == 0) {
        out.bbox = RectI();
        out.changedRatio = 0.0;
        return out;
    }
    out.bbox = RectI(acc.minX, acc.minY, acc.maxX - acc.minX + 1, acc.maxY - acc.minY + 1);
    out.changedRatio = (double)acc.count / (double)area.area();

    // Cluster change regions (connected components) inside the bbox only, and
    // drop speckle noise. minArea scales gently with resolution: 9px at 1080p.
    const long long px = (long long)a.width() * a.height();
    const int minArea = clampi(9 + (int)(px / 500000), 9, 40);
    const RectI scanLimit = out.bbox.expanded(2).intersect(a.bounds());
    std::vector<Component> comps = components8(out.mask, minArea, 0, scanLimit);
    if (!comps.empty()) {
        std::sort(comps.begin(), comps.end(), [](const Component& x, const Component& y) {
            return x.area > y.area;
        });
        const size_t cap = 64;
        if (comps.size() > cap) comps.resize(cap);
        out.regions.reserve(comps.size());
        for (const Component& c : comps) out.regions.push_back(c.box);
    }
    return out;
}

// ===========================================================================
// changedRatio (single region, cheap verification primitive)
// ===========================================================================
double changedRatio(const Image& a, const Image& b, const RectI& region, int lumaThreshold) {
    if (a.empty() || b.empty()) return 0.0;
    RectI area = region.empty() ? a.bounds() : region;
    area = area.intersect(a.bounds()).intersect(b.bounds());
    if (area.empty()) return 0.0;

    const PixelFormat fa = a.format();
    const PixelFormat fb = b.format();
    long long count = 0;
    if (fa == fb) {
        switch (fa) {
            case PixelFormat::GRAY8: count = diffCount<PixelFormat::GRAY8>(a, b, area, lumaThreshold); break;
            case PixelFormat::BGRA8: count = diffCount<PixelFormat::BGRA8>(a, b, area, lumaThreshold); break;
            case PixelFormat::RGBA8: count = diffCount<PixelFormat::RGBA8>(a, b, area, lumaThreshold); break;
            case PixelFormat::RGB24: count = diffCount<PixelFormat::RGB24>(a, b, area, lumaThreshold); break;
        }
    } else {
        Image ga = grayOf(a);
        Image gb = grayOf(b);
        if (ga.empty() || gb.empty()) return 0.0;
        count = diffCount<PixelFormat::GRAY8>(ga, gb, area, lumaThreshold);
    }
    return (double)count / (double)area.area();
}

// ===========================================================================
// areaDownscale
// ===========================================================================
Image areaDownscale(const Image& src, int maxWidth) {
    if (src.empty() || maxWidth <= 0) return Image();
    if (src.width() <= maxWidth) return src.clone();
    const int sw = src.width(), sh = src.height();
    const int nw = maxWidth;
    const int nh = std::max(1, (int)std::lround((double)sh * (double)nw / (double)sw));
    Image dst = Image::create(nw, nh, src.format());
    if (dst.empty()) return dst;
    const int bpp = src.channels();
    for (int dy = 0; dy < nh; dy++) {
        const int sy0 = (int)((long long)dy * sh / nh);
        int sy1 = (int)((long long)(dy + 1) * sh / nh);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy1 > sh) sy1 = sh;
        uint8_t* d = dst.row(dy);
        for (int dx = 0; dx < nw; dx++) {
            const int sx0 = (int)((long long)dx * sw / nw);
            int sx1 = (int)((long long)(dx + 1) * sw / nw);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx1 > sw) sx1 = sw;
            const int count = (sx1 - sx0) * (sy1 - sy0);
            int64_t acc[4] = {0, 0, 0, 0};
            for (int yy = sy0; yy < sy1; yy++) {
                const uint8_t* r = src.row(yy);
                for (int xx = sx0; xx < sx1; xx++) {
                    const uint8_t* p = r + (size_t)xx * bpp;
                    for (int c = 0; c < bpp; c++) acc[c] += p[c];
                }
            }
            uint8_t* p = d + (size_t)dx * bpp;
            for (int c = 0; c < bpp; c++) p[c] = (uint8_t)((acc[c] + count / 2) / count);
        }
    }
    return dst;
}

// ===========================================================================
// cleanBinary: open (erode -> dilate) then close (dilate -> erode).
// ===========================================================================
Image cleanBinary(const Image& bin, int radius) {
    if (bin.empty()) return Image();
    Image g = (bin.format() == PixelFormat::GRAY8) ? bin : bin.toGray();
    if (g.empty()) return Image();
    const int r = clampi(radius, 0, 32);
    if (r == 0) return g.clone();
    const int w = g.width(), h = g.height();
    if (w < 3 || h < 3) return g.clone();
    Image t1 = Image::create(w, h, PixelFormat::GRAY8);
    Image t2 = Image::create(w, h, PixelFormat::GRAY8);
    if (t1.empty() || t2.empty()) return Image();
    // open: erode then dilate
    morphH(g, t1, r, true);
    morphV(t1, t2, r, true);
    morphH(t2, t1, r, false);
    morphV(t1, t2, r, false);
    // close: dilate then erode
    morphH(t2, t1, r, false);
    morphV(t1, t2, r, false);
    morphH(t2, t1, r, true);
    morphV(t1, t2, r, true);
    return t2;
}

}  // namespace cv
}  // namespace pc
