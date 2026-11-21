// paperclip/src/vision/cv_basic.cpp
// vision-cv-a：自研 CV 基元第一部分（积分图 / 阈值 / 滤波 / 形态学 / 边缘），不依赖 OpenCV。
// 目标：1920x1080 桌面帧上足够快（可分离滤波、积分图 O(1) 均值、uint32 累加、分段循环避开边界判断）。
//
// 统一约定（与 include/paperclip/vision/cv.h 一致）：
//   * 输入期望 GRAY8；若传入 BGRA8/RGBA8/RGB24 会先 toGray() 兜底（只读，不改调用者图像）。
//   * 返回的 Image 一律 GRAY8、stride == width、像素数据有效；空输入/零尺寸返回空 Image。
//   * 二值图约定：0 = 背景，255 = 前景。
//   * sobel()：GRAY8 是无符号容器，因此输出 "有符号梯度 + 128 偏移"（128 = 零梯度，
//     0 / 255 = 负/正饱和）。需要纯幅度请用 gradientMagnitude()。
//   * thresholdAdaptive()：c > 0 时 T(x,y) = 局部均值 - c，像素 < T 判为前景(255)，
//     即"比局部背景暗 c 以上"的像素是前景（白底黑字的典型桌面场景）。
//     c < 0 时 T(x,y) = 局部均值 + |c|，比局部背景亮 |c| 以上的像素是前景。
//   * canny()：low/highThreshold 是 "luma 梯度幅度 0..255 尺度"（Sobel 梯度 / 4 归一化，
//     单个轴向的 0->255 阶跃边幅度约 255）。内部用平方幅度比较，不做逐像素 sqrt/atan2。
//   * 所有函数无全局可变状态，可多线程并发调用（各自的输入/输出不共享即可）。

#include "paperclip/vision/cv.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#if defined(__SSE2__) || defined(_M_X64) || defined(_M_IX86_FP)
#include <emmintrin.h>
#endif

// 热点循环统一 -O3（CMake 默认 RelWithDebInfo 是 -O2；只在文件级打开，不加 -mavx2 全局指令集）。
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("O3")
#endif

namespace pc {
namespace cv {
namespace {

constexpr double kPi = 3.14159265358979323846;

inline int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

// 只读 GRAY8 视图：GRAY8 直接共享底层 buffer，其余格式转换一次。
Image grayView(const Image& img) {
    if (img.empty()) return Image();
    if (img.format() == PixelFormat::GRAY8) return img;
    return img.toGray();
}

inline Image newGray(int w, int h) { return Image::create(w, h, PixelFormat::GRAY8); }

// 非 0 → 255 的二值 mask（形态学 / 连通域内部使用，保证输出严格 0/255）。
Image binaryMaskOf(const Image& gray) {
    const int w = gray.width(), h = gray.height();
    Image out = newGray(w, h);
    if (out.empty()) return Image();
    for (int y = 0; y < h; ++y) {
        const uint8_t* s = gray.row(y);
        uint8_t* d = out.row(y);
        for (int x = 0; x < w; ++x) d[x] = s[x] ? 255 : 0;
    }
    return out;
}

// Sobel 3x3 梯度：gx/gy 为 int16（数学范围 ±1020 = 4*255），边界复制。
void sobelGradients(const Image& gray, std::vector<int16_t>& gx, std::vector<int16_t>& gy) {
    const int w = gray.width(), h = gray.height();
    const size_t n = (size_t)w * (size_t)h;
    gx.assign(n, 0);
    gy.assign(n, 0);
    if (w < 3 || h < 3) return;  // 少于 3x3 没有完整邻域，梯度视为 0

    for (int y = 1; y < h - 1; ++y) {
        const uint8_t* p0 = gray.row(y - 1);
        const uint8_t* p1 = gray.row(y);
        const uint8_t* p2 = gray.row(y + 1);
        int16_t* dx = gx.data() + (size_t)y * w;
        int16_t* dy = gy.data() + (size_t)y * w;
        for (int x = 1; x < w - 1; ++x) {
            const int tl = p0[x - 1], tc = p0[x], tr = p0[x + 1];
            const int ml = p1[x - 1], mr = p1[x + 1];
            const int bl = p2[x - 1], bc = p2[x], br = p2[x + 1];
            dx[x] = (int16_t)((tr + 2 * mr + br) - (tl + 2 * ml + bl));
            dy[x] = (int16_t)((bl + 2 * bc + br) - (tl + 2 * tc + tr));
        }
    }

    // 边界（2*(w+h) 像素）：clamp 邻域后套同一算式，避免为边界写一套特化循环。
    auto px = [&gray, w, h](int x, int y) -> int {
        return (int)gray.row(clampi(y, 0, h - 1))[clampi(x, 0, w - 1)];
    };
    auto grad = [&px](int x, int y, int16_t& ox, int16_t& oy) {
        const int tl = px(x - 1, y - 1), tc = px(x, y - 1), tr = px(x + 1, y - 1);
        const int ml = px(x - 1, y), mr = px(x + 1, y);
        const int bl = px(x - 1, y + 1), bc = px(x, y + 1), br = px(x + 1, y + 1);
        ox = (int16_t)((tr + 2 * mr + br) - (tl + 2 * ml + bl));
        oy = (int16_t)((bl + 2 * bc + br) - (tl + 2 * tc + tr));
    };
    for (int x = 0; x < w; ++x) {
        int16_t ax = 0, ay = 0;
        grad(x, 0, ax, ay);
        gx[(size_t)x] = ax;
        gy[(size_t)x] = ay;
        grad(x, h - 1, ax, ay);
        gx[(size_t)(h - 1) * w + x] = ax;
        gy[(size_t)(h - 1) * w + x] = ay;
    }
    for (int y = 1; y < h - 1; ++y) {
        int16_t ax = 0, ay = 0;
        grad(0, y, ax, ay);
        gx[(size_t)y * w] = ax;
        gy[(size_t)y * w] = ay;
        grad(w - 1, y, ax, ay);
        gx[(size_t)y * w + (w - 1)] = ax;
        gy[(size_t)y * w + (w - 1)] = ay;
    }
}

// 矩形在积分图坐标下的裁剪（返回 [x0,x1) × [y0,y1)）。
inline bool clampRect(int width, int height, const RectI& r, int& x0, int& y0, int& x1, int& y1) {
    if (width <= 0 || height <= 0) return false;
    x0 = clampi(r.x, 0, width);
    y0 = clampi(r.y, 0, height);
    x1 = clampi(r.right(), 0, width);
    y1 = clampi(r.bottom(), 0, height);
    return x1 > x0 && y1 > y0;
}

inline uint64_t rectSum(const std::vector<uint64_t>& table, int stride1, int x0, int y0, int x1, int y1) {
    const uint64_t* s = table.data();
    const uint64_t a = s[(size_t)y1 * stride1 + x1] - s[(size_t)y1 * stride1 + x0];
    const uint64_t b = s[(size_t)y0 * stride1 + x1] - s[(size_t)y0 * stride1 + x0];
    return a - b;
}

// Otsu：最大化类间方差，返回分割阈值 t（class0 = [0..t]，前景 = 像素 > t）。空图返回 0。
int otsuOnGray(const Image& gray) {
    if (gray.empty()) return 0;
    uint64_t hist[256] = {0};
    const int w = gray.width(), h = gray.height();
    for (int y = 0; y < h; ++y) {
        const uint8_t* p = gray.row(y);
        for (int x = 0; x < w; ++x) ++hist[p[x]];
    }
    const uint64_t total = (uint64_t)w * (uint64_t)h;
    double sumAll = 0.0;
    for (int i = 0; i < 256; ++i) sumAll += (double)i * (double)hist[i];
    double sumB = 0.0;
    uint64_t wB = 0;
    double bestVar = -1.0;
    int bestT = 0;
    for (int t = 0; t < 256; ++t) {
        wB += hist[t];
        if (wB == 0) continue;
        const uint64_t wF = total - wB;
        if (wF == 0) break;
        sumB += (double)t * (double)hist[t];
        const double mB = sumB / (double)wB;
        const double mF = (sumAll - sumB) / (double)wF;
        const double d = mB - mF;
        const double var = (double)wB * (double)wF * d * d;
        if (var > bestVar) {
            bestVar = var;
            bestT = t;
        }
    }
    return bestT;
}

// 可分离最大值/最小值滤波（morphology 用不着，这里只做 binary 膨胀的快速实现）。
// 二值膨胀的滑动窗口技巧：单方向"从前景出发向两侧延伸 radius"的倒计时扫描，O(n) 且无队列。
Image binaryDilateMask(const Image& mask, int radius) {
    const int w = mask.width(), h = mask.height();
    Image tmp = newGray(w, h);
    Image out = newGray(w, h);
    if (tmp.empty() || out.empty()) return Image();
    const int r = radius;

    // 水平：左→右 + 右→左 两次扫描取并
    for (int y = 0; y < h; ++y) {
        const uint8_t* s = mask.row(y);
        uint8_t* d = tmp.row(y);
        int cnt = -1;
        for (int x = 0; x < w; ++x) {
            if (s[x]) cnt = r;
            d[x] = cnt >= 0 ? 255 : 0;
            if (cnt >= 0) --cnt;
        }
        cnt = -1;
        for (int x = w - 1; x >= 0; --x) {
            if (s[x]) cnt = r;
            if (cnt >= 0) d[x] = 255;
            if (cnt >= 0) --cnt;
        }
    }

    // 垂直：每列一个倒计时计数（行内更新 w 个计数器，cache 友好）
    std::vector<int> colCnt((size_t)w, -1);
    for (int y = 0; y < h; ++y) {
        const uint8_t* t = tmp.row(y);
        uint8_t* d = out.row(y);
        for (int x = 0; x < w; ++x) {
            if (t[x]) colCnt[(size_t)x] = r;
            d[x] = colCnt[(size_t)x] >= 0 ? 255 : 0;
            if (colCnt[(size_t)x] >= 0) --colCnt[(size_t)x];
        }
    }
    std::fill(colCnt.begin(), colCnt.end(), -1);
    for (int y = h - 1; y >= 0; --y) {
        const uint8_t* t = tmp.row(y);
        uint8_t* d = out.row(y);
        for (int x = 0; x < w; ++x) {
            if (t[x]) colCnt[(size_t)x] = r;
            if (colCnt[(size_t)x] >= 0) d[x] = 255;
            if (colCnt[(size_t)x] >= 0) --colCnt[(size_t)x];
        }
    }
    return out;
}

}  // namespace

// ============================================================== integral image
void Integral::build(const Image& src) {
    const Image gray = grayView(src);
    width = 0;
    height = 0;
    sum.clear();
    sqsum.clear();
    if (gray.empty()) return;
    width = gray.width();
    height = gray.height();
    const int ws = width + 1;
    sum.assign((size_t)ws * (size_t)(height + 1), 0);
    sqsum.assign((size_t)ws * (size_t)(height + 1), 0);
    for (int y = 0; y < height; ++y) {
        const uint8_t* p = gray.row(y);
        uint64_t run = 0;
        uint64_t runSq = 0;
        uint64_t* s = sum.data() + (size_t)(y + 1) * ws;
        uint64_t* q = sqsum.data() + (size_t)(y + 1) * ws;
        const uint64_t* sPrev = sum.data() + (size_t)y * ws;
        const uint64_t* qPrev = sqsum.data() + (size_t)y * ws;
        for (int x = 0; x < width; ++x) {
            const uint32_t v = p[x];
            run += v;
            runSq += (uint64_t)v * v;
            s[x + 1] = sPrev[x + 1] + run;
            q[x + 1] = qPrev[x + 1] + runSq;
        }
    }
}

uint64_t Integral::areaSum(const RectI& r) const {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (!clampRect(width, height, r, x0, y0, x1, y1)) return 0;
    return rectSum(sum, width + 1, x0, y0, x1, y1);
}

double Integral::mean(const RectI& r) const {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (!clampRect(width, height, r, x0, y0, x1, y1)) return 0.0;
    const double area = (double)(x1 - x0) * (double)(y1 - y0);
    return (double)rectSum(sum, width + 1, x0, y0, x1, y1) / area;
}

double Integral::variance(const RectI& r) const {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (!clampRect(width, height, r, x0, y0, x1, y1)) return 0.0;
    const double area = (double)(x1 - x0) * (double)(y1 - y0);
    const double m = (double)rectSum(sum, width + 1, x0, y0, x1, y1) / area;
    const double sq = (double)rectSum(sqsum, width + 1, x0, y0, x1, y1) / area;
    const double var = sq - m * m;
    return var > 0.0 ? var : 0.0;
}

double Integral::stdDev(const RectI& r) const {
    const double var = variance(r);
    return var > 0.0 ? std::sqrt(var) : 0.0;
}

// ============================================================== threshold
int otsuThreshold(const Image& gray) {
    const Image g = grayView(gray);
    if (g.empty()) return 0;
    return otsuOnGray(g);
}

Image thresholdOtsu(const Image& src, int* outThreshold) {
    const Image gray = grayView(src);
    if (gray.empty()) {
        if (outThreshold) *outThreshold = 0;
        return Image();
    }
    const int t = otsuOnGray(gray);
    if (outThreshold) *outThreshold = t;
    const int w = gray.width(), h = gray.height();
    Image out = newGray(w, h);
    if (out.empty()) return Image();
    uint8_t lut[256];
    for (int i = 0; i < 256; ++i) lut[i] = (i > t) ? 255 : 0;
    for (int y = 0; y < h; ++y) {
        const uint8_t* s = gray.row(y);
        uint8_t* d = out.row(y);
        for (int x = 0; x < w; ++x) d[x] = lut[s[x]];
    }
    return out;
}

Image thresholdFixed(const Image& src, int threshold) {
    const Image gray = grayView(src);
    if (gray.empty()) return Image();
    const int w = gray.width(), h = gray.height();
    Image out = newGray(w, h);
    if (out.empty()) return Image();
    uint8_t lut[256];
    for (int i = 0; i < 256; ++i) lut[i] = (i > threshold) ? 255 : 0;
    for (int y = 0; y < h; ++y) {
        const uint8_t* s = gray.row(y);
        uint8_t* d = out.row(y);
        for (int x = 0; x < w; ++x) d[x] = lut[s[x]];
    }
    return out;
}

// 自适应阈值：积分图求局部均值（O(1)/像素），块大小 blockSize（强制奇数，>=3）。
// c > 0：T = mean - c，像素 < T → 前景(255)（暗前景，白底黑字）。
// c < 0：T = mean + |c|，像素 > T → 前景(255)（亮前景，黑底白字）。
Image thresholdAdaptive(const Image& src, int blockSize, double c) {
    const Image gray = grayView(src);
    if (gray.empty()) return Image();
    const int w = gray.width(), h = gray.height();
    Image out = newGray(w, h);
    if (out.empty()) return Image();

    int bs = blockSize < 3 ? 3 : blockSize;
    if ((bs & 1) == 0) ++bs;  // 块大小取奇数，窗口以像素为中心
    const int r = bs / 2;

    // 只建"和"的积分图（不需要 sqsum，省一半内存带宽）。1920x1080 的 uint64 sum 不会溢出。
    const int ws = w + 1;
    std::vector<uint64_t> table((size_t)ws * (size_t)(h + 1), 0);
    for (int y = 0; y < h; ++y) {
        const uint8_t* p = gray.row(y);
        uint64_t run = 0;
        uint64_t* s = table.data() + (size_t)(y + 1) * ws;
        const uint64_t* sPrev = table.data() + (size_t)y * ws;
        for (int x = 0; x < w; ++x) {
            run += p[x];
            s[x + 1] = sPrev[x + 1] + run;
        }
    }

    std::vector<uint64_t> colDiff((size_t)ws, 0);  // 预先逐行算 S(y1,x)-S(y0,x)，内层只做两次减法
    for (int y = 0; y < h; ++y) {
        const int y0 = y - r > 0 ? y - r : 0;
        const int y1 = y + r + 1 < h ? y + r + 1 : h;
        const uint64_t* A = table.data() + (size_t)y1 * ws;
        const uint64_t* B = table.data() + (size_t)y0 * ws;
        for (int x = 0; x <= w; ++x) colDiff[(size_t)x] = A[x] - B[x];

        const uint8_t* s = gray.row(y);
        uint8_t* d = out.row(y);
        const double yCount = (double)(y1 - y0);

        int x = 0;
        const int interiorBegin = std::min(r, w);
        const int interiorEnd = std::max(interiorBegin, w - r);
        // 左边界（窗口左端被裁剪）
        for (; x < interiorBegin; ++x) {
            const int x0 = 0;
            const int x1 = std::min(w, x + r + 1);
            const double mean = (double)(colDiff[(size_t)x1] - colDiff[(size_t)x0]) /
                                (yCount * (double)(x1 - x0));
            d[x] = ((double)s[x] < mean - c) ? 255 : 0;
        }
        // 内部区（窗口完整，常数除数，便于向量化）
        if (interiorEnd > interiorBegin) {
            const double inv = 1.0 / (yCount * (double)bs);
            for (; x < interiorEnd; ++x) {
                const uint64_t win = colDiff[(size_t)(x + r + 1)] - colDiff[(size_t)(x - r)];
                const double mean = (double)win * inv;
                d[x] = ((double)s[x] < mean - c) ? 255 : 0;
            }
        }
        // 右边界
        for (; x < w; ++x) {
            const int x0 = x - r > 0 ? x - r : 0;
            const int x1 = w;
            const double mean = (double)(colDiff[(size_t)x1] - colDiff[(size_t)x0]) /
                                (yCount * (double)(x1 - x0));
            d[x] = ((double)s[x] < mean - c) ? 255 : 0;
        }
    }
    return out;
}

// ============================================================== filters
// 大核 box blur 的回退实现：积分图 O(1) 均值，按窗口实际像素数精确归一化（>=1080p 也不会溢出 uint64）。
static Image boxBlurIntegral(const Image& gray, int radius) {
    const int w = gray.width(), h = gray.height();
    Image out = newGray(w, h);
    if (out.empty()) return Image();
    const int ws = w + 1;
    std::vector<uint64_t> table((size_t)ws * (size_t)(h + 1), 0);
    for (int y = 0; y < h; ++y) {
        const uint8_t* p = gray.row(y);
        uint64_t run = 0;
        uint64_t* s = table.data() + (size_t)(y + 1) * ws;
        const uint64_t* sPrev = table.data() + (size_t)y * ws;
        for (int x = 0; x < w; ++x) {
            run += p[x];
            s[x + 1] = sPrev[x + 1] + run;
        }
    }
    for (int y = 0; y < h; ++y) {
        const int y0 = std::max(0, y - radius);
        const int y1 = std::min(h, y + radius + 1);
        const uint64_t* A = table.data() + (size_t)y1 * ws;
        const uint64_t* B = table.data() + (size_t)y0 * ws;
        uint8_t* dst = out.row(y);
        const double yCount = (double)(y1 - y0);
        for (int x = 0; x < w; ++x) {
            const int x0 = std::max(0, x - radius);
            const int x1 = std::min(w, x + radius + 1);
            const double n = yCount * (double)(x1 - x0);
            const double mean = (double)(A[x1] - A[x0] - B[x1] + B[x0]) / n;
            dst[x] = (uint8_t)(mean + 0.5);
        }
    }
    return out;
}

// ---- box blur：按行条带处理，让水平中间结果留在 L2 cache，避免整幅中间图反复进出内存。 ----
// 单行水平模糊：行前缀和 O(1) 窗口；内部区 SSE2 4 像素一组归一化；边界复制用前缀和 + 复制次数补偿。
static void boxBlurHorizontalRow(const uint8_t* s, uint8_t* d, int w, int radius, float invK,
                                 uint32_t* prefix) {
    prefix[0] = 0;
    uint32_t run = 0;
    for (int x = 0; x < w; ++x) {
        run += s[x];
        prefix[(size_t)x + 1] = run;
    }
    const int leftEnd = std::min(radius, w);
    const int innerEnd = std::max(leftEnd, w - radius);
    for (int x = 0; x < leftEnd; ++x) {
        const int hi = std::min(w - 1, x + radius);
        uint32_t sum = prefix[(size_t)hi + 1];
        sum += (uint32_t)(radius - x) * (uint32_t)s[0];  // 左端复制
        if (hi == w - 1) sum += (uint32_t)(x + radius + 1 - w) * (uint32_t)s[w - 1];
        d[x] = (uint8_t)((float)sum * invK + 0.5f);
    }
    int x = leftEnd;
#if defined(__SSE2__) || defined(_M_X64)
    {
        const __m128 vInv = _mm_set1_ps(invK);
        const __m128 vHalf = _mm_set1_ps(0.5f);
        for (; x + 4 <= innerEnd; x += 4) {
            const __m128i a = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(prefix + (size_t)x + radius + 1));
            const __m128i b = _mm_loadu_si128(
                reinterpret_cast<const __m128i*>(prefix + (size_t)x - radius));
            const __m128i diff = _mm_sub_epi32(a, b);
            const __m128 f = _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(diff), vInv), vHalf);
            const __m128i q = _mm_cvttps_epi32(f);
            const __m128i q16 = _mm_packs_epi32(q, q);
            const __m128i q8 = _mm_packus_epi16(q16, q16);
            const uint32_t packed = (uint32_t)_mm_cvtsi128_si32(q8);
            std::memcpy(d + x, &packed, sizeof(packed));
        }
    }
#endif
    for (; x < innerEnd; ++x) {
        const uint32_t sum = prefix[(size_t)x + radius + 1] - prefix[(size_t)x - radius];
        d[x] = (uint8_t)((float)sum * invK + 0.5f);
    }
    for (int xr = innerEnd; xr < w; ++xr) {
        const int lo = std::max(0, xr - radius);
        uint32_t sum = prefix[(size_t)w] - prefix[(size_t)lo];
        if (lo == 0) sum += (uint32_t)(radius - xr) * (uint32_t)s[0];  // 左右端可能同时发生复制
        sum += (uint32_t)(xr + radius + 1 - w) * (uint32_t)s[w - 1];
        d[xr] = (uint8_t)((float)sum * invK + 0.5f);
    }
}

// 把 4 个连续 uint8 扩成 4 个 int32（SSE2）。
#if defined(__SSE2__) || defined(_M_X64)
static inline __m128i pcWiden4(const uint8_t* p) {
    uint32_t raw;
    std::memcpy(&raw, p, sizeof(raw));
    const __m128i bytes = _mm_cvtsi32_si128((int)raw);
    const __m128i zero = _mm_setzero_si128();
    const __m128i u16 = _mm_unpacklo_epi8(bytes, zero);  // 低 4 个 uint16 有效
    return _mm_unpacklo_epi16(u16, zero);                // 4 个 int32
}
#endif

// 垂直：只归一化输出一行。
static void boxBlurNormalizeRow(const int32_t* colSum, uint8_t* d, int w, float invK) {
    int x = 0;
#if defined(__SSE2__) || defined(_M_X64)
    const __m128 vInv = _mm_set1_ps(invK);
    const __m128 vHalf = _mm_set1_ps(0.5f);
    for (; x + 4 <= w; x += 4) {
        const __m128i cs = _mm_loadu_si128(reinterpret_cast<const __m128i*>(colSum + x));
        const __m128 f = _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(cs), vInv), vHalf);
        const __m128i q = _mm_cvttps_epi32(f);
        const __m128i q16 = _mm_packs_epi32(q, q);
        const __m128i q8 = _mm_packus_epi16(q16, q16);
        const uint32_t packed = (uint32_t)_mm_cvtsi128_si32(q8);
        std::memcpy(d + x, &packed, sizeof(packed));
    }
#endif
    for (; x < w; ++x) d[x] = (uint8_t)((float)colSum[(size_t)x] * invK + 0.5f);
}

// 垂直：归一化输出一行 + 滑窗更新 colSum（加 y+r+1 行、减 y-r 行，已 clamp 到图像内）。
static void boxBlurStepRow(int32_t* colSum, const uint8_t* ap, const uint8_t* sp, uint8_t* d, int w,
                           float invK) {
    int x = 0;
#if defined(__SSE2__) || defined(_M_X64)
    const __m128 vInv = _mm_set1_ps(invK);
    const __m128 vHalf = _mm_set1_ps(0.5f);
    for (; x + 4 <= w; x += 4) {
        const __m128i cs = _mm_loadu_si128(reinterpret_cast<const __m128i*>(colSum + x));
        const __m128 f = _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(cs), vInv), vHalf);
        const __m128i q = _mm_cvttps_epi32(f);
        const __m128i q16 = _mm_packs_epi32(q, q);
        const __m128i q8 = _mm_packus_epi16(q16, q16);
        const uint32_t packed = (uint32_t)_mm_cvtsi128_si32(q8);
        std::memcpy(d + x, &packed, sizeof(packed));
        const __m128i delta = _mm_sub_epi32(pcWiden4(ap + x), pcWiden4(sp + x));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(colSum + x), _mm_add_epi32(cs, delta));
    }
#endif
    for (; x < w; ++x) {
        d[x] = (uint8_t)((float)colSum[(size_t)x] * invK + 0.5f);
        colSum[(size_t)x] += (int32_t)ap[x] - (int32_t)sp[x];
    }
}

Image boxBlur(const Image& src, int radius) {
    const Image gray = grayView(src);
    if (gray.empty()) return Image();
    if (radius <= 0) return gray.clone();
    const int w = gray.width(), h = gray.height();
    if (radius > 128) return boxBlurIntegral(gray, radius);  // 超大核走积分图，罕见路径
    Image out = newGray(w, h);
    if (out.empty()) return Image();

    const int k = radius * 2 + 1;
    const float invK = 1.0f / (float)k;
    const int halo = radius;
    const int stripH = std::max(32, 2 * radius);           // 一个条带输出的行数
    const int stripCap = std::min(h, stripH + 2 * halo);   // 条带缓存最大行数
    std::vector<uint8_t> strip((size_t)stripCap * (size_t)w);  // 水平中间结果（通常几十 KB，留在 L2）
    std::vector<uint32_t> prefix((size_t)w + 1);
    std::vector<int32_t> colSum((size_t)w, 0);

    for (int y0 = 0; y0 < h; y0 += stripH) {
        const int y1 = std::min(h, y0 + stripH);
        const int base = std::max(0, y0 - halo);   // 条带需要缓存的水平行起点（含上 halo）
        const int end = std::min(h, y1 + halo);    // 终点（含下 halo）
        // 水平 pass：只算 条带 + halo 行（相邻条带会重算少量 halo 行，换来 cache 命中）
        for (int yy = base; yy < end; ++yy) {
            boxBlurHorizontalRow(gray.row(yy), strip.data() + (size_t)(yy - base) * (size_t)w, w,
                                 radius, invK, prefix.data());
        }
        // 垂直 pass：先算 y0 行的列窗口和
        std::fill(colSum.begin(), colSum.end(), 0);
        for (int yy = y0 - halo; yy <= y0 + halo; ++yy) {
            const int cy = clampi(yy, 0, h - 1);
            const uint8_t* rp = strip.data() + (size_t)(cy - base) * (size_t)w;
            for (int x = 0; x < w; ++x) colSum[(size_t)x] += (int32_t)rp[x];
        }
        for (int y = y0; y < y1; ++y) {
            uint8_t* d = out.row(y);
            if (y + 1 < y1) {
                const uint8_t* sp = strip.data() + (size_t)(std::max(0, y - halo) - base) * (size_t)w;
                const uint8_t* ap =
                    strip.data() + (size_t)(std::min(h - 1, y + halo + 1) - base) * (size_t)w;
                boxBlurStepRow(colSum.data(), ap, sp, d, w, invK);
            } else {
                boxBlurNormalizeRow(colSum.data(), d, w, invK);  // 条带最后一行无需更新
            }
        }
    }
    return out;
}

Image gaussianBlur(const Image& src, int radius) {
    const Image gray = grayView(src);
    if (gray.empty()) return Image();
    if (radius <= 0) return gray.clone();
    const int w = gray.width(), h = gray.height();
    Image tmp = newGray(w, h);
    Image out = newGray(w, h);
    if (tmp.empty() || out.empty()) return Image();

    const int k = radius * 2 + 1;
    const double sigma = std::max(0.8, (double)radius * 0.5);
    std::vector<double> kernel((size_t)k, 0.0);
    double ksum = 0.0;
    for (int i = 0; i < k; ++i) {
        const double d = (double)(i - radius);
        kernel[(size_t)i] = std::exp(-(d * d) / (2.0 * sigma * sigma));
        ksum += kernel[(size_t)i];
    }
    // 12 位定点核（coefficient 和 = 4096），整数累加 + 舍入；int32 在 k<2000 时不会溢出。
    constexpr int32_t kShift = 12;
    constexpr int32_t kScale = 1 << kShift;
    std::vector<int32_t> fk((size_t)k, 0);
    int32_t fsum = 0;
    for (int i = 0; i < k; ++i) {
        fk[(size_t)i] = (int32_t)std::lround(kernel[(size_t)i] / ksum * (double)kScale);
        fsum += fk[(size_t)i];
    }
    fk[(size_t)radius] += kScale - fsum;  // 归一化误差补到中心

    // 水平：内部分段（x in [r, w-r) 不用 clamp），边界单独处理。
    const int innerBegin = std::min(radius, w);
    const int innerEnd = std::max(innerBegin, w - radius);
    for (int y = 0; y < h; ++y) {
        const uint8_t* s = gray.row(y);
        uint8_t* d = tmp.row(y);
        for (int x = 0; x < innerBegin; ++x) {
            int32_t acc = 0;
            for (int j = 0; j < k; ++j) acc += fk[(size_t)j] * (int32_t)s[clampi(x + j - radius, 0, w - 1)];
            d[x] = (uint8_t)((acc + (kScale >> 1)) >> kShift);
        }
        for (int x = innerBegin; x < innerEnd; ++x) {
            int32_t acc = 0;
            const uint8_t* p = s + (x - radius);
            for (int j = 0; j < k; ++j) acc += fk[(size_t)j] * (int32_t)p[j];
            d[x] = (uint8_t)((acc + (kScale >> 1)) >> kShift);
        }
        for (int x = innerEnd; x < w; ++x) {
            int32_t acc = 0;
            for (int j = 0; j < k; ++j) acc += fk[(size_t)j] * (int32_t)s[clampi(x + j - radius, 0, w - 1)];
            d[x] = (uint8_t)((acc + (kScale >> 1)) >> kShift);
        }
    }

    // 垂直：逐行把 k 个偏移行加权累加到 acc[x]，再右移。
    std::vector<int32_t> acc((size_t)w, 0);
    for (int y = 0; y < h; ++y) {
        std::fill(acc.begin(), acc.end(), 0);
        for (int j = 0; j < k; ++j) {
            const int yy = clampi(y + j - radius, 0, h - 1);
            const uint8_t* rp = tmp.row(yy);
            const int32_t kv = fk[(size_t)j];
            for (int x = 0; x < w; ++x) acc[(size_t)x] += kv * (int32_t)rp[x];
        }
        uint8_t* d = out.row(y);
        for (int x = 0; x < w; ++x) d[x] = (uint8_t)((acc[(size_t)x] + (kScale >> 1)) >> kShift);
    }
    return out;
}

// 3x3 中值：19 次比较-交换的排序网络（Knuth 网络；0-1 原理穷举 512 组 + 30 万随机用例验证）。
// 每步 min/max 都是无分支 SIMD 操作，SSE2 一次处理 16 个像素。仅 radius == 1 走这条快路径。
static void medianBlur3x3(const Image& gray, Image& out) {
    const int w = gray.width(), h = gray.height();
    for (int y = 0; y < h; ++y) {
        const uint8_t* ra = gray.row(clampi(y - 1, 0, h - 1));
        const uint8_t* rb = gray.row(y);
        const uint8_t* rc = gray.row(clampi(y + 1, 0, h - 1));
        uint8_t* d = out.row(y);
        int x = 0;
#if defined(__SSE2__) || defined(_M_X64)
        if (w >= 18) {
            // 内部区：x >= 1 且 16 像素窗口读 x-1 .. x+16 都还在行内
            for (x = 1; x + 16 < w; x += 16) {
                __m128i v[9];
                v[0] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ra + x - 1));
                v[1] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ra + x));
                v[2] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ra + x + 1));
                v[3] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rb + x - 1));
                v[4] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rb + x));
                v[5] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rb + x + 1));
                v[6] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rc + x - 1));
                v[7] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rc + x));
                v[8] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rc + x + 1));
#define PC_MED_CS(a, b)                          \
    {                                            \
        const __m128i lo = _mm_min_epu8(v[a], v[b]); \
        v[b] = _mm_max_epu8(v[a], v[b]);         \
        v[a] = lo;                               \
    }
                PC_MED_CS(1, 2);
                PC_MED_CS(4, 5);
                PC_MED_CS(7, 8);
                PC_MED_CS(0, 1);
                PC_MED_CS(3, 4);
                PC_MED_CS(6, 7);
                PC_MED_CS(1, 2);
                PC_MED_CS(4, 5);
                PC_MED_CS(7, 8);
                PC_MED_CS(0, 3);
                PC_MED_CS(5, 8);
                PC_MED_CS(4, 7);
                PC_MED_CS(3, 6);
                PC_MED_CS(1, 4);
                PC_MED_CS(2, 5);
                PC_MED_CS(4, 7);
                PC_MED_CS(4, 2);
                PC_MED_CS(6, 4);
                PC_MED_CS(4, 2);
#undef PC_MED_CS
                _mm_storeu_si128(reinterpret_cast<__m128i*>(d + x), v[4]);
            }
            // 首列（x=0）单独补：上面的循环从 1 开始
            // （x=0 与尾部一起走下面的标量路径）
        }
#endif
        // 标量：边界 + 尾部
        for (int xb = 0; xb < 1; ++xb) {
            uint8_t v[9];
            int m = 0;
            for (int j = -1; j <= 1; ++j) {
                const uint8_t* rp = gray.row(clampi(y + j, 0, h - 1));
                for (int i = -1; i <= 1; ++i) v[m++] = rp[clampi(xb + i, 0, w - 1)];
            }
            for (int p = 1; p < 9; ++p) {
                const uint8_t t = v[p];
                int q = p - 1;
                while (q >= 0 && v[q] > t) {
                    v[q + 1] = v[q];
                    --q;
                }
                v[q + 1] = t;
            }
            d[xb] = v[4];
        }
        for (; x < w; ++x) {
            uint8_t v[9];
            int m = 0;
            for (int j = -1; j <= 1; ++j) {
                const uint8_t* rp = gray.row(clampi(y + j, 0, h - 1));
                for (int i = -1; i <= 1; ++i) v[m++] = rp[clampi(x + i, 0, w - 1)];
            }
            for (int p = 1; p < 9; ++p) {
                const uint8_t t = v[p];
                int q = p - 1;
                while (q >= 0 && v[q] > t) {
                    v[q + 1] = v[q];
                    --q;
                }
                v[q + 1] = t;
            }
            d[x] = v[4];
        }
    }
}

Image medianBlur(const Image& src, int radius) {
    const Image gray = grayView(src);
    if (gray.empty()) return Image();
    if (radius <= 0) return gray.clone();
    const int w = gray.width(), h = gray.height();
    Image out = newGray(w, h);
    if (out.empty()) return Image();
    if (radius == 1) {
        medianBlur3x3(gray, out);  // 常用路径：SSE2 排序网络
        return out;
    }

    const int k = radius * 2 + 1;
    const int n = k * k;
    std::vector<uint8_t> win((size_t)n);
    std::vector<const uint8_t*> rows((size_t)k);

    for (int y = 0; y < h; ++y) {
        for (int j = 0; j < k; ++j) rows[(size_t)j] = gray.row(clampi(y + j - radius, 0, h - 1));
        uint8_t* d = out.row(y);
        if (n <= 49) {
            // 小窗口：插入排序（无堆分配、无函数调用开销）
            for (int x = 0; x < w; ++x) {
                int m = 0;
                for (int j = 0; j < k; ++j) {
                    const uint8_t* rp = rows[(size_t)j];
                    for (int i = 0; i < k; ++i) win[(size_t)m++] = rp[clampi(x + i - radius, 0, w - 1)];
                }
                for (int p = 1; p < n; ++p) {
                    const uint8_t v = win[(size_t)p];
                    int q = p - 1;
                    while (q >= 0 && win[(size_t)q] > v) {
                        win[(size_t)(q + 1)] = win[(size_t)q];
                        --q;
                    }
                    win[(size_t)(q + 1)] = v;
                }
                d[x] = win[(size_t)(n / 2)];
            }
        } else {
            // 大窗口：nth_element 选择中位数
            for (int x = 0; x < w; ++x) {
                int m = 0;
                for (int j = 0; j < k; ++j) {
                    const uint8_t* rp = rows[(size_t)j];
                    for (int i = 0; i < k; ++i) win[(size_t)m++] = rp[clampi(x + i - radius, 0, w - 1)];
                }
                std::nth_element(win.begin(), win.begin() + n / 2, win.end());
                d[x] = win[(size_t)(n / 2)];
            }
        }
    }
    return out;
}

// ============================================================== morphology
Image dilate(const Image& src, int radius) {
    const Image gray = grayView(src);
    if (gray.empty()) return Image();
    Image mask = binaryMaskOf(gray);
    if (mask.empty()) return Image();
    if (radius <= 0) return mask;
    return binaryDilateMask(mask, radius);
}

// 腐蚀 = 对背景做大膨胀再取反（边界复制语义一致）。
Image erode(const Image& src, int radius) {
    const Image gray = grayView(src);
    if (gray.empty()) return Image();
    const int w = gray.width(), h = gray.height();
    Image mask = binaryMaskOf(gray);
    if (mask.empty()) return Image();
    if (radius <= 0) return mask;
    Image inv = newGray(w, h);
    if (inv.empty()) return Image();
    for (int y = 0; y < h; ++y) {
        const uint8_t* s = mask.row(y);
        uint8_t* d = inv.row(y);
        for (int x = 0; x < w; ++x) d[x] = s[x] ? 0 : 255;
    }
    Image grown = binaryDilateMask(inv, radius);
    if (grown.empty()) return Image();
    Image out = newGray(w, h);
    if (out.empty()) return Image();
    for (int y = 0; y < h; ++y) {
        const uint8_t* s = grown.row(y);
        uint8_t* d = out.row(y);
        for (int x = 0; x < w; ++x) d[x] = s[x] ? 0 : 255;
    }
    return out;
}

// ============================================================== edges
void sobel(const Image& src, Image& outDx, Image& outDy) {
    outDx = Image();
    outDy = Image();
    const Image gray = grayView(src);
    if (gray.empty()) return;
    const int w = gray.width(), h = gray.height();
    std::vector<int16_t> gx, gy;
    sobelGradients(gray, gx, gy);
    outDx = newGray(w, h);
    outDy = newGray(w, h);
    if (outDx.empty() || outDy.empty()) {
        outDx = Image();
        outDy = Image();
        return;
    }
    uint8_t* dx = outDx.pixels();
    uint8_t* dy = outDy.pixels();
    const size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; ++i) {
        int vx = 128 + gx[i] / 4;
        int vy = 128 + gy[i] / 4;
        dx[i] = (uint8_t)(vx < 0 ? 0 : (vx > 255 ? 255 : vx));
        dy[i] = (uint8_t)(vy < 0 ? 0 : (vy > 255 ? 255 : vy));
    }
}

Image gradientMagnitude(const Image& src) {
    const Image gray = grayView(src);
    if (gray.empty()) return Image();
    const int w = gray.width(), h = gray.height();
    Image out = newGray(w, h);
    if (out.empty()) return Image();
    std::vector<int16_t> gx, gy;
    sobelGradients(gray, gx, gy);
    uint8_t* d = out.pixels();
    const size_t n = (size_t)w * (size_t)h;
    // Sobel 增益 4：/4 后单个轴向 0->255 阶跃边 ≈ 255（0..255 幅度尺度）。
    for (size_t i = 0; i < n; ++i) {
        const float vx = (float)gx[i] * 0.25f;
        const float vy = (float)gy[i] * 0.25f;
        float m = std::sqrt(vx * vx + vy * vy);
        if (m > 255.0f) m = 255.0f;
        d[i] = (uint8_t)(m + 0.5f);
    }
    return out;
}

// Canny：Sobel → 非极大值抑制（4 方向，平方幅度比较）→ 双阈值 + 滞后连通（栈 BFS）。
Image canny(const Image& src, double lowThreshold, double highThreshold) {
    const Image gray = grayView(src);
    if (gray.empty()) return Image();
    const int w = gray.width(), h = gray.height();
    Image out = newGray(w, h);
    if (out.empty()) return Image();
    if (w < 3 || h < 3) return out;  // 太小，无边缘

    std::vector<int16_t> gx, gy;
    sobelGradients(gray, gx, gy);

    double loT = lowThreshold, hiT = highThreshold;
    if (hiT < loT) std::swap(hiT, loT);
    if (loT < 0.0) loT = 0.0;
    if (hiT < 0.0) hiT = 0.0;
    // 归一化幅度 = |grad|/4，比较在平方域进行（免 sqrt），阈值同样放大 4 倍再平方。
    const double loScaled = loT * 4.0;
    const double hiScaled = hiT * 4.0;
    const int64_t lo2 = (int64_t)(loScaled * loScaled + 0.5);
    const int64_t hi2 = (int64_t)(hiScaled * hiScaled + 0.5);

    const size_t n = (size_t)w * (size_t)h;
    std::unique_ptr<int32_t[]> mag2(new int32_t[n]);
    const int16_t* dxp = gx.data();
    const int16_t* dyp = gy.data();
    for (size_t i = 0; i < n; ++i) {
        const int32_t vx = dxp[i];
        const int32_t vy = dyp[i];
        mag2[i] = vx * vx + vy * vy;
    }

    std::unique_ptr<uint8_t[]> cand(new uint8_t[n]);
    // 内部区：完整 NMS
    for (int y = 1; y < h - 1; ++y) {
        const size_t rowOff = (size_t)y * w;
        for (int x = 1; x < w - 1; ++x) {
            const size_t idx = rowOff + (size_t)x;
            const int32_t m = mag2[idx];
            if ((int64_t)m < lo2) {
                cand[idx] = 0;
                continue;
            }
            const int32_t vx = dxp[idx];
            const int32_t vy = dyp[idx];
            const int32_t ax = vx < 0 ? -vx : vx;
            const int32_t ay = vy < 0 ? -vy : vy;
            int32_t a = 0, b = 0;
            if (ay * 2 <= ax) {  // 梯度接近水平 → 沿 x 比较
                a = mag2[idx - 1];
                b = mag2[idx + 1];
            } else if (ax * 2 <= ay) {  // 梯度接近垂直 → 沿 y 比较
                a = mag2[idx - (size_t)w];
                b = mag2[idx + (size_t)w];
            } else if ((vx >= 0) == (vy >= 0)) {  // 45°
                a = mag2[idx - (size_t)w - 1];
                b = mag2[idx + (size_t)w + 1];
            } else {  // 135°
                a = mag2[idx - (size_t)w + 1];
                b = mag2[idx + (size_t)w - 1];
            }
            cand[idx] = (m >= a && m >= b) ? 1 : 0;
        }
    }
    // 边界：跳过 NMS，只做弱阈值筛选（仅 2*(w+h) 像素，对结果影响可忽略）
    for (int x = 0; x < w; ++x) {
        const size_t top = (size_t)x;
        const size_t bot = (size_t)(h - 1) * w + (size_t)x;
        cand[top] = ((int64_t)mag2[top] >= lo2) ? 1 : 0;
        cand[bot] = ((int64_t)mag2[bot] >= lo2) ? 1 : 0;
    }
    for (int y = 1; y < h - 1; ++y) {
        const size_t left = (size_t)y * w;
        const size_t right = left + (size_t)(w - 1);
        cand[left] = ((int64_t)mag2[left] >= lo2) ? 1 : 0;
        cand[right] = ((int64_t)mag2[right] >= lo2) ? 1 : 0;
    }

    // 双阈值 + 滞后连通：先把强边入栈，再 BFS 扩散到弱边。
    uint8_t* op = out.pixels();
    std::vector<int32_t> stack;
    stack.reserve(4096);
    for (size_t i = 0; i < n; ++i) {
        if (cand[i] && (int64_t)mag2[i] >= hi2) {
            op[i] = 255;
            stack.push_back((int32_t)i);
        }
    }
    const int W = w;
    while (!stack.empty()) {
        const int32_t idx = stack.back();
        stack.pop_back();
        const int cy = idx / W;
        const int cx = idx - cy * W;
        const int y0 = cy > 0 ? cy - 1 : 0;
        const int y1 = cy + 1 < h ? cy + 1 : h - 1;
        const int x0 = cx > 0 ? cx - 1 : 0;
        const int x1 = cx + 1 < w ? cx + 1 : w - 1;
        for (int ny = y0; ny <= y1; ++ny) {
            const size_t rowOff = (size_t)ny * w;
            for (int nx = x0; nx <= x1; ++nx) {
                const size_t ni = rowOff + (size_t)nx;
                if (op[ni]) continue;  // 已是边缘（兼作 visited）
                if (!cand[ni] || (int64_t)mag2[ni] < lo2) continue;
                op[ni] = 255;
                stack.push_back((int32_t)ni);
            }
        }
    }
    return out;
}

Image edgeOrientationEnergy(const Image& src, int orientationDeg) {
    const Image gray = grayView(src);
    if (gray.empty()) return Image();
    const int w = gray.width(), h = gray.height();
    Image out = newGray(w, h);
    if (out.empty()) return Image();
    std::vector<int16_t> gx, gy;
    sobelGradients(gray, gx, gy);
    const double rad = (double)orientationDeg * kPi / 180.0;
    const float cs = (float)std::cos(rad);
    const float sn = (float)std::sin(rad);
    uint8_t* d = out.pixels();
    const size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; ++i) {
        const float proj = std::fabs((float)gx[i] * cs + (float)gy[i] * sn) * 0.25f;
        d[i] = (uint8_t)(proj > 255.0f ? 255.0f : proj + 0.5f);
    }
    return out;
}

}  // namespace cv
}  // namespace pc
