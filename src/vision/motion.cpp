// paperclip/src/vision/motion.cpp
// Dynamic vision: frame differencing + connected regions + cross-frame tracking.
//
// 设计要点（针对 1080p @ 30-60fps，只分析变化像素）：
//   1. 第一遍 SSE2 逐像素求 |prev-cur|，只统计 changed 数量与**变化包围盒（bbox）**，
//      同时记录每行是否变化；整帧无变化时直接返回（不做任何分配/连通域）。
//   2. 第二遍只对 bbox 区域生成 mask，并只在 bbox 上跑 connectedComponents
//      （静止/小目标场景 bbox 很小，连通域成本从 2M 像素降到几百~几万像素）。
//   3. 帧差得到的是"运动扫掠区域"（旧位置+新位置），会把同一物体的前后两条边拆开：
//      按上一帧估计的位移做 bbox 邻接合并成 1 个 blob，再用位移矢量把扫掠盒裁剪回
//      当前物体盒（质心沿运动方向回补半个位移），这样 box/centroid 更贴近物体真实位置。
//   4. 复用 prevGray / mask 缓冲区（Impl 内），不做每帧全图 malloc；prev 帧复制一份，
//      避免调用方复用同一 buffer 原地改写时帧差失效。
#include "paperclip/vision/motion.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <vector>

#include "paperclip/vision/cv.h"

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace pc {
namespace motion {

namespace {

constexpr double kPi = 3.14159265358979323846;
// 同一帧被连续 analyze 时 timestamp delta 可能是 0 或亚毫秒，必须钳下限，否则速度会被放大成天文数字。
constexpr double kMinFrameIntervalMs = 4.0;
// 速度上限（屏幕宽 1920，>20000px/s 没有物理意义，只会是噪声/时间戳抖动）。
constexpr double kMaxVelocityPxPerSec = 20000.0;
// timeline.summary() 里超过该速度用"快速"描述，避免模型被离谱数字带偏。
constexpr double kFastVelocityPxPerSec = 8000.0;
// 小面积噪声轨迹：box 任一边 < 该值且 ageFrames < 3 时从 timeline 过滤（如 10x2 的闪烁块）。
constexpr int kTinyTrackSidePx = 20;

double nowMsLocal() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// 屏幕坐标系方向：0 = 右, 90 = 下。
double directionDeg(const PointI& from, const PointI& to) {
    const double dx = (double)(to.x - from.x);
    const double dy = (double)(to.y - from.y);
    if (std::abs(dx) < 1e-9 && std::abs(dy) < 1e-9) return 0.0;
    double deg = std::atan2(dy, dx) * 180.0 / kPi;
    if (deg < 0) deg += 360.0;
    return deg;
}

const char* directionName(double deg) {
    if (deg < 22.5 || deg >= 337.5) return "右";
    if (deg < 67.5) return "右下";
    if (deg < 112.5) return "下";
    if (deg < 157.5) return "左下";
    if (deg < 202.5) return "左";
    if (deg < 247.5) return "左上";
    if (deg < 292.5) return "上";
    return "右上";
}

// 合并用的中间 blob（重心用 double，便于按面积加权合并）。
struct Blob {
    RectI box;
    int area = 0;
    double cx = 0;
    double cy = 0;
};

// 两个半开区间 [a0,a1) / [b0,b1) 之间的间隙（重叠时为 0）。
inline int intervalGap(int a0, int a1, int b0, int b1) {
    if (a1 <= b0) return b0 - a1;
    if (b1 <= a0) return a0 - b1;
    return 0;
}

// 贪心合并"包围盒间距 <= gapPx"的 blob（帧差把同一物体的前后两条边拆成两个 blob）。
void mergeBlobs(std::vector<Blob>& blobs, int gapPx) {
    if (blobs.size() < 2) return;
    std::sort(blobs.begin(), blobs.end(),
              [](const Blob& a, const Blob& b) { return a.area > b.area; });
    const int gap = std::max(0, gapPx);
    std::vector<char> dead(blobs.size(), 0);
    bool mergedAny = true;
    while (mergedAny) {
        mergedAny = false;
        for (size_t i = 0; i < blobs.size() && !mergedAny; ++i) {
            if (dead[i]) continue;
            for (size_t j = i + 1; j < blobs.size(); ++j) {
                if (dead[j]) continue;
                const RectI& a = blobs[i].box;
                const RectI& b = blobs[j].box;
                if (intervalGap(a.x, a.right(), b.x, b.right()) > gap) continue;
                if (intervalGap(a.y, a.bottom(), b.y, b.bottom()) > gap) continue;
                Blob& keep = blobs[i];
                const Blob& gone = blobs[j];
                const int total = keep.area + gone.area;
                if (total > 0) {
                    keep.cx = (keep.cx * keep.area + gone.cx * gone.area) / (double)total;
                    keep.cy = (keep.cy * keep.area + gone.cy * gone.area) / (double)total;
                }
                keep.box = keep.box.united(gone.box);
                keep.area = total;
                dead[j] = 1;
                mergedAny = true;
                break;
            }
        }
    }
    std::vector<Blob> out;
    out.reserve(blobs.size());
    for (size_t i = 0; i < blobs.size(); ++i) {
        if (!dead[i]) out.push_back(blobs[i]);
    }
    std::sort(out.begin(), out.end(), [](const Blob& a, const Blob& b) { return a.area > b.area; });
    blobs.swap(out);
}

// 帧差得到的是"扫掠盒"：box = 旧位置 ∪ 新位置，质心 = 当前物体质心 - 位移/2。
// 用上一帧到这一帧的位移 (dx,dy) 把尾部裁掉，并回补半个位移 → 更接近当前物体。
void refineSweptBox(RectI& box, PointI& centroid, int dx, int dy) {
    const int adx = std::abs(dx);
    const int ady = std::abs(dy);
    if (adx == 0 && ady == 0) return;
    if (adx >= ady) {
        int trim = 0;
        if (dx > 0) {  // 向右：左侧是尾迹
            trim = std::min(dx, box.w - 2);
            if (trim > 0) {
                box.x += trim;
                box.w -= trim;
            }
        } else if (dx < 0) {  // 向左：右侧是尾迹
            trim = std::min(-dx, box.w - 2);
            if (trim > 0) box.w -= trim;
        }
        centroid.x += dx / 2;
    } else {
        int trim = 0;
        if (dy > 0) {  // 向下：上方是尾迹
            trim = std::min(dy, box.h - 2);
            if (trim > 0) {
                box.y += trim;
                box.h -= trim;
            }
        } else if (dy < 0) {  // 向上：下方是尾迹
            trim = std::min(-dy, box.h - 2);
            if (trim > 0) box.h -= trim;
        }
        centroid.y += dy / 2;
    }
    if (box.w < 1) box.w = 1;
    if (box.h < 1) box.h = 1;
}

// 把 gray 复制进复用的 prevGray 缓冲（尺寸变了才重新 create）。
void copyGrayInto(Image& dst, const Image& src) {
    const int w = src.width(), h = src.height();
    if (dst.width() != w || dst.height() != h || dst.format() != PixelFormat::GRAY8) {
        dst = Image::create(w, h, PixelFormat::GRAY8);
    }
    if (dst.empty()) return;
    for (int y = 0; y < h; ++y) std::memcpy(dst.row(y), src.row(y), (size_t)w);
}

// 快路径灰度转换（比 Image::toGray 的逐像素 switch 快 ~2x）：桌面帧是 BGRA8，
// 1080p 每帧转换从 ~5.7ms 降到 ~2ms。GRAY8 直接拷贝。
void fastGrayInto(const Image& src, Image& dst) {
    const int w = src.width(), h = src.height();
    if (w <= 0 || h <= 0) {
        dst = Image();
        return;
    }
    if (dst.width() != w || dst.height() != h || dst.format() != PixelFormat::GRAY8) {
        dst = Image::create(w, h, PixelFormat::GRAY8);
    }
    if (dst.empty()) return;
    switch (src.format()) {
        case PixelFormat::GRAY8:
            for (int y = 0; y < h; ++y) std::memcpy(dst.row(y), src.row(y), (size_t)w);
            break;
        case PixelFormat::BGRA8:  // B,G,R,A：luma = (77R + 150G + 29B) >> 8
            for (int y = 0; y < h; ++y) {
                const uint8_t* s = src.row(y);
                uint8_t* d = dst.row(y);
                for (int x = 0; x < w; ++x) {
                    d[x] = (uint8_t)((s[x * 4 + 2] * 77 + s[x * 4 + 1] * 150 + s[x * 4] * 29) >> 8);
                }
            }
            break;
        case PixelFormat::RGBA8:  // R,G,B,A
            for (int y = 0; y < h; ++y) {
                const uint8_t* s = src.row(y);
                uint8_t* d = dst.row(y);
                for (int x = 0; x < w; ++x) {
                    d[x] = (uint8_t)((s[x * 4] * 77 + s[x * 4 + 1] * 150 + s[x * 4 + 2] * 29) >> 8);
                }
            }
            break;
        case PixelFormat::RGB24:  // R,G,B
            for (int y = 0; y < h; ++y) {
                const uint8_t* s = src.row(y);
                uint8_t* d = dst.row(y);
                for (int x = 0; x < w; ++x) {
                    d[x] = (uint8_t)((s[x * 3] * 77 + s[x * 3 + 1] * 150 + s[x * 3 + 2] * 29) >> 8);
                }
            }
            break;
    }
}

// 两个方向角的最小差值（0..180）。
inline double angleDiffDeg(double a, double b) {
    double d = std::fmod(std::abs(a - b), 360.0);
    if (d > 180.0) d = 360.0 - d;
    return d;
}

}  // namespace

struct MotionAnalyzer::Impl {
    Image prevGray;                 // 复用的上一帧灰度（自己持有，避免调用方 buffer 复用问题）
    Image grayScratch;              // 复用的 BGRA/RGBA/RGB24 -> GRAY8 转换缓冲
    Image mask;                     // 复用的 bbox 尺寸变化 mask
    std::map<int, TrackState> tracks;
    std::map<int, TrackState> bestTracks;
    int nextId = 1;

    double sumChanged = 0;
    double peakChanged = 0;
    double sumEnergy = 0;
    int sceneChanges = 0;
    int frames = 0;
    double firstMs = -1;
    double lastMs = 0;
    double displacement = 0;        // 平滑后的"每帧位移"估计（合并间隙 / 扫掠盒修正用）
};

MotionAnalyzer::MotionAnalyzer() : impl_(new Impl) {}
MotionAnalyzer::~MotionAnalyzer() = default;

void MotionAnalyzer::reset() {
    *impl_ = Impl();
    hasPrev_ = false;
}

MotionFrame MotionAnalyzer::analyze(const Image& frame, double timestampMs) {
    MotionFrame out;
    out.timestampMs = timestampMs;
    if (frame.empty()) return out;
    const double t0 = nowMsLocal();
    ++impl_->frames;
    if (impl_->firstMs < 0) impl_->firstMs = timestampMs;
    impl_->lastMs = timestampMs;

    // 颜色格式先在复用缓冲里快速转灰度（BGRA 桌面帧是常态）。
    const Image* grayPtr = &frame;
    if (frame.format() != PixelFormat::GRAY8) {
        fastGrayInto(frame, impl_->grayScratch);
        if (impl_->grayScratch.empty()) return out;
        grayPtr = &impl_->grayScratch;
    }
    const Image& gray = *grayPtr;
    const int w = gray.width();
    const int h = gray.height();
    if (w <= 0 || h <= 0) return out;

    // 第一帧（或尺寸变化）：初始化 prev 缓冲后直接返回。
    if (!hasPrev_ || impl_->prevGray.width() != w || impl_->prevGray.height() != h) {
        copyGrayInto(impl_->prevGray, gray);
        impl_->tracks.clear();
        impl_->bestTracks.clear();
        impl_->displacement = 0;
        hasPrev_ = true;
        out.seq = (uint64_t)impl_->frames;
        out.analyzeMs = nowMsLocal() - t0;
        return out;
    }

    const int thr = std::max(0, std::min(255, config_.lumaThreshold));
    const size_t framePixels = (size_t)w * (size_t)h;

    // ---- 第一遍：SSE2 帧差 → changed 数量 + 变化 bbox（不写 mask） ----
    int changed = 0;
    int minX = w, maxX = -1, minY = h, maxY = -1;
#if defined(__SSE2__) || defined(_M_X64)
    const __m128i vThr = _mm_set1_epi8((char)thr);
    const __m128i vOnes = _mm_set1_epi8((char)0xFF);
    const __m128i vZero = _mm_setzero_si128();
#endif
    for (int y = 0; y < h; ++y) {
        const uint8_t* a = impl_->prevGray.row(y);
        const uint8_t* b = gray.row(y);
        int rowChanged = 0;
        int rowMin = w;
        int rowMax = -1;
        int x = 0;
#if defined(__SSE2__) || defined(_M_X64)
        for (; x + 16 <= w; x += 16) {
            const __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + x));
            const __m128i vb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + x));
            const __m128i diff = _mm_or_si128(_mm_subs_epu8(va, vb), _mm_subs_epu8(vb, va));
            const __m128i gt = _mm_subs_epu8(diff, vThr);  // > thr 时为非 0
            const __m128i eqZero = _mm_cmpeq_epi8(gt, vZero);
            const __m128i chMask = _mm_andnot_si128(eqZero, vOnes);
            const unsigned bits = (unsigned)_mm_movemask_epi8(chMask);
            if (bits) {
                rowChanged += __builtin_popcount(bits);
                const int first = __builtin_ctz(bits);
                const int last = 31 - __builtin_clz(bits);
                if (x + first < rowMin) rowMin = x + first;
                if (x + last > rowMax) rowMax = x + last;
            }
        }
#endif
        for (; x < w; ++x) {
            const int diff = std::abs((int)a[x] - (int)b[x]);
            if (diff > thr) {
                ++rowChanged;
                if (x < rowMin) rowMin = x;
                if (x > rowMax) rowMax = x;
            }
        }
        if (rowChanged > 0) {
            changed += rowChanged;
            if (rowMin < minX) minX = rowMin;
            if (rowMax > maxX) maxX = rowMax;
            if (y < minY) minY = y;
            if (y > maxY) maxY = y;
        }
    }

    out.changedRatio = framePixels > 0 ? (double)changed / (double)framePixels : 0.0;
    out.seq = (uint64_t)impl_->frames;
    if (out.changedRatio > config_.sceneChangeRatio) out.sceneChanged = true;
    if (out.sceneChanged) {
        // 场景切换：旧轨迹全部作废，避免跨场景的错误关联。
        impl_->tracks.clear();
        impl_->bestTracks.clear();
        impl_->displacement = 0;
    }

    // ---- 第二遍：只在 bbox 上生成 mask + 连通域 ----
    std::vector<Blob> blobs;
    if (changed > 0) {
        const int bx = minX, by = minY;
        const int bw = maxX - minX + 1, bh = maxY - minY + 1;
        if (impl_->mask.width() != bw || impl_->mask.height() != bh ||
            impl_->mask.format() != PixelFormat::GRAY8) {
            impl_->mask = Image::create(bw, bh, PixelFormat::GRAY8);
        }
        if (!impl_->mask.empty()) {
            // 生成 bbox mask（SSE2 直接写 0xFF/0x00）
            for (int yy = 0; yy < bh; ++yy) {
                const uint8_t* a = impl_->prevGray.row(by + yy) + bx;
                const uint8_t* b = gray.row(by + yy) + bx;
                uint8_t* m = impl_->mask.row(yy);
                int xx = 0;
#if defined(__SSE2__) || defined(_M_X64)
                for (; xx + 16 <= bw; xx += 16) {
                    const __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a + xx));
                    const __m128i vb = _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + xx));
                    const __m128i diff =
                        _mm_or_si128(_mm_subs_epu8(va, vb), _mm_subs_epu8(vb, va));
                    const __m128i gt = _mm_subs_epu8(diff, vThr);
                    const __m128i eqZero = _mm_cmpeq_epi8(gt, vZero);
                    const __m128i chMask = _mm_andnot_si128(eqZero, vOnes);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(m + xx), chMask);
                }
#endif
                for (; xx < bw; ++xx) {
                    m[xx] = (std::abs((int)a[xx] - (int)b[xx]) > thr) ? 255 : 0;
                }
            }

            std::vector<cv::Component> comps =
                cv::connectedComponents(impl_->mask, config_.minRegionArea);
            blobs.reserve(comps.size());
            for (const cv::Component& c : comps) {
                Blob blob;
                blob.box = RectI(c.box.x + bx, c.box.y + by, c.box.w, c.box.h);
                blob.area = c.area;
                blob.cx = (double)(c.centroid.x + bx);
                blob.cy = (double)(c.centroid.y + by);
                blobs.push_back(blob);
            }
        }
    }

    // ---- 合并同一物体被帧差拆开的前后边缘 ----
    const double mergeGap = std::min(240.0, std::max(24.0, impl_->displacement * 2.0 + 16.0));
    mergeBlobs(blobs, (int)std::lround(mergeGap));
    if ((int)blobs.size() > config_.maxRegions) {
        blobs.resize((size_t)std::max(1, config_.maxRegions));
    }

    // ---- 跨帧关联：IoU + 质心距离 ----
    const double maxDist = std::max(160.0, impl_->displacement * 3.0 + 48.0);
    std::map<int, bool> usedTracks;
    double maxDisplacementThisFrame = 0.0;
    for (const Blob& blob : blobs) {
        int bestId = -1;
        double bestScore = -1.0;
        const PointI blobCentroid((int)std::lround(blob.cx), (int)std::lround(blob.cy));
        for (auto& kv : impl_->tracks) {
            if (usedTracks.count(kv.first)) continue;
            TrackState& ts = kv.second;
            const double iou = rectIoU(ts.box, blob.box);
            const double dist = std::sqrt((double)rectDistanceSq(ts.box, blob.box));
            const double score = iou + std::max(0.0, 1.0 - dist / 600.0) * 0.35;
            if (score > bestScore && (iou >= config_.trackIouThreshold || dist < maxDist)) {
                bestScore = score;
                bestId = kv.first;
            }
        }

        MotionRegion reg;
        reg.box = blob.box;
        reg.centroid = blobCentroid;
        reg.prevCentroid = blobCentroid;
        reg.areaRatio = (double)blob.box.area() / (double)framePixels;
        reg.energy = blob.box.area() > 0
                         ? std::min(1.0, (double)blob.area / (double)blob.box.area())
                         : 0.0;

        if (bestId >= 0) {
            TrackState& ts = impl_->tracks[bestId];
            usedTracks[bestId] = true;
            reg.id = bestId;
            reg.prevCentroid = ts.centroid;
            const double dx = (double)(blobCentroid.x - ts.centroid.x);
            const double dy = (double)(blobCentroid.y - ts.centroid.y);
            const double moved = std::sqrt(dx * dx + dy * dy);
            // 帧间隔下限 4ms + 速度上限 20000px/s：防止同帧连续 analyze 的亚毫秒 delta 把速度放大成离谱值。
            const double elapsed = std::max(kMinFrameIntervalMs, timestampMs - ts.lastSeenMs);
            double velocity = moved * 1000.0 / elapsed;
            if (!(velocity >= 0.0)) velocity = 0.0;  // NaN 防御
            reg.velocityPxPerSec = std::min(velocity, kMaxVelocityPxPerSec);
            reg.directionDeg = directionDeg(ts.centroid, blobCentroid);
            reg.ageFrames = ts.ageFrames + 1;
            // 把"扫掠盒"修正成"当前物体盒"（box/centroid 更准）
            if (!out.sceneChanged) {
                refineSweptBox(reg.box, reg.centroid, (int)std::lround(dx), (int)std::lround(dy));
            }
            maxDisplacementThisFrame = std::max(maxDisplacementThisFrame, moved);

            ts.prevCentroid = ts.centroid;
            ts.centroid = blobCentroid;  // 保存"扫掠盒"质心（下一帧速度/方向估计用）
            ts.box = blob.box;
            ts.lastSeenMs = timestampMs;
            ts.ageFrames = reg.ageFrames;
            ts.misses = 0;
            ts.peakEnergy = std::max(ts.peakEnergy, reg.energy);
            ts.peakVelocity = std::max(ts.peakVelocity, reg.velocityPxPerSec);
            ts.directionDeg = reg.directionDeg;
            ts.totalMoved += moved;

            TrackState& best = impl_->bestTracks[reg.id];
            best.id = reg.id;
            best.box = reg.box;
            best.centroid = reg.centroid;
            best.prevCentroid = reg.prevCentroid;
            best.lastSeenMs = timestampMs;
            best.ageFrames = std::max(best.ageFrames, reg.ageFrames);
            best.peakEnergy = std::max(best.peakEnergy, reg.energy);
            best.peakVelocity = std::max(best.peakVelocity, reg.velocityPxPerSec);
            best.directionDeg = reg.directionDeg;
            best.totalMoved = ts.totalMoved;
        } else {
            reg.id = impl_->nextId++;
            reg.ageFrames = 1;
            TrackState ts;
            ts.id = reg.id;
            ts.box = blob.box;
            ts.centroid = blobCentroid;
            ts.prevCentroid = blobCentroid;
            ts.lastSeenMs = timestampMs;
            ts.ageFrames = 1;
            ts.peakEnergy = reg.energy;
            ts.peakVelocity = 0;
            impl_->tracks[reg.id] = ts;

            TrackState& best = impl_->bestTracks[reg.id];
            best.id = reg.id;
            best.box = reg.box;
            best.centroid = reg.centroid;
            best.prevCentroid = reg.centroid;
            best.lastSeenMs = timestampMs;
            best.ageFrames = 1;
            best.peakEnergy = reg.energy;
        }
        out.regions.push_back(reg);
    }

    // ---- 消失轨迹 aging ----
    for (auto it = impl_->tracks.begin(); it != impl_->tracks.end();) {
        if (!usedTracks.count(it->first)) {
            if (++it->second.misses > config_.maxTrackMisses) {
                it = impl_->tracks.erase(it);
            } else {
                ++it;
            }
        } else {
            ++it;
        }
    }

    // 平滑位移估计（静止时自然衰减到 0）
    impl_->displacement = impl_->displacement * 0.7 + maxDisplacementThisFrame * 0.3;

    out.motionEnergy = std::min(1.0, out.changedRatio * 6.0);
    impl_->sumChanged += out.changedRatio;
    impl_->peakChanged = std::max(impl_->peakChanged, out.changedRatio);
    impl_->sumEnergy += out.motionEnergy;
    if (out.sceneChanged) ++impl_->sceneChanges;

    // 保存当前帧为下一帧的 prev（复制进复用缓冲，避免与调用方 buffer 别名）
    copyGrayInto(impl_->prevGray, gray);
    out.analyzeMs = nowMsLocal() - t0;
    return out;
}

MotionTimeline MotionAnalyzer::timeline() const {
    MotionTimeline tl;
    tl.frames = impl_->frames;
    tl.durationMs = impl_->firstMs >= 0 ? (impl_->lastMs - impl_->firstMs) : 0;
    if (impl_->frames > 0) {
        tl.avgChangedRatio = impl_->sumChanged / impl_->frames;
        tl.avgMotionEnergy = impl_->sumEnergy / impl_->frames;
    }
    tl.peakChangedRatio = impl_->peakChanged;
    tl.sceneChanges = impl_->sceneChanges;
    for (const auto& kv : impl_->bestTracks) {
        const TrackState& ts = kv.second;
        if (ts.ageFrames < 2 && ts.peakEnergy < 0.25) continue;  // 过滤单帧噪点
        // 小面积轨迹基本是闪烁噪声（例如 10x2 的块）：短寿命 / 填充率低 / 速度离谱的都过滤掉，
        // 避免 watch 摘要里出现"物体(513,642 10x2) 快速 方向 下"这种误导信息。
        const bool tinyBox = ts.box.w < kTinyTrackSidePx || ts.box.h < kTinyTrackSidePx;
        if (tinyBox && (ts.ageFrames < 3 || ts.peakEnergy < 0.5 ||
                        ts.peakVelocity > kFastVelocityPxPerSec))
            continue;
        MotionRegion r;
        r.id = ts.id;
        r.box = ts.box;
        r.centroid = ts.centroid;
        r.prevCentroid = ts.prevCentroid;
        r.velocityPxPerSec = ts.peakVelocity;
        r.directionDeg = ts.directionDeg;
        r.energy = ts.peakEnergy;
        r.ageFrames = ts.ageFrames;
        r.areaRatio = 0.0;
        tl.tracks.push_back(r);
    }
    std::sort(tl.tracks.begin(), tl.tracks.end(), [](const MotionRegion& a, const MotionRegion& b) {
        return a.energy * (a.velocityPxPerSec + 1.0) > b.energy * (b.velocityPxPerSec + 1.0);
    });
    // 去重：同一物理物体因 id 更替（遮挡/折返/重建）可能出现多条轨迹，
    // 位置高度重叠且方向一致时合并（保留更强的一条，age 取最大）。
    if (tl.tracks.size() > 1) {
        std::vector<MotionRegion> deduped;
        deduped.reserve(tl.tracks.size());
        for (const MotionRegion& cand : tl.tracks) {
            bool merged = false;
            for (MotionRegion& kept : deduped) {
                if (rectIoU(kept.box, cand.box) < 0.5) continue;
                if (angleDiffDeg(kept.directionDeg, cand.directionDeg) > 45.0) continue;
                kept.ageFrames = std::max(kept.ageFrames, cand.ageFrames);
                kept.energy = std::max(kept.energy, cand.energy);
                merged = true;
                break;
            }
            if (!merged) deduped.push_back(cand);
        }
        tl.tracks.swap(deduped);
    }
    if ((int)tl.tracks.size() > 6) tl.tracks.resize(6);
    return tl;
}

std::string MotionTimeline::summary() const {
    if (frames == 0) return "没有采集到帧。";
    char buf[512];
    if (tracks.empty()) {
        snprintf(buf, sizeof(buf), "画面基本静止：%.0fms 内 %d 帧，平均变化 %.2f%%，无显著运动物体。",
                 durationMs, frames, avgChangedRatio * 100.0);
        return buf;
    }
    std::string detail;
    int shown = 0;
    for (const auto& t : tracks) {
        if (shown++ >= 3) break;
        // 高速物体用"快速"而不是离谱的 px/s 数字（避免模型把 110860px/s 当真）。
        char speed[64];
        if (t.velocityPxPerSec > kFastVelocityPxPerSec) {
            snprintf(speed, sizeof(speed), "快速");
        } else {
            snprintf(speed, sizeof(speed), "速度 %.0fpx/s", t.velocityPxPerSec);
        }
        char one[192];
        snprintf(one, sizeof(one), "物体(%d,%d %dx%d) %s 方向 %s", t.box.x, t.box.y, t.box.w,
                 t.box.h, speed, directionName(t.directionDeg));
        if (!detail.empty()) detail += "；";
        detail += one;
    }
    char scene[64] = "";
    if (sceneChanges > 0) snprintf(scene, sizeof(scene), "，场景切换 %d 次", sceneChanges);
    snprintf(buf, sizeof(buf), "检测到 %zu 个运动区域，%.0fms 内 %d 帧，平均变化 %.2f%%%s：%s",
             tracks.size(), durationMs, frames, avgChangedRatio * 100.0, scene, detail.c_str());
    return buf;
}

}  // namespace motion
}  // namespace pc
