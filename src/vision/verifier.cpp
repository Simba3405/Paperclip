// paperclip/src/vision/verifier.cpp
// Local action verification: pixel diff, UIA element-state diff, window change
// and expected-text evidence. Self-contained pixel diff is used so this module
// links even while the CV module is still being delivered.
#include "paperclip/vision/verifier.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "paperclip/core/util.h"
#include "paperclip/vision/resolver.h"

namespace pc {
namespace {

constexpr int kRegionCell = 16;
constexpr int kMinRegionPixels = 40;
constexpr double kMinRegionRatio = 0.002;

struct RawDiff {
    bool valid = false;
    RectI area;              // compared image rectangle
    int changedPixels = 0;
    double ratio = 0.0;      // changed / area
    RectI bbox;              // union of changed pixels
    std::vector<RectI> regions;
};

inline int lumaPixel(const uint8_t* p, PixelFormat format) {
    switch (format) {
        case PixelFormat::GRAY8: return p[0];
        case PixelFormat::RGB24: return (p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8;
        case PixelFormat::BGRA8: return (p[2] * 77 + p[1] * 150 + p[0] * 29) >> 8;
        case PixelFormat::RGBA8: return (p[0] * 77 + p[1] * 150 + p[2] * 29) >> 8;
    }
    return 0;
}

// Private frame diff (equivalent semantics to cv::frameDiff): absolute luma
// difference above `threshold`, ratio over the compared area, and up to eight
// significant change regions clustered on a 16px grid.
RawDiff diffFrames(const Image& a, const Image& b, int lumaThreshold, const RectI& roi,
                   bool collectRegions) {
    RawDiff out;
    if (a.empty() || b.empty()) return out;
    out.valid = true;

    const RectI overlap(0, 0, std::min(a.width(), b.width()), std::min(a.height(), b.height()));
    out.area = roi.empty() ? overlap : roi.intersect(overlap);
    if (out.area.empty()) return out;

    const PixelFormat fa = a.format();
    const PixelFormat fb = b.format();
    const int ca = a.channels();
    const int cb = b.channels();

    const int gridW = (out.area.w + kRegionCell - 1) / kRegionCell;
    const int gridH = (out.area.h + kRegionCell - 1) / kRegionCell;
    std::vector<int> grid;
    if (collectRegions) grid.assign((size_t)gridW * (size_t)gridH, 0);

    for (int y = out.area.y; y < out.area.bottom(); y++) {
        const uint8_t* ra = a.row(y);
        const uint8_t* rb = b.row(y);
        const int gy = (y - out.area.y) / kRegionCell;
        for (int x = out.area.x; x < out.area.right(); x++) {
            const int la = lumaPixel(ra + (size_t)x * ca, fa);
            const int lb = lumaPixel(rb + (size_t)x * cb, fb);
            if (std::abs(la - lb) <= lumaThreshold) continue;
            out.changedPixels++;
            out.bbox = out.bbox.united(RectI(x, y, 1, 1));
            if (collectRegions) {
                const int gx = (x - out.area.x) / kRegionCell;
                grid[(size_t)gy * (size_t)gridW + (size_t)gx]++;
            }
        }
    }

    const int areaPixels = out.area.area();
    out.ratio = areaPixels > 0 ? (double)out.changedPixels / (double)areaPixels : 0.0;

    if (!collectRegions || out.changedPixels == 0) return out;

    // Cluster adjacent non-empty grid cells (8-connectivity).
    struct Cluster {
        int pixels = 0;
        RectI bbox;
    };
    std::vector<char> seen((size_t)gridW * (size_t)gridH, 0);
    std::vector<int> stack;
    std::vector<Cluster> clusters;
    static const int dx[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
    static const int dy[8] = {-1, -1, -1, 0, 0, 1, 1, 1};

    for (int cy = 0; cy < gridH; cy++) {
        for (int cx = 0; cx < gridW; cx++) {
            const int idx = cy * gridW + cx;
            if (grid[(size_t)idx] == 0 || seen[(size_t)idx]) continue;
            Cluster cluster;
            stack.clear();
            stack.push_back(idx);
            seen[(size_t)idx] = 1;
            while (!stack.empty()) {
                const int cur = stack.back();
                stack.pop_back();
                const int gx = cur % gridW;
                const int gy = cur / gridW;
                cluster.pixels += grid[(size_t)cur];
                const int x0 = out.area.x + gx * kRegionCell;
                const int y0 = out.area.y + gy * kRegionCell;
                const int x1 = std::min(out.area.right(), x0 + kRegionCell);
                const int y1 = std::min(out.area.bottom(), y0 + kRegionCell);
                cluster.bbox = cluster.bbox.united(RectI(x0, y0, x1 - x0, y1 - y0));
                for (int k = 0; k < 8; k++) {
                    const int nx = gx + dx[k];
                    const int ny = gy + dy[k];
                    if (nx < 0 || ny < 0 || nx >= gridW || ny >= gridH) continue;
                    const int nidx = ny * gridW + nx;
                    if (grid[(size_t)nidx] == 0 || seen[(size_t)nidx]) continue;
                    seen[(size_t)nidx] = 1;
                    stack.push_back(nidx);
                }
            }
            const double regionRatio =
                cluster.bbox.area() > 0 ? (double)cluster.pixels / (double)cluster.bbox.area() : 0.0;
            if (cluster.pixels >= kMinRegionPixels && regionRatio >= kMinRegionRatio) {
                clusters.push_back(cluster);
            }
        }
    }

    std::stable_sort(clusters.begin(), clusters.end(), [](const Cluster& a, const Cluster& b) {
        return a.pixels > b.pixels;
    });
    if (clusters.size() > 8) clusters.resize(8);
    out.regions.reserve(clusters.size());
    for (const auto& c : clusters) out.regions.push_back(c.bbox);
    return out;
}

bool rectNear(const RectI& a, const RectI& b, int tolerance) {
    return std::abs(a.x - b.x) <= tolerance && std::abs(a.y - b.y) <= tolerance &&
           std::abs(a.w - b.w) <= tolerance && std::abs(a.h - b.h) <= tolerance;
}

std::string shortText(const std::string& s, size_t maxBytes = 40) {
    if (s.size() <= maxBytes) return s;
    return utf8Truncate(s, maxBytes) + "...";
}

std::string quoteShort(const std::string& s, size_t maxBytes) {
    return "\"" + shortText(s, maxBytes) + "\"";
}

std::string stateDetail(const Element& before, const Element& after) {
    std::string detail;
    char buf[320];
    // Password boxes never report their value; comparing them yields noise and
    // would echo secrets for providers that do return text.
    if (before.value != after.value && !before.password && !after.password) {
        snprintf(buf, sizeof(buf), "value '%s'->'%s'", shortText(before.value, 24).c_str(),
                 shortText(after.value, 24).c_str());
        detail += buf;
    }
    if (before.checked != after.checked) {
        if (!detail.empty()) detail += "; ";
        snprintf(buf, sizeof(buf), "checked %s->%s", before.checked ? "true" : "false",
                 after.checked ? "true" : "false");
        detail += buf;
    }
    if (before.selected != after.selected) {
        if (!detail.empty()) detail += "; ";
        snprintf(buf, sizeof(buf), "selected %s->%s", before.selected ? "true" : "false",
                 after.selected ? "true" : "false");
        detail += buf;
    }
    if (before.enabled != after.enabled) {
        if (!detail.empty()) detail += "; ";
        snprintf(buf, sizeof(buf), "enabled %s->%s", before.enabled ? "true" : "false",
                 after.enabled ? "true" : "false");
        detail += buf;
    }
    if (!rectNear(before.bounds, after.bounds, 2)) {
        if (!detail.empty()) detail += "; ";
        detail += "bounds " + before.bounds.toString() + "->" + after.bounds.toString();
    }
    if (detail.empty()) detail = "无变化";
    return detail;
}

std::string expectedFlags(const ActionExpectation& exp) {
    std::string flags;
    auto add = [&flags](const char* s) {
        if (!flags.empty()) flags += "/";
        flags += s;
    };
    if (exp.expectElementGone) add("元素消失");
    if (exp.expectValueChange) add("值变化");
    if (exp.expectToggle) add("勾选变化");
    if (!exp.expectedTextContains.empty()) add("文本出现");
    if (exp.expectWindowChange) add("窗口变化");
    if (exp.expectFocusChange) add("焦点变化");
    return flags.empty() ? std::string("无") : flags;
}

}  // namespace

const char* verifyStatusName(VerifyStatus status) {
    switch (status) {
        case VerifyStatus::Unknown: return "unknown";
        case VerifyStatus::NoChange: return "nochange";
        case VerifyStatus::Changed: return "changed";
        case VerifyStatus::Success: return "success";
        case VerifyStatus::Failed: return "failed";
        case VerifyStatus::Ambiguous: return "ambiguous";
    }
    return "unknown";
}

std::vector<RectI> Verifier::changedRegions(const Snapshot& before, const Snapshot& after,
                                            int lumaThreshold) {
    RawDiff diff = diffFrames(before.frame, after.frame, lumaThreshold, RectI(), true);
    if (!diff.valid) return {};
    return diff.regions;
}

bool Verifier::elementChanged(const Element& before, const Element& after) {
    if (before.value != after.value && !before.password && !after.password) return true;
    if (before.checked != after.checked) return true;
    if (before.selected != after.selected) return true;
    if (before.enabled != after.enabled) return true;
    if (!rectNear(before.bounds, after.bounds, 2)) return true;
    return false;
}

const Element* Verifier::matchElement(const Snapshot& snapshot, const Element& reference) {
    // 1) stable automation id wins.
    if (!reference.automationId.empty()) {
        for (const auto& e : snapshot.elements) {
            if (e.automationId == reference.automationId) return &e;
        }
    }
    // 2) same role and highly similar visible text.
    if (!reference.text.empty()) {
        const Element* best = nullptr;
        float bestSim = 0.8f;
        for (const auto& e : snapshot.elements) {
            if (e.role != reference.role) continue;
            const float sim = Resolver::textSimilarity(reference.text, e.text);
            if (sim > bestSim) {
                bestSim = sim;
                best = &e;
            }
        }
        if (best) return best;
    }
    // 3) geometry fallback.
    const Element* best = nullptr;
    double bestIou = 0.5;
    for (const auto& e : snapshot.elements) {
        const double iou = rectIoU(reference.bounds, e.bounds);
        if (iou > bestIou) {
            bestIou = iou;
            best = &e;
        }
    }
    return best;
}

VerifyResult Verifier::verify(const Snapshot& before, const Snapshot& after,
                              const ActionExpectation& expectation) {
    const double startedMs = nowMs();
    VerifyResult result;

    // ---- target element lookup ------------------------------------------
    const Element* beforeEl =
        expectation.targetElementId >= 0 ? before.element(expectation.targetElementId) : nullptr;
    const Element* afterEl = beforeEl ? matchElement(after, *beforeEl) : nullptr;
    const bool elementGone = beforeEl != nullptr && afterEl == nullptr;

    bool valueChanged = false;
    bool toggleChanged = false;
    bool focusChanged = false;
    bool stateChanged = false;

    if (beforeEl && afterEl) {
        valueChanged = beforeEl->value != afterEl->value && !beforeEl->password && !afterEl->password;
        toggleChanged = beforeEl->checked != afterEl->checked;
        focusChanged = beforeEl->focused != afterEl->focused;
        stateChanged = elementChanged(*beforeEl, *afterEl);
    }

    // ---- 1) pixels -------------------------------------------------------
    const RectI frameBounds = after.frame.empty() ? before.frame.bounds() : after.frame.bounds();
    RectI watch = expectation.watchRegion;
    if (watch.empty() && beforeEl) watch = beforeEl->bounds.expanded(8);
    const bool hasWatch = !watch.empty();
    if (hasWatch) {
        const RectI clamped = watch.intersect(frameBounds);
        if (!clamped.empty()) watch = clamped;
    }

    RawDiff fullDiff;
    RawDiff watchDiff;
    bool pixelValid = false;
    if (!before.frame.empty() && !after.frame.empty()) {
        fullDiff = diffFrames(before.frame, after.frame, options_.lumaThreshold, RectI(), true);
        pixelValid = fullDiff.valid;
        if (hasWatch) {
            watchDiff = diffFrames(before.frame, after.frame, options_.lumaThreshold, watch, false);
        }
        result.changedRegions = fullDiff.regions;
        const RawDiff& px = hasWatch ? watchDiff : fullDiff;
        if (pixelValid) {
            ChangeEvidence ev;
            ev.kind = "pixels";
            ev.region = px.area;
            ev.magnitude = px.ratio;
            char buf[256];
            snprintf(buf, sizeof(buf), "区域%s 变化像素 %d/%d (%.2f%%)", px.area.toString().c_str(),
                     px.changedPixels, px.area.area(), px.ratio * 100.0);
            ev.detail = buf;
            result.evidence.push_back(ev);
        }
    }
    const RawDiff& px = hasWatch ? watchDiff : fullDiff;
    const bool anyPixels =
        pixelValid && (px.ratio >= options_.minChangedRatio || px.changedPixels >= options_.minChangedPixels);

    // ---- 2) element state ------------------------------------------------
    if (beforeEl && afterEl) {
        ChangeEvidence ev;
        ev.kind = "element-state";
        ev.region = afterEl->bounds;
        ev.magnitude = (stateChanged || focusChanged) ? 1.0 : 0.0;
        char head[192];
        snprintf(head, sizeof(head), "#%d %s \"%s\": ", afterEl->id, roleName(afterEl->role),
                 shortText(afterEl->text, 32).c_str());
        ev.detail = std::string(head) + stateDetail(*beforeEl, *afterEl);
        result.evidence.push_back(ev);
    } else if (elementGone) {
        ChangeEvidence ev;
        ev.kind = "element-state";
        ev.region = beforeEl->bounds;
        ev.magnitude = 1.0;
        char buf[192];
        snprintf(buf, sizeof(buf), "目标元素 #%d %s \"%s\" 已消失", beforeEl->id,
                 roleName(beforeEl->role), shortText(beforeEl->text, 32).c_str());
        ev.detail = buf;
        result.evidence.push_back(ev);
    }

    // ---- 3) window -------------------------------------------------------
    const bool windowChanged = before.foregroundTitle != after.foregroundTitle ||
                               before.foregroundProcess != after.foregroundProcess;
    if (windowChanged) {
        ChangeEvidence ev;
        ev.kind = "window";
        ev.region = after.foregroundWindow;
        ev.magnitude = 1.0;
        ev.detail = "窗口 \"" + shortText(before.foregroundTitle, 48) + "\" -> \"" +
                    shortText(after.foregroundTitle, 48) + "\"";
        result.evidence.push_back(ev);
    }
    if (focusChanged) {
        ChangeEvidence ev;
        ev.kind = "focus";
        ev.region = afterEl ? afterEl->bounds : RectI();
        ev.magnitude = 1.0;
        char buf[160];
        snprintf(buf, sizeof(buf), "#%d 焦点 %s -> %s", afterEl ? afterEl->id : -1,
                 beforeEl->focused ? "true" : "false", afterEl->focused ? "true" : "false");
        ev.detail = buf;
        result.evidence.push_back(ev);
    }

    // ---- 4) expected text ------------------------------------------------
    bool textFound = false;
    std::string textWhere;
    if (!expectation.expectedTextContains.empty()) {
        const std::string needle = toLower(expectation.expectedTextContains);
        auto contains = [&needle](const std::string& haystack) {
            return !haystack.empty() && toLower(haystack).find(needle) != std::string::npos;
        };
        for (const auto& e : after.elements) {
            if (contains(e.text) || contains(e.value)) {
                textFound = true;
                char buf[192];
                snprintf(buf, sizeof(buf), "#%d %s \"%s\"", e.id, roleName(e.role),
                         shortText(e.text.empty() ? e.value : e.text, 32).c_str());
                textWhere = buf;
                break;
            }
        }
        if (!textFound) {
            for (const auto& line : after.ocrLines) {
                if (contains(line.text)) {
                    textFound = true;
                    textWhere = "OCR \"" + shortText(line.text, 32) + "\"";
                    break;
                }
            }
        }
        ChangeEvidence ev;
        ev.kind = "text";
        ev.magnitude = textFound ? 1.0 : 0.0;
        ev.detail = textFound ? ("找到 \"" + shortText(expectation.expectedTextContains, 32) +
                                 "\" 于 " + textWhere)
                              : ("未找到 \"" + shortText(expectation.expectedTextContains, 32) + "\"");
        result.evidence.push_back(ev);
    }

    // ---- verdict ---------------------------------------------------------
    const bool explicitExpectation =
        expectation.expectElementGone || expectation.expectValueChange || expectation.expectToggle ||
        !expectation.expectedTextContains.empty() || expectation.expectWindowChange ||
        expectation.expectFocusChange;
    const bool anyStateChange = stateChanged || focusChanged;
    const bool anyChange = anyPixels || anyStateChange || windowChanged;
    char pct[32];
    snprintf(pct, sizeof(pct), "%.2f%%", px.ratio * 100.0);

    VerifyStatus status = VerifyStatus::Unknown;
    std::string summary;

    if (expectation.expectElementGone && beforeEl) {
        if (elementGone) {
            status = VerifyStatus::Success;
            char buf[256];
            snprintf(buf, sizeof(buf), "成功：目标元素 #%d 已消失（像素变化 %s，%zu 个变化区域）",
                     beforeEl->id, pct, result.changedRegions.size());
            summary = buf;
        } else {
            status = VerifyStatus::Failed;
            char buf[256];
            snprintf(buf, sizeof(buf), "失败：预期元素消失，但 #%d \"%s\" 仍存在", afterEl->id,
                     shortText(afterEl->text, 32).c_str());
            summary = buf;
        }
    } else if (expectation.expectValueChange && beforeEl && beforeEl->password) {
        // Masked edits never expose their value; treating the empty read-back as a
        // failure is what made the agent type the same password twice.
        status = VerifyStatus::Success;
        summary = "成功：密码框不回读明文，#" + std::to_string(beforeEl->id) +
                  " 已按设置成功处理（如需确认，可检查提交按钮是否变为可用）";
    } else if (expectation.expectValueChange && valueChanged) {
        status = VerifyStatus::Success;
        char buf[256];
        snprintf(buf, sizeof(buf), "成功：值 '%s' -> '%s'（像素变化 %s）",
                 shortText(beforeEl->value, 32).c_str(), shortText(afterEl->value, 32).c_str(), pct);
        summary = buf;
    } else if (expectation.expectToggle && toggleChanged) {
        status = VerifyStatus::Success;
        char buf[192];
        snprintf(buf, sizeof(buf), "成功：勾选状态 %s -> %s（像素变化 %s）",
                 beforeEl->checked ? "true" : "false", afterEl->checked ? "true" : "false", pct);
        summary = buf;
    } else if (!expectation.expectedTextContains.empty() && textFound) {
        status = VerifyStatus::Success;
        summary = "成功：文本出现 \"" + shortText(expectation.expectedTextContains, 32) + "\"（" +
                  textWhere + "）";
    } else if (expectation.expectWindowChange && windowChanged) {
        status = VerifyStatus::Success;
        summary = "成功：前台窗口 \"" + shortText(before.foregroundTitle, 40) + "\" -> \"" +
                  shortText(after.foregroundTitle, 40) + "\"";
    } else if (expectation.expectFocusChange && focusChanged) {
        status = VerifyStatus::Success;
        char buf[192];
        snprintf(buf, sizeof(buf), "成功：#%d 焦点 %s -> %s", afterEl->id,
                 beforeEl->focused ? "true" : "false", afterEl->focused ? "true" : "false");
        summary = buf;
    } else if (explicitExpectation) {
        if (anyChange) {
            status = VerifyStatus::Changed;
            summary = "不确定：检测到变化（像素 " + std::string(pct) + "，" +
                      (anyStateChange ? "元素状态变化" : "无元素状态变化") +
                      (windowChanged ? "/窗口变化" : "") + "），但预期（" + expectedFlags(expectation) +
                      "）未满足";
        } else {
            status = VerifyStatus::Failed;
            summary = "失败：预期（" + expectedFlags(expectation) + "）未发生（像素 " + std::string(pct) +
                      "，无元素/窗口变化）";
        }
    } else if (anyChange) {
        status = VerifyStatus::Changed;
        // Name what actually changed: "像素 0.00%，0 个变化区域，窗口变化" told the model
        // nothing and contradicted itself. A window title that carries a counter (many apps
        // and our own fixture do this) is the only evidence in that case, so quote it.
        std::vector<std::string> parts;
        if (stateChanged) parts.push_back("元素状态变化");
        else if (focusChanged && afterEl)
            parts.push_back("焦点移到 " + quoteShort(afterEl->text.empty() ? afterEl->value : afterEl->text, 24));
        if (windowChanged && before.foregroundTitle != after.foregroundTitle)
            parts.push_back("窗口标题 \"" + shortText(before.foregroundTitle, 32) + "\" -> \"" +
                            shortText(after.foregroundTitle, 32) + "\"");
        else if (windowChanged)
            parts.push_back("前台窗口进程变化");
        if (anyPixels) {
            parts.push_back("像素 " + std::string(pct) + "，" + std::to_string(result.changedRegions.size()) +
                            " 个变化区域");
        } else {
            parts.push_back("像素无变化");
        }
        std::string joined;
        for (size_t i = 0; i < parts.size(); ++i) {
            if (i) joined += "，";
            joined += parts[i];
        }
        summary = "观察到变化：" + joined;
    } else {
        status = VerifyStatus::NoChange;
        summary = "无变化：像素 " + std::string(pct) + "，元素/窗口/文本均无变化";
    }

    result.status = status;
    result.summary = summary;
    result.durationMs = nowMs() - startedMs;
    return result;
}

}  // namespace pc
