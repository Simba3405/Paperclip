// paperclip/src/vision/cv_match.cpp
// Template matching, region similarity and perceptual fingerprints.
//
// Owner: vision-cv-b.
//
// matchTemplate is normalised cross correlation (NCC):
//   * tiny search areas use an exact brute-force sweep (so a specific ROI is
//     matched pixel-exactly);
//   * full-frame searches use a coarse-to-fine pyramid: NCC on a downscaled
//     haystack/template at a stride, then a diamond refinement at full
//     resolution around each coarse peak. This keeps a 32x32 needle over 1080p
//     well under the 100ms budget. (Note: NCC cannot be updated with the
//     sliding-column trick used for plain convolution - shifting the window
//     re-aligns the template against different pixels - hence the pyramid.)
// Hashes resize the region to a fixed 9x8 grid first, so they are stable even
// when the caller's box jitters by a pixel.

#include "paperclip/vision/cv.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace pc {
namespace cv {

namespace {

inline int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
inline double clamp01(double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); }

inline bool cvTraceEnabled() {
    static int cached = -1;
    if (cached < 0) cached = std::getenv("PC_CV_TRACE") != nullptr ? 1 : 0;
    return cached == 1;
}

inline double nowMsLocal() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

Image grayOf(const Image& img) {
    if (img.empty()) return Image();
    if (img.format() == PixelFormat::GRAY8) return img;
    return img.toGray();
}

// Area-average resize of a GRAY8 image to an exact target size. Stable under
// small box changes, which is exactly what the dHash wants.
Image resizeAreaGray(const Image& src, int outW, int outH) {
    Image dst = Image::create(outW, outH, PixelFormat::GRAY8);
    if (dst.empty() || src.empty()) return dst;
    const int sw = src.width(), sh = src.height();
    for (int dy = 0; dy < outH; dy++) {
        const int sy0 = (int)((long long)dy * sh / outH);
        int sy1 = (int)((long long)(dy + 1) * sh / outH);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy1 > sh) sy1 = sh;
        uint8_t* d = dst.row(dy);
        for (int dx = 0; dx < outW; dx++) {
            const int sx0 = (int)((long long)dx * sw / outW);
            int sx1 = (int)((long long)(dx + 1) * sw / outW);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx1 > sw) sx1 = sw;
            uint32_t sum = 0;
            int cnt = 0;
            for (int yy = sy0; yy < sy1; yy++) {
                const uint8_t* r = src.row(yy);
                for (int xx = sx0; xx < sx1; xx++) {
                    sum += r[xx];
                    ++cnt;
                }
            }
            d[dx] = cnt > 0 ? (uint8_t)((sum + (uint32_t)(cnt / 2)) / (uint32_t)cnt) : 0;
        }
    }
    return dst;
}

// Integer factor area-average downscale.
Image downscaleGrayBy(const Image& src, int factor) {
    if (src.empty() || factor <= 1) return src;
    const int nw = std::max(1, src.width() / factor);
    const int nh = std::max(1, src.height() / factor);
    Image dst = Image::create(nw, nh, PixelFormat::GRAY8);
    if (dst.empty()) return dst;
    const int sw = src.width(), sh = src.height();
    for (int dy = 0; dy < nh; dy++) {
        const int sy0 = dy * factor;
        const int sy1 = std::min(sh, sy0 + factor);
        uint8_t* d = dst.row(dy);
        for (int dx = 0; dx < nw; dx++) {
            const int sx0 = dx * factor;
            const int sx1 = std::min(sw, sx0 + factor);
            uint32_t sum = 0;
            int cnt = 0;
            for (int yy = sy0; yy < sy1; yy++) {
                const uint8_t* r = src.row(yy);
                for (int xx = sx0; xx < sx1; xx++) {
                    sum += r[xx];
                    ++cnt;
                }
            }
            d[dx] = cnt > 0 ? (uint8_t)((sum + (uint32_t)(cnt / 2)) / (uint32_t)cnt) : 0;
        }
    }
    return dst;
}

// 2x2 面积平均的 SSE2 快路径（多尺度匹配的金字塔构建用；1080p 比标量版快 ~3x）。
#if defined(__SSE2__) || defined(_M_X64)
Image downscaleGray2x(const Image& src) {
    if (src.empty()) return Image();
    const int nw = src.width() / 2, nh = src.height() / 2;
    if (nw < 1 || nh < 1) return downscaleGrayBy(src, 2);
    Image dst = Image::create(nw, nh, PixelFormat::GRAY8);
    if (dst.empty()) return dst;
    const int sw = src.width();
    for (int y = 0; y < nh; y++) {
        const uint8_t* r0 = src.row(y * 2);
        const uint8_t* r1 = src.row(y * 2 + 1);
        uint8_t* d = dst.row(y);
        int x = 0;
        for (; x + 16 <= sw; x += 16) {
            const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r0 + x));
            const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(r1 + x));
            const __m128i vert = _mm_avg_epu8(v0, v1);                     // 垂直平均
            const __m128i horz = _mm_avg_epu8(vert, _mm_srli_si128(vert, 1));  // 水平平均
            const __m128i even = _mm_and_si128(horz, _mm_set1_epi16(0x00FF));
            const __m128i packed = _mm_packus_epi16(even, even);
            const uint64_t out64 = (uint64_t)_mm_cvtsi128_si64(packed);
            std::memcpy(d + (x >> 1), &out64, sizeof(out64));
        }
        for (; x + 1 < sw; x += 2) {
            const uint32_t sum = (uint32_t)r0[x] + r0[x + 1] + r1[x] + r1[x + 1];
            d[x >> 1] = (uint8_t)((sum + 2u) >> 2);
        }
    }
    return dst;
}
#endif

// 金字塔降采样入口：SSE2 快路径优先。
Image downscale2x(const Image& src) {
#if defined(__SSE2__) || defined(_M_X64)
    return downscaleGray2x(src);
#else
    return downscaleGrayBy(src, 2);
#endif
}

struct TmplStats {
    int w = 0, h = 0;
    long long sum = 0;
    double mean = 0;
    double var = 0;
    bool flat = false;
};

TmplStats templateStats(const Image& t) {
    TmplStats st;
    st.w = t.width();
    st.h = t.height();
    const int n = st.w * st.h;
    if (n <= 0) return st;
    long long sq = 0;
    for (int y = 0; y < st.h; y++) {
        const uint8_t* r = t.row(y);
        for (int x = 0; x < st.w; x++) {
            const long long v = r[x];
            st.sum += v;
            sq += v * v;
        }
    }
    st.mean = (double)st.sum / (double)n;
    st.var = (double)sq - (double)st.sum * (double)st.sum / (double)n;
    st.flat = st.var < 1.0;
    return st;
}

// Direct NCC of the needle placed at haystack (x, y). Returns -2 when the
// window is flat and NCC is undefined. Computes sum, sum of squares and the
// cross product in a single pass.
double nccScoreDirect(const Image& H, const Image& T, int x, int y, const TmplStats& ts) {
    const int tw = ts.w, th = ts.h;
    const double n = (double)tw * (double)th;
    double sumI = 0.0, sqI = 0.0, num = 0.0;
    for (int dy = 0; dy < th; dy++) {
        const uint8_t* hr = H.row(y + dy) + x;
        const uint8_t* tr = T.row(dy);
        for (int dx = 0; dx < tw; dx++) {
            const double v = (double)hr[dx];
            sumI += v;
            sqI += v * v;
            num += v * (double)tr[dx];
        }
    }
    const double varI = sqI - sumI * sumI / n;
    if (ts.flat) {
        const double meanI = sumI / n;
        double score = 1.0 - std::abs(meanI - ts.mean) / 255.0;
        score -= 0.5 * clamp01(std::sqrt(std::max(0.0, varI / n)) / 64.0);
        return clamp01(score);
    }
    if (varI < 1.0) return -2.0;
    const double denom = std::sqrt(varI * ts.var);
    if (denom < 1e-9) return -2.0;
    double score = (num - ts.mean * sumI) / denom;
    if (score > 1.0) score = 1.0;
    if (score < -1.0) score = -1.0;
    return score;
}

struct Hit {
    int x = 0;
    int y = 0;
    float score = 0;
};

// Greedy NMS on same-sized boxes; keeps the best `limit` spatially distinct peaks.
void nmsHits(std::vector<Hit>& hits, int tw, int th, double iouLimit, int limit) {
    if (hits.empty()) return;
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.y != b.y) return a.y < b.y;
        return a.x < b.x;
    });
    std::vector<Hit> kept;
    kept.reserve((size_t)limit);
    for (const Hit& h : hits) {
        const RectI r(h.x, h.y, tw, th);
        bool dup = false;
        for (const Hit& k : kept) {
            if (rectIoU(RectI(k.x, k.y, tw, th), r) > iouLimit) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        kept.push_back(h);
        if ((int)kept.size() >= limit) break;
    }
    hits.swap(kept);
}

// 64-bit dHash (horizontal gradient) of a 9x8 luma image.
uint64_t dHash9x8(const Image& g) {
    uint64_t h = 0;
    int bit = 0;
    const int w = g.width(), hh = std::min(8, g.height());
    for (int y = 0; y < hh; y++) {
        const uint8_t* row = g.row(y);
        for (int x = 0; x + 1 < w && bit < 64; x++) {
            if (row[x] > row[x + 1]) h |= (1ull << bit);
            ++bit;
        }
    }
    return h;
}

inline int popcount64(uint64_t v) {
    int c = 0;
    while (v) {
        v &= (v - 1);
        ++c;
    }
    return c;
}

}  // namespace

// ===========================================================================
// matchTemplate (normalised cross correlation)
// ===========================================================================
std::vector<TemplateMatch> matchTemplate(const Image& haystack, const Image& needle,
                                         double minScore, int maxResults, const RectI& roi) {
    std::vector<TemplateMatch> out;
    if (haystack.empty() || needle.empty()) return out;
    Image H = grayOf(haystack);
    Image T = grayOf(needle);
    if (H.empty() || T.empty()) return out;
    RectI area = roi.empty() ? H.bounds() : roi.intersect(H.bounds());
    const int tw = T.width(), th = T.height();
    if (tw < 2 || th < 2 || area.w < tw || area.h < th) return out;
    if (maxResults <= 0) maxResults = 8;
    const bool trace = cvTraceEnabled();
    const TmplStats ts = templateStats(T);
    if (trace) {
        std::printf("[cv_match] needle %dx%d mean=%.1f var=%.0f flat=%d area=%s minScore=%.2f\n",
                    tw, th, ts.mean, ts.var, (int)ts.flat, area.toString().c_str(), minScore);
    }

    std::vector<Hit> hits;

    // Exact search when the total work is small (small ROI / small images).
    const long long bruteWork = (long long)(area.w - tw + 1) * (long long)(area.h - th + 1) *
                                (long long)tw * (long long)th;
    if (bruteWork <= 8000000LL) {
        const int xEnd = area.right() - tw;
        const int yEnd = area.bottom() - th;
        for (int y = area.y; y <= yEnd; y++) {
            for (int x = area.x; x <= xEnd; x++) {
                const double s = nccScoreDirect(H, T, x, y, ts);
                if (s >= minScore) {
                    Hit h;
                    h.x = x;
                    h.y = y;
                    h.score = (float)s;
                    hits.push_back(h);
                }
            }
        }
        if (trace) std::printf("[cv_match] brute force: %d hits\n", (int)hits.size());
    } else {
        // ---------------- coarse-to-fine pyramid ----------------
        int scale = 2;
        if (std::min(tw, th) < 12) scale = 4;
        while (scale > 1 && (tw / scale < 4 || th / scale < 3)) scale /= 2;
        if (scale < 1) scale = 1;

        Image Hc = H, Tc = T;
        if (scale > 1) {
            Hc = downscaleGrayBy(H, scale);
            Tc = downscaleGrayBy(T, scale);
        }
        const TmplStats tsc = templateStats(Tc);
        if (!Hc.empty() && !Tc.empty() && tsc.w >= 2 && tsc.h >= 2 &&
            tsc.w <= Hc.width() && tsc.h <= Hc.height()) {
            const RectI areaC(area.x / scale, area.y / scale,
                              std::max(1, area.w / scale), std::max(1, area.h / scale));
            const RectI ac = areaC.intersect(Hc.bounds());
            // Stride: coarse enough to be cheap, fine enough that the true peak
            // still scores above the coarse threshold.
            // Stride: coarse enough to be cheap. The coarse threshold has to be
            // generous because a stride-s grid can land up to s/2*sqrt(2) away
            // from the true peak, which lowers NCC noticeably; the full-res
            // diamond refinement afterwards recovers the exact position.
            int stride = clampi(std::min(tsc.w, tsc.h) / 4, 2, 8);
            const double coarseMin = std::max(0.20, minScore - 0.45);
            std::vector<Hit> coarse;
            double maxCoarse = -3.0;
            int maxCx = -1, maxCy = -1;
            if (ac.w >= tsc.w && ac.h >= tsc.h) {
                const int xcEnd = ac.right() - tsc.w;
                const int ycEnd = ac.bottom() - tsc.h;
                for (int y = ac.y; y <= ycEnd; y += stride) {
                    for (int x = ac.x; x <= xcEnd; x += stride) {
                        const double s = nccScoreDirect(Hc, Tc, x, y, tsc);
                        if (s > maxCoarse) {
                            maxCoarse = s;
                            maxCx = x;
                            maxCy = y;
                        }
                        if (s >= coarseMin) {
                            Hit h;
                            h.x = x;
                            h.y = y;
                            h.score = (float)s;
                            coarse.push_back(h);
                        }
                    }
                }
                // Coarse pass found nothing (heavy downscale blur): retry with
                // a very permissive gate before giving up.
                if (coarse.empty() && maxCoarse > 0.05) {
                    for (int y = ac.y; y <= ycEnd; y += stride) {
                        for (int x = ac.x; x <= xcEnd; x += stride) {
                            const double s = nccScoreDirect(Hc, Tc, x, y, tsc);
                            if (s >= 0.10) {
                                Hit h;
                                h.x = x;
                                h.y = y;
                                h.score = (float)s;
                                coarse.push_back(h);
                            }
                        }
                    }
                }
            }
            if (trace) {
                std::printf(
                    "[cv_match] coarse %dx%d tmpl %dx%d stride=%d min=%.2f max=%.3f@(%d,%d) "
                    "peaks=%d\n",
                    Hc.width(), Hc.height(), tsc.w, tsc.h, stride, coarseMin, maxCoarse, maxCx,
                    maxCy, (int)coarse.size());
            }
            if (coarse.size() > 4000) {
                std::nth_element(coarse.begin(), coarse.begin() + 4000, coarse.end(),
                                 [](const Hit& a, const Hit& b) { return a.score > b.score; });
                coarse.resize(4000);
            }
            nmsHits(coarse, tsc.w, tsc.h, 0.30, 48);
            // Refine every coarse peak at full resolution with a diamond search.
            const int fxLo = area.x, fxHi = area.right() - tw;
            const int fyLo = area.y, fyHi = area.bottom() - th;
            std::vector<Hit> refined;
            for (const Hit& c : coarse) {
                int bx = clampi(c.x * scale, fxLo, fxHi);
                int by = clampi(c.y * scale, fyLo, fyHi);
                double best = nccScoreDirect(H, T, bx, by, ts);
                int step = std::max(1, 2 * stride * scale);
                while (step >= 1) {
                    for (int dy = -1; dy <= 1; dy++) {
                        for (int dx = -1; dx <= 1; dx++) {
                            if (dx == 0 && dy == 0) continue;
                            const int nx = clampi(bx + dx * step, fxLo, fxHi);
                            const int ny = clampi(by + dy * step, fyLo, fyHi);
                            const double s = nccScoreDirect(H, T, nx, ny, ts);
                            if (s > best) {
                                best = s;
                                bx = nx;
                                by = ny;
                            }
                        }
                    }
                    step /= 2;
                }
                // Final exhaustive 3x3 sweep: the greedy diamond can stop one
                // pixel off the true peak; an exact local sweep locks it in.
                for (int dy = -1; dy <= 1; dy++) {
                    for (int dx = -1; dx <= 1; dx++) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = clampi(bx + dx, fxLo, fxHi);
                        const int ny = clampi(by + dy, fyLo, fyHi);
                        if (nx == bx && ny == by) continue;
                        const double s = nccScoreDirect(H, T, nx, ny, ts);
                        if (s > best) {
                            best = s;
                            bx = nx;
                            by = ny;
                        }
                    }
                }
                if (best >= minScore) {
                    Hit h;
                    h.x = bx;
                    h.y = by;
                    h.score = (float)best;
                    refined.push_back(h);
                }
            }
            hits.swap(refined);
            if (trace) {
                std::printf("[cv_match] pyramid scale=%d stride=%d coarsePeaks=%d refined=%d\n",
                            scale, stride, (int)coarse.size(), (int)hits.size());
            }
        } else {
            // Degenerate downscale: fall back to a strided full-res sweep.
            const int stride = 2;
            const int xEnd = area.right() - tw;
            const int yEnd = area.bottom() - th;
            for (int y = area.y; y <= yEnd; y += stride) {
                for (int x = area.x; x <= xEnd; x += stride) {
                    const double s = nccScoreDirect(H, T, x, y, ts);
                    if (s >= minScore) {
                        Hit h;
                        h.x = x;
                        h.y = y;
                        h.score = (float)s;
                        hits.push_back(h);
                    }
                }
            }
        }
    }

    if (hits.empty()) return out;
    nmsHits(hits, tw, th, 0.5, maxResults);
    out.reserve(hits.size());
    for (const Hit& h : hits) {
        TemplateMatch m;
        m.box = RectI(h.x, h.y, tw, th);
        m.score = h.score;
        out.push_back(m);
        if ((int)out.size() >= maxResults) break;
    }
    return out;
}

// ===========================================================================
// matchTemplateMultiScale (0.75x / 1.0x / 1.25x template scales)
// ===========================================================================
namespace {
struct MultiScaleCand {
    RectI box;
    float score = 0.0f;
};
}  // namespace

std::vector<TemplateMatch> matchTemplateMultiScale(const Image& haystack, const Image& needle,
                                                   double minScore, int maxResults,
                                                   const RectI& roi) {
    std::vector<TemplateMatch> out;
    if (haystack.empty() || needle.empty()) return out;
    const Image H = grayOf(haystack);
    const Image T0 = grayOf(needle);
    if (H.empty() || T0.empty()) return out;
    const int tw0 = T0.width(), th0 = T0.height();
    RectI area = roi.empty() ? H.bounds() : roi.intersect(H.bounds());
    if (tw0 < 2 || th0 < 2 || area.empty() || area.w < tw0 || area.h < th0) return out;
    if (maxResults <= 0) maxResults = 8;

    static const double kScales[3] = {0.75, 1.0, 1.25};
    const long long fullWork = (long long)(area.w - tw0 + 1) * (long long)(area.h - th0 + 1) *
                               (long long)tw0 * (long long)th0;
    // 1080p 大图：1/4 分辨率做三尺度粗定位（matchTemplate 自带金字塔+精修），
    // 候选框 ×4 回原图坐标后，在原分辨率小 ROI 内做最终 NCC 精修（误差 <=2px）。
    const bool useCoarse =
        (H.width() * (long long)H.height() > 400000LL) && fullWork > 4000000LL;
    const bool trace = cvTraceEnabled();
    const double tStart = nowMsLocal();
    double tDown = 0.0, tCoarse = 0.0, tRefine = 0.0;
    int coarseCalls = 0, refine3Calls = 0;
    Image H2, H4;  // 1/2、1/4 分辨率金字塔（只在降采样后模板仍 >=10px 时用于粗定位）
    if (useCoarse) {
        H2 = downscale2x(H);
        if (!H2.empty()) H4 = downscale2x(H2);
        tDown = nowMsLocal() - tStart;
    }

    std::vector<MultiScaleCand> cands;
    for (int si = 0; si < 3; ++si) {
        const double s = kScales[si];
        const int sw = std::max(2, (int)std::lround((double)tw0 * s));
        const int sh = std::max(2, (int)std::lround((double)th0 * s));
        if (sw > area.w || sh > area.h) continue;
        // 各尺度模板都从"原分辨率 needle"直接缩到目标尺寸（0.75x 不做二次缩放）。
        const Image Ts = (sw == tw0 && sh == th0) ? T0 : resizeAreaGray(T0, sw, sh);
        if (Ts.empty()) continue;

        std::vector<Hit> scaleHits;
        bool coarseReady = false;  // 粗定位阶段可用；true 时不再回退整图直搜
        const int pad = 8;
        // 1/4 分辨率粗定位（模板 >=14px 才够稳）；小模板改走 1/2 分辨率（0.75x 目标）。
        if (useCoarse && !H4.empty() && sw / 4 >= 14 && sh / 4 >= 14) {
            const int cw = sw / 4, ch = sh / 4;
            const RectI ac = RectI(area.x / 4, area.y / 4, std::max(1, area.w / 4),
                                   std::max(1, area.h / 4)).intersect(H4.bounds());
            if (cw + 2 <= ac.w && ch + 2 <= ac.h) {
                const Image Tc = resizeAreaGray(T0, cw, ch);
                if (!Tc.empty()) {
                    const double tCoarse0 = nowMsLocal();
                    coarseReady = true;
                    // 1/4 图上用 matchTemplate 粗定位（它自带金字塔+钻石精修，比手写网格
                    // 扫描稳得多）；box 是 H4 坐标，×4 回原图后做原分辨率局部精修。
                    const std::vector<TemplateMatch> coarseMatches =
                        matchTemplate(H4, Tc, std::max(0.05, minScore - 0.35), 2, ac);
                    tCoarse += nowMsLocal() - tCoarse0;
                    ++coarseCalls;
                    if (trace) {
                        std::printf("[cv_ms] s=%.2f H4 cw=%d coarseN=%d\n", s, cw,
                                    (int)coarseMatches.size());
                    }
                    for (const TemplateMatch& cm : coarseMatches) {
                        const double tRef0 = nowMsLocal();
                        RectI local(cm.box.x * 4 - pad, cm.box.y * 4 - pad, sw + 2 * pad,
                                    sh + 2 * pad);
                        local = local.intersect(area);
                        if (local.w < sw || local.h < sh) continue;
                        const std::vector<TemplateMatch> refined =
                            matchTemplate(H, Ts, minScore, 1, local);
                        ++refine3Calls;
                        for (const TemplateMatch& m : refined) {
                            Hit h;
                            h.x = m.box.x;
                            h.y = m.box.y;
                            h.score = m.score;
                            scaleHits.push_back(h);
                        }
                        tRefine += nowMsLocal() - tRef0;
                    }
                }
            }
        } else if (useCoarse && !H2.empty() && sw / 2 >= 10 && sh / 2 >= 10) {
            // 小模板（64px needle 的 0.75x = 48px，1/4 后只有 12px 会丢精度）：
            // 改在 1/2 分辨率粗定位，×2 回原图再精修，保证 0.75x 检出率。
            const int cw = sw / 2, ch = sh / 2;
            const RectI ac = RectI(area.x / 2, area.y / 2, std::max(1, area.w / 2),
                                   std::max(1, area.h / 2)).intersect(H2.bounds());
            if (cw + 2 <= ac.w && ch + 2 <= ac.h) {
                const Image Tc = resizeAreaGray(T0, cw, ch);
                if (!Tc.empty()) {
                    const double tCoarse0 = nowMsLocal();
                    coarseReady = true;
                    const std::vector<TemplateMatch> coarseMatches =
                        matchTemplate(H2, Tc, std::max(0.05, minScore - 0.35), 2, ac);
                    tCoarse += nowMsLocal() - tCoarse0;
                    ++coarseCalls;
                    if (trace) {
                        std::printf("[cv_ms] s=%.2f H2 cw=%d coarseN=%d\n", s, cw,
                                    (int)coarseMatches.size());
                    }
                    for (const TemplateMatch& cm : coarseMatches) {
                        const double tRef0 = nowMsLocal();
                        RectI local(cm.box.x * 2 - pad, cm.box.y * 2 - pad, sw + 2 * pad,
                                    sh + 2 * pad);
                        local = local.intersect(area);
                        if (local.w < sw || local.h < sh) continue;
                        const std::vector<TemplateMatch> refined =
                            matchTemplate(H, Ts, minScore, 1, local);
                        ++refine3Calls;
                        for (const TemplateMatch& m : refined) {
                            Hit h;
                            h.x = m.box.x;
                            h.y = m.box.y;
                            h.score = m.score;
                            scaleHits.push_back(h);
                        }
                        tRefine += nowMsLocal() - tRef0;
                    }
                }
            }
        }
        if (!coarseReady) {
            // 小图 / 小模板 / 金字塔不可用：全分辨率直搜（准确但慢，仅小图小目标触发）。
            const std::vector<TemplateMatch> direct =
                matchTemplate(H, Ts, minScore, maxResults, area);
            for (const TemplateMatch& m : direct) {
                Hit h;
                h.x = m.box.x;
                h.y = m.box.y;
                h.score = m.score;
                scaleHits.push_back(h);
            }
        }
        nmsHits(scaleHits, sw, sh, 0.35, maxResults);
        for (const Hit& h : scaleHits) {
            MultiScaleCand cand;
            cand.box = RectI(h.x, h.y, sw, sh);
            cand.score = h.score;
            cands.push_back(cand);
        }
    }
    if (cands.empty()) return out;

    std::sort(cands.begin(), cands.end(), [](const MultiScaleCand& a, const MultiScaleCand& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.box.y != b.box.y) return a.box.y < b.box.y;
        return a.box.x < b.box.x;
    });
    // 跨尺度去重：同一个目标会在相邻尺度都命中（尺寸差 25% 时 IoU 仍 > 0.5），
    // 保留分数最高的那个盒（其宽高就是最佳尺度）。
    for (const MultiScaleCand& c : cands) {
        bool dup = false;
        for (const TemplateMatch& kept : out) {
            if (rectIoU(kept.box, c.box) >= 0.40) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        TemplateMatch m;
        m.box = c.box;
        m.score = c.score;
        out.push_back(m);
        if ((int)out.size() >= maxResults) break;
    }
    if (trace) {
        std::printf(
            "[cv_ms] total=%.1fms down=%.1f coarse=%.1f refine=%.1f calls(coarse=%d refine=%d) "
            "cands=%d results=%d\n",
            nowMsLocal() - tStart, tDown, tCoarse, tRefine, coarseCalls, refine3Calls,
            (int)cands.size(), (int)out.size());
    }
    return out;
}

// ===========================================================================
// regionSimilarity
// ===========================================================================
double regionSimilarity(const Image& a, const RectI& ra, const Image& b, const RectI& rb) {
    if (a.empty() || b.empty()) return 0.0;
    RectI ca = (ra.empty() ? a.bounds() : ra.intersect(a.bounds()));
    RectI cb = (rb.empty() ? b.bounds() : rb.intersect(b.bounds()));
    if (ca.empty() || cb.empty()) return 0.0;
    Image ga = grayOf(a.crop(ca));
    Image gb = grayOf(b.crop(cb));
    if (ga.empty() || gb.empty()) return 0.0;
    const int RW = 64, RH = 64;
    Image sa = resizeAreaGray(ga, RW, RH);
    Image sb = resizeAreaGray(gb, RW, RH);
    if (sa.empty() || sb.empty()) return 0.0;

    const long long n = (long long)RW * RH;
    long long sumA = 0, sumB = 0, sqA = 0, sqB = 0, sumAB = 0, sumDiff2 = 0;
    for (int y = 0; y < RH; y++) {
        const uint8_t* pa = sa.row(y);
        const uint8_t* pb = sb.row(y);
        for (int x = 0; x < RW; x++) {
            const long long va = pa[x], vb = pb[x];
            sumA += va;
            sumB += vb;
            sqA += va * va;
            sqB += vb * vb;
            sumAB += va * vb;
            const long long d = va - vb;
            sumDiff2 += d * d;
        }
    }
    const double mA = (double)sumA / (double)n;
    const double mB = (double)sumB / (double)n;
    const double varA = (double)sqA - (double)sumA * (double)sumA / (double)n;
    const double varB = (double)sqB - (double)sumB * (double)sumB / (double)n;
    const double mse = (double)sumDiff2 / (double)n;
    const double mseScore = clamp01(1.0 - mse / 65025.0);

    if (varA < 4.0 && varB < 4.0) {
        // Both crops are flat: compare the fill colours directly.
        return clamp01(1.0 - std::abs(mA - mB) / 255.0);
    }
    if (varA < 4.0 || varB < 4.0) {
        // One flat, one textured: not the same appearance.
        return clamp01(0.15 * mseScore);
    }
    const double cov = (double)sumAB - (double)n * mA * mB;
    const double denom = std::sqrt(varA * varB);
    const double ncc = denom > 1e-9 ? cov / denom : 0.0;
    const double sim = 0.55 * clamp01(ncc) + 0.45 * mseScore;
    return clamp01(sim);
}

// ===========================================================================
// fingerprints
// ===========================================================================
uint64_t regionHash(const Image& img, const RectI& r) {
    if (img.empty()) return 0;
    RectI area = r.empty() ? img.bounds() : r.intersect(img.bounds());
    if (area.empty()) return 0;
    Image g = grayOf(img.crop(area));
    if (g.empty()) return 0;
    Image s = resizeAreaGray(g, 9, 8);
    if (s.empty()) return 0;
    return dHash9x8(s);
}

uint64_t perceptualHash(const Image& img) {
    if (img.empty()) return 0;
    return regionHash(img, img.bounds());
}

double hammingSimilarity(uint64_t a, uint64_t b) {
    return 1.0 - (double)popcount64(a ^ b) / 64.0;
}

}  // namespace cv
}  // namespace pc
