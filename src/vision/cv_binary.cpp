// paperclip/src/vision/cv_binary.cpp
// vision-cv-a：二值图分析与框聚类（8 连通域 / 标记 / 行与列分组）。
//
// 约定（与 include/paperclip/vision/cv.h 一致）：
//   * 输入期望 GRAY8；非 GRAY8 先 toGray() 兜底。非 0 像素视为前景（输出语义严格 0/255）。
//   * 空图 / 零尺寸安全返回（不崩溃）。
//   * 连通域采用"单遍扫描 + 并查集（路径减半）+ 每临时标号统计"，8 连通；
//     label 从 1 开始，0 = 背景。
//   * connectedComponents()：按 area 降序返回，label 重排为 1..N（方便下游直接索引）。
//   * labelComponents()：返回原始连通域总数 K；labels 长度 = w*h、取值 0..K；
//     out 只包含 area >= minArea 的连通域（label 保持 labels 图中的编号，按 area 降序排列），
//     因此 out 里的 label 不一定连续——需要连续编号请用 connectedComponents()。
//   * groupIntoRows/Columns：先按主轴排序，再贪心合并"主轴方向重叠或间距 <= tolerancePx"的框；
//     可处理一个高框桥接多行/列的情况（合并所有命中分组）；输出顺序为主轴升序（行：上→下，列：左→右）。

#include "paperclip/vision/cv.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace pc {
namespace cv {
namespace {

// 只读 GRAY8 视图：GRAY8 直接共享，其他格式转换一次。
Image grayView(const Image& img) {
    if (img.empty()) return Image();
    if (img.format() == PixelFormat::GRAY8) return img;
    return img.toGray();
}

// 并查集：标签 1-based，parent_[0] 占位不用。
class Dsu {
public:
    void reset() {
        parent_.clear();
        parent_.push_back(0);
    }
    int32_t make() {
        const int32_t id = (int32_t)parent_.size();
        parent_.push_back(id);
        return id;
    }
    int32_t find(int32_t x) {
        while (parent_[(size_t)x] != x) {
            parent_[(size_t)x] = parent_[(size_t)parent_[(size_t)x]];  // 路径减半
            x = parent_[(size_t)x];
        }
        return x;
    }
    void unite(int32_t a, int32_t b) {
        a = find(a);
        b = find(b);
        if (a == b) return;
        if (a < b) parent_[(size_t)b] = a;  // 小标号做根：结果与扫描顺序无关，确定
        else parent_[(size_t)a] = b;
    }
    int32_t size() const { return (int32_t)parent_.size(); }

private:
    std::vector<int32_t> parent_;
};

// 每个临时 label 的累计统计（area / box / 坐标和）。
struct LabelStats {
    int area = 0;
    int minX = 0, maxX = 0, minY = 0, maxY = 0;
    int64_t sumX = 0, sumY = 0;

    inline void add(int x, int y) {
        if (area == 0) {
            minX = maxX = x;
            minY = maxY = y;
        } else {
            if (x < minX) minX = x;
            if (x > maxX) maxX = x;
            if (y < minY) minY = y;
            if (y > maxY) maxY = y;
        }
        ++area;
        sumX += x;
        sumY += y;
    }
    inline void merge(const LabelStats& o) {
        if (o.area <= 0) return;
        if (area == 0) {
            *this = o;
            return;
        }
        if (o.minX < minX) minX = o.minX;
        if (o.maxX > maxX) maxX = o.maxX;
        if (o.minY < minY) minY = o.minY;
        if (o.maxY > maxY) maxY = o.maxY;
        area += o.area;
        sumX += o.sumX;
        sumY += o.sumY;
    }
};

struct RawComp {
    int32_t label = 0;
    int area = 0;
    RectI box;
    double sumX = 0.0;
    double sumY = 0.0;
};

struct LabelResult {
    int32_t count = 0;                  // K：最终连通域数量
    std::vector<RawComp> comps;         // 1..K（按 label 升序）
    std::vector<int32_t> finalOfProv;   // 临时标号 -> 最终标号（0 = 未使用）
};

// 单遍扫描 + 并查集；labelsScratch 必须是 w*h 的 int32 缓冲区（内部清零，只写前景像素）。
// 返回前把同一连通域的临时标号统计合并成最终 component。
LabelResult labelBinary(const Image& bin, int32_t* labelsScratch) {
    LabelResult res;
    const int w = bin.width(), h = bin.height();
    if (w <= 0 || h <= 0 || !labelsScratch) return res;

    std::memset(labelsScratch, 0, sizeof(int32_t) * (size_t)w * (size_t)h);
    Dsu dsu;
    dsu.reset();
    std::vector<LabelStats> stats;
    stats.push_back(LabelStats());  // 0 号占位；保证 stats.size() == dsu.size()

    for (int y = 0; y < h; ++y) {
        const uint8_t* row = bin.row(y);
        int32_t* lab = labelsScratch + (size_t)y * w;
        const uint8_t* prow = (y > 0) ? bin.row(y - 1) : nullptr;
        const int32_t* plab = (y > 0) ? labelsScratch + (size_t)(y - 1) * w : nullptr;

        auto process = [&](int x) {
            if (!row[x]) return;  // 背景：labelsScratch 已为 0
            int32_t l = (x > 0) ? lab[x - 1] : 0;  // W
            if (prow) {
                if (x > 0) {  // NW
                    const int32_t p = plab[x - 1];
                    if (p) {
                        if (!l) l = p;
                        else dsu.unite(l, p);
                    }
                }
                {  // N
                    const int32_t p = plab[x];
                    if (p) {
                        if (!l) l = p;
                        else dsu.unite(l, p);
                    }
                }
                if (x + 1 < w) {  // NE
                    const int32_t p = plab[x + 1];
                    if (p) {
                        if (!l) l = p;
                        else dsu.unite(l, p);
                    }
                }
            }
            if (!l) {
                l = dsu.make();
                stats.push_back(LabelStats());  // 与 dsu 同步增长
            } else {
                l = dsu.find(l);
            }
            lab[x] = l;
            stats[(size_t)l].add(x, y);
        };

        int x = 0;
        if (prow) {
            // 背景常见：8 像素一组，全 0 直接跳过（前景稀疏时大幅省掉逐像素开销）
            const int wordEnd = w - 7;
            for (; x < wordEnd; x += 8) {
                uint64_t word = 0;
                std::memcpy(&word, row + x, sizeof(word));
                if (word == 0) continue;
                for (int i = 0; i < 8; ++i) process(x + i);
            }
        }
        for (; x < w; ++x) process(x);
    }

    // ---------- 压缩临时标号 + 汇总统计 ----------
    const int32_t rawSize = dsu.size();
    std::vector<int32_t> remap((size_t)rawSize, 0);
    res.finalOfProv.assign((size_t)rawSize, 0);
    int32_t K = 0;
    for (int32_t i = 1; i < rawSize; ++i) {
        const int32_t root = dsu.find(i);
        int32_t& slot = remap[(size_t)root];
        if (slot == 0) slot = ++K;
        res.finalOfProv[(size_t)i] = slot;
    }
    res.count = K;
    if (K == 0) return res;

    std::vector<LabelStats> agg((size_t)K + 1);
    for (int32_t i = 1; i < rawSize; ++i) {
        const int32_t f = res.finalOfProv[(size_t)i];
        if (f > 0) agg[(size_t)f].merge(stats[(size_t)i]);
    }
    res.comps.reserve((size_t)K);
    for (int32_t i = 1; i <= K; ++i) {
        const LabelStats& a = agg[(size_t)i];
        if (a.area <= 0) continue;
        RawComp c;
        c.label = i;
        c.area = a.area;
        c.box = RectI(a.minX, a.minY, a.maxX - a.minX + 1, a.maxY - a.minY + 1);
        c.sumX = (double)a.sumX;
        c.sumY = (double)a.sumY;
        res.comps.push_back(c);
    }
    return res;
}

Component makeComponent(const RawComp& c, int label) {
    Component comp;
    comp.box = c.box;
    comp.area = c.area;
    comp.label = label;
    comp.fillRatio = c.box.area() > 0 ? (double)c.area / (double)c.box.area() : 0.0;
    comp.centroid = PointI((int)std::lround(c.sumX / (double)c.area),
                           (int)std::lround(c.sumY / (double)c.area));
    return comp;
}

// 行/列聚类的公共实现：byRow=true 按 y 聚类，否则按 x。
std::vector<RectI> groupBoxes(const std::vector<RectI>& boxes, int tolerancePx, bool byRow) {
    std::vector<RectI> groups;
    if (boxes.empty()) return groups;
    const int tol = tolerancePx < 0 ? 0 : tolerancePx;

    std::vector<int> order;
    order.reserve(boxes.size());
    for (int i = 0; i < (int)boxes.size(); ++i) {
        if (!boxes[(size_t)i].empty()) order.push_back(i);
    }
    if (order.empty()) return groups;

    std::sort(order.begin(), order.end(), [&boxes, byRow](int a, int b) {
        const RectI& ra = boxes[(size_t)a];
        const RectI& rb = boxes[(size_t)b];
        if (byRow) {
            if (ra.y != rb.y) return ra.y < rb.y;
            if (ra.x != rb.x) return ra.x < rb.x;
        } else {
            if (ra.x != rb.x) return ra.x < rb.x;
            if (ra.y != rb.y) return ra.y < rb.y;
        }
        return a < b;  // 完全相同时按原顺序，保证稳定
    });

    std::vector<RectI> active;   // 当前分组矩形
    std::vector<char> dead;      // 该分组已被合并进更早的分组
    for (int idx : order) {
        const RectI b = boxes[(size_t)idx];
        int first = -1;
        for (int g = 0; g < (int)active.size(); ++g) {
            if (dead[(size_t)g]) continue;
            const RectI& a = active[(size_t)g];
            const bool near = byRow ? (b.y <= a.bottom() + tol && a.y <= b.bottom() + tol)
                                    : (b.x <= a.right() + tol && a.x <= b.right() + tol);
            if (!near) continue;
            if (first < 0) {
                first = g;
            } else {
                // 一个框同时邻近多个分组（桥接）→ 合并，保持顺序稳定
                active[(size_t)first] = active[(size_t)first].united(a);
                dead[(size_t)g] = 1;
            }
        }
        if (first >= 0) active[(size_t)first] = active[(size_t)first].united(b);
        else {
            active.push_back(b);
            dead.push_back(0);
        }
    }

    groups.reserve(active.size());
    for (int g = 0; g < (int)active.size(); ++g) {
        if (!dead[(size_t)g] && !active[(size_t)g].empty()) groups.push_back(active[(size_t)g]);
    }
    // 最终按主轴排序，输出确定（行：上→下；列：左→右）
    std::sort(groups.begin(), groups.end(), [byRow](const RectI& a, const RectI& b) {
        if (byRow) {
            if (a.y != b.y) return a.y < b.y;
            return a.x < b.x;
        }
        if (a.x != b.x) return a.x < b.x;
        return a.y < b.y;
    });
    return groups;
}

}  // namespace

// ============================================================== connected components
std::vector<Component> connectedComponents(const Image& bin, int minArea, int maxArea) {
    std::vector<Component> out;
    const Image gray = grayView(bin);
    if (gray.empty()) return out;
    const size_t n = (size_t)gray.width() * (size_t)gray.height();
    std::unique_ptr<int32_t[]> scratch(new int32_t[n]);  // 不初始化，labelBinary 内部 memset
    LabelResult res = labelBinary(gray, scratch.get());
    if (res.count <= 0 || res.comps.empty()) return out;

    std::sort(res.comps.begin(), res.comps.end(), [](const RawComp& a, const RawComp& b) {
        if (a.area != b.area) return a.area > b.area;  // 面积降序
        return a.label < b.label;                      // 同面积按标号，结果确定
    });

    const int minA = minArea < 0 ? 0 : minArea;
    out.reserve(res.comps.size());
    for (const RawComp& c : res.comps) {
        if (c.area < minA) continue;
        if (maxArea > 0 && c.area > maxArea) continue;
        out.push_back(makeComponent(c, (int)out.size() + 1));  // 面积降序后重排 1-based 连续编号
    }
    return out;
}

int labelComponents(const Image& bin, std::vector<int32_t>& labels, std::vector<Component>& out,
                    int minArea) {
    out.clear();
    labels.clear();
    const Image gray = grayView(bin);
    if (gray.empty()) return 0;
    const int w = gray.width(), h = gray.height();
    labels.assign((size_t)w * (size_t)h, 0);
    LabelResult res = labelBinary(gray, labels.data());
    if (res.count <= 0 || res.comps.empty()) return 0;

    // 把临时标号替换成最终标号（背景保持 0）
    const size_t n = labels.size();
    for (size_t i = 0; i < n; ++i) {
        const int32_t p = labels[i];
        if (p) labels[i] = res.finalOfProv[(size_t)p];
    }

    std::sort(res.comps.begin(), res.comps.end(), [](const RawComp& a, const RawComp& b) {
        if (a.area != b.area) return a.area > b.area;
        return a.label < b.label;
    });
    const int minA = minArea < 0 ? 0 : minArea;
    out.reserve(res.comps.size());
    for (const RawComp& c : res.comps) {
        if (c.area < minA) continue;
        out.push_back(makeComponent(c, (int)c.label));  // 保持 labels 图内编号
    }
    return (int)res.count;
}

// ============================================================== row / column grouping
std::vector<RectI> groupIntoRows(const std::vector<RectI>& boxes, int tolerancePx) {
    return groupBoxes(boxes, tolerancePx, true);
}

std::vector<RectI> groupIntoColumns(const std::vector<RectI>& boxes, int tolerancePx) {
    return groupBoxes(boxes, tolerancePx, false);
}

}  // namespace cv
}  // namespace pc
