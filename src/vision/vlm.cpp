// paperclip/src/vision/vlm.cpp
// Vision-language model query layer.
//
// Role in the product: the expensive/slow planner LLM decides *what* to do; this
// layer lets a team of cheap/free vision models observe many screen regions in
// parallel ("what does this CAPTCHA ask?", "which enemy is closest?") without
// serialising the whole agent on one screenshot per step.
//
// Implementation notes:
//  * Capture: prefer VisionEngine's ScreenCapture (DXGI, fast). If the engine is
//    missing/not ready or the grab fails, fall back to platform::captureGdi()
//    (works everywhere). An empty region means "whole virtual desktop".
//    ScreenCapture is documented as NOT thread safe, so every capture (and every
//    engine hint helper that captures internally: perceiveQuick/describe/watch)
//    is serialised through one process-wide mutex; HTTP calls run in parallel.
//  * Upload: downscale to an effective width cap of 640 by default (override:
//    config option "vision.max_width" or VisionCostPolicy::maxWidth; never
//    upscales), convert to RGB24 (encodePng writes bytes as-is, so BGRA would
//    swap red/blue), PNG encode, base64 -> OpenAI `image_url` data URI
//    (net/model.cpp attaches images only when the routed ModelConfig has
//    `vision=true` - config rows must use the `vision` type).
//  * Token saving (2026-11): local-first OCR/grounding (0 VLM tokens),
//    client LRU cache (sha256(image+system+prompt+model), TTL 60s, 64 entries),
//    llama-server prompt cache (`cache_prompt=true`, image part FIRST so the
//    image prefix is shared across questions), auto max_tokens (24 short /
//    120 description), temperature 0, short system prompt, and an optional
//    VisionCostPolicy budget (calls + prompt tokens per task).
//  * HTTP: requests are built here (PostVisionChat) instead of ModelClient so the
//    VLM layer can send cache_prompt/temperature and parse cached-token usage;
//    only loopback servers get cache_prompt (strict cloud APIs may reject it).
//  * Routing: query.modelTask -> route("vision") -> anyVision(); if none of the
//    candidates is a vision model we do NOT call the network: we answer from the
//    local vision stack and flag `localFallback=true` (ok=true, error carries the
//    reason). That keeps `<listen>`-style features usable with no cheap VLM.
//  * Optional local hints: includeElements appends UIA element/OCR text whose
//    screen bounds intersect the region; includeMotion appends the Chinese
//    one-liner from VisionEngine::watch(0.4s, 20fps). These cost local time, so
//    they are opt-in.
//  * askMany: up to 8 worker threads, results keep the input order. Captures are
//    serialised (cheap, tens of ms); the model HTTP calls overlap.
//
// No cached ModelClient / state beyond lastError_ (guarded by a static mutex
// because the class has no Impl struct and askMany runs in parallel threads).

#include <winsock2.h>
#include <ws2tcpip.h>

#include "paperclip/vision/vlm.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <list>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "json.hpp"
#include "paperclip/agent/context.h"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/net/base64.h"
#include "paperclip/net/http.h"
#include "paperclip/net/model.h"
#include "paperclip/platform/screen.h"
#include "paperclip/vision/engine.h"

namespace pc {
namespace {

const char* kTag = "vlm";

// Token-saving default: one short instruction. The answer should be a single
// word/sentence for a sub-agent observation; no role preamble, no explanation.
const char* kDefaultSystem = "只回答，不要解释。";

// One mutex for the whole process: ScreenCapture objects are not thread safe and
// engine helper calls (perceiveQuick/describe/watch) grab the same capture.
std::mutex& CaptureMutex() {
    static std::mutex m;
    return m;
}

// lastError_ is a plain member (no Impl in the frozen header); askMany calls
// ask() from several threads, so writes are serialised.
std::mutex& ErrorMutex() {
    static std::mutex m;
    return m;
}

// ---------------------------------------------------------------------------
// Model routing / availability
// ---------------------------------------------------------------------------
// Route order (first vision-capable model wins):
//   query.modelTask -> "vision" -> "recon" -> anyVision()
// "recon" exists so a team of sub-agents can point scouting at a different
// (cheaper) VLM than the main vision route; ask() still prefers the per-call
// task if the caller set one.
const ModelConfig* PickVisionModel(const Config& config, const std::string& task,
                                   std::string* whyNot) {
    const ModelConfig* routed = nullptr;
    if (!task.empty() && task != "vision" && task != "recon") routed = config.route(task);
    const ModelConfig* byName = config.route("vision");
    const ModelConfig* recon = config.route("recon");
    const ModelConfig* any = config.anyVision();

    if (routed && routed->vision) return routed;
    if (byName && byName->vision) return byName;
    if (recon && recon->vision) return recon;
    if (any && any->vision) return any;

    if (whyNot) {
        if (routed && !routed->vision) {
            *whyNot = "模型 \"" + routed->name +
                      "\" 不是 vision 类型：Public/config.txt 里这一行要用 `vision` 开头（不能是 "
                      "`text`），视觉模型才能附带截图";
        } else if (byName && !byName->vision) {
            *whyNot = "route vision 指向的模型 \"" + byName->name +
                      "\" 不是 vision 类型：请把该模型配置成 `vision <name> <base_url> "
                      "<api_key> <model>`";
        } else {
            *whyNot =
                "未配置 vision 类型模型：请在 Public/config.txt 增加一行 `vision <name> "
                "<base_url> <api_key> <model>` 并加 `route vision <name>`（可选 `route recon "
                "<name>` 给侦察子 Agent 用；或使用 Public/config.json 的 models/routes）";
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Local fallback description (works with or without a VisionEngine)
// ---------------------------------------------------------------------------
const char* ColorName(uint8_t r, uint8_t g, uint8_t b) {
    const int maxv = std::max({(int)r, (int)g, (int)b});
    const int minv = std::min({(int)r, (int)g, (int)b});
    const int luma = (r * 77 + g * 150 + b * 29) >> 8;
    if (maxv - minv < 28) {
        if (luma < 40) return "黑色";
        if (luma < 110) return "深灰";
        if (luma < 190) return "灰色";
        return "白色";
    }
    if (r >= g && r >= b) {
        if (g > r * 3 / 4) return "黄色/橙色";
        if (b > r / 2) return "紫红色";
        return "红色";
    }
    if (g >= r && g >= b) {
        if (b > g * 2 / 3) return "青色";
        if (r > g * 2 / 3) return "黄色/橙色";
        return "绿色";
    }
    if (r > b / 2) return "紫色";
    return "蓝色";
}

std::string DescribeImageLocally(const Image& img, const RectI& region) {
    if (img.empty()) return std::string();
    char buf[512];
    snprintf(buf, sizeof(buf), "图像 %dx%d（屏幕区域 %d,%d %dx%d）", img.width(), img.height(),
             region.x, region.y, region.w, region.h);
    std::string out = buf;

    // Cheap brightness + dominant-colour estimate (same idea as engine->describe).
    const int cols = 16, rows = 10;
    struct Bucket {
        const char* name = "";
        int count = 0;
    };
    Bucket top[4];
    double lumaSum = 0;
    int samples = 0;
    for (int ry = 0; ry < rows; ry++) {
        const int y = std::min(img.height() - 1, (ry * img.height() + img.height() / 20) / rows);
        for (int rx = 0; rx < cols; rx++) {
            const int x = std::min(img.width() - 1, (rx * img.width() + img.width() / 32) / cols);
            const uint32_t argb = img.pixel(x, y);
            const uint8_t r = (uint8_t)((argb >> 16) & 0xFF);
            const uint8_t g = (uint8_t)((argb >> 8) & 0xFF);
            const uint8_t b = (uint8_t)(argb & 0xFF);
            lumaSum += r * 0.299 + g * 0.587 + b * 0.114;
            const char* name = ColorName(r, g, b);
            int slot = -1;
            for (int i = 0; i < 4; i++) {
                if (top[i].count == 0) {
                    slot = i;
                    break;
                }
                if (top[i].name == name) {
                    slot = i;
                    break;
                }
            }
            if (slot < 0) slot = 3;
            if (top[slot].count == 0) top[slot].name = name;
            top[slot].count++;
            samples++;
        }
    }
    buf[0] = '\0';
    if (samples > 0) {
        snprintf(buf, sizeof(buf), "，平均亮度 %d%%", (int)(100.0 * lumaSum / (255.0 * samples)));
        out += buf;
        std::string colors;
        for (int i = 0; i < 4; i++) {
            if (top[i].count == 0) continue;
            char part[96];
            snprintf(part, sizeof(part), "%s%s %d%%", colors.empty() ? "，主色 " : "/",
                     top[i].name ? top[i].name : "?",
                     (int)(100.0 * (double)top[i].count / (double)samples));
            colors += part;
        }
        out += colors;
    }
    if (img.lumaStdDev(RectI(0, 0, img.width(), img.height())) < 6.0)
        out += "，画面基本是纯色（可能是空窗口/加载中）";
    return out;
}

std::string DescribeRegionLocal(VisionEngine* engine, const RectI& region, bool includeMotion) {
    if (engine && engine->ready()) {
        VisualDescription d = engine->describe(region, includeMotion);
        if (d.ok && !d.text.empty()) return d.text;
    }
    return std::string();
}

// ---------------------------------------------------------------------------
// Capture (engine first, GDI fallback) - caller must hold CaptureMutex()
// ---------------------------------------------------------------------------
// Turn a window-capture status into a fail-closed, human-readable reason. The
// "未截取桌面" / "未发送视觉数据" wording is load-bearing: tests and the agent
// both rely on it to prove no unscoped desktop pixels were used or uploaded.
std::string WindowCaptureErrorMessage(const platform::WindowCaptureResult& capture) {
    const char* reason = "";
    switch (capture.status) {
        case platform::WindowCaptureStatus::InvalidRequest:
            reason = "窗口参数无效";
            break;
        case platform::WindowCaptureStatus::WindowUnavailable:
            reason = "窗口不可见、已最小化、无响应或进程不匹配";
            break;
        case platform::WindowCaptureStatus::InvalidBounds:
            reason = "窗口尺寸无效或过大";
            break;
        case platform::WindowCaptureStatus::WindowChanged:
            reason = "截图期间窗口已移动、关闭或身份变化";
            break;
        case platform::WindowCaptureStatus::PrintFailed:
            reason = "PrintWindow 绘制失败或绘制区域不足一半";
            break;
        case platform::WindowCaptureStatus::BlankImage:
            reason = "PrintWindow 只返回空白/纯白画面（可能是 GPU 合成窗口），画面不可用";
            break;
        case platform::WindowCaptureStatus::AllocationFailed:
            reason = "窗口截图像素分配失败";
            break;
        case platform::WindowCaptureStatus::Ok:
            break;
    }
    std::string message = std::string("指定窗口无法截图：") + reason +
                          "；未截取桌面，未发送视觉数据。";
    if (!capture.detail.empty()) message += " [" + capture.detail + "]";
    return message;
}

bool CaptureLocked(VisionEngine* engine, const VlmQuery& query, Image& out, RectI& capturedRegion,
                   std::string& err, WindowEvidence* evidence = nullptr) {
    if (evidence) *evidence = {};
    const RectI& requested = query.region;
    out = Image();
    capturedRegion = {};
    if (query.windowHandle || query.windowPid) {
        const double captureStarted = nowMs();
        platform::WindowCaptureResult capture =
            platform::captureWindowGdiEx(query.windowHandle, query.windowPid);
        if (capture.status != platform::WindowCaptureStatus::Ok || capture.image.empty()) {
            err = WindowCaptureErrorMessage(capture);
            return false;
        }
        const RectI windowBounds = capture.bounds;
        out = std::move(capture.image);
        capturedRegion = windowBounds;
        if (!requested.empty()) {
            const RectI clipped = windowBounds.intersect(requested);
            if (clipped.empty() || !(clipped == requested)) {
                out = Image();
                capturedRegion = {};
                err = "指定窗口截图区域超出窗口范围；未截取桌面，未发送视觉数据。";
                return false;
            }
            out = out.crop(RectI(clipped.x - windowBounds.x, clipped.y - windowBounds.y, clipped.w,
                                 clipped.h));
            capturedRegion = clipped;
            if (out.empty()) {
                capturedRegion = {};
                err = "指定窗口截图区域裁剪失败；未截取桌面，未发送视觉数据。";
                return false;
            }
        }
        if (evidence) {
            uint64_t fingerprint = 14695981039346656037ull;
            const size_t rowBytes = static_cast<size_t>(out.width()) * out.channels();
            for (int y = 0; y < out.height(); ++y) {
                const uint8_t* row = out.row(y);
                for (size_t x = 0; x < rowBytes; ++x)
                    fingerprint = (fingerprint ^ row[x]) * 1099511628211ull;
            }
            *evidence = {query.windowHandle, query.windowPid, windowBounds, capturedRegion,
                         fingerprint, captureStarted};
        }
        return true;
    }
    capturedRegion = requested;
    if (engine && engine->ready()) {
        Frame frame;
        bool got = false;
        if (requested.empty()) {
            got = engine->capture().grab(frame, 0);
        } else {
            got = engine->capture().grabRegion(frame, requested, 0);
        }
        if (got && !frame.image.empty()) {
            out = frame.image;
            if (requested.empty())
                capturedRegion = RectI(frame.screenOrigin.x, frame.screenOrigin.y,
                                       frame.image.width(), frame.image.height());
            else
                capturedRegion = requested;
        }
    }
    if (out.empty()) {
        RectI r = requested.empty() ? platform::virtualDesktopBounds() : requested;
        out = platform::captureGdi(r);
        capturedRegion = r;
        if (out.empty()) {
            char buf[160];
            snprintf(buf, sizeof(buf), "截图失败（region %d,%d %dx%d；引擎=%s）", r.x, r.y, r.w,
                     r.h, engine ? (engine->ready() ? "ready" : "not-ready") : "null");
            err = buf;
            return false;
        }
    }
    return true;
}

// Optional UIA/OCR hints inside the region (also under CaptureMutex()).
std::string ElementHintsLocked(VisionEngine* engine, const RectI& region) {
    if (!engine || !engine->ready()) return std::string();
    Snapshot snap = engine->perceiveQuick();
    if (snap.elements.empty()) {
        Snapshot last = engine->lastSnapshot();
        if (!last.elements.empty()) snap = std::move(last);
    }
    std::string out;
    int added = 0;
    for (const auto& e : snap.elements) {
        if (added >= 30) break;
        if (e.screenBounds.empty()) continue;
        if (!region.empty() && e.screenBounds.intersect(region).empty()) continue;
        if (e.text.empty() && e.value.empty() && e.role == Role::Unknown) continue;
        char line[320];
        snprintf(line, sizeof(line), "- %s \"%s\"%s @(%d,%d %dx%d)%s\n", roleName(e.role),
                 e.text.empty() ? (e.value.empty() ? "?" : e.value.c_str()) : e.text.c_str(),
                 e.value.empty() || e.value == e.text ? "" : (" = \"" + e.value + "\"").c_str(),
                 e.screenBounds.x, e.screenBounds.y, e.screenBounds.w, e.screenBounds.h,
                 e.enabled ? "" : " [disabled]");
        out += line;
        added++;
    }
    // OCR lines from the last full snapshot (screen coords = bounds + origin).
    Snapshot last = engine->lastSnapshot();
    int ocrAdded = 0;
    for (const auto& line : last.ocrLines) {
        if (ocrAdded >= 15) break;
        RectI scr(line.bounds.x + last.screenOrigin.x, line.bounds.y + last.screenOrigin.y,
                  line.bounds.w, line.bounds.h);
        if (!region.empty() && scr.intersect(region).empty()) continue;
        out += "- 文字: \"" + line.text + "\"\n";
        ocrAdded++;
    }
    if (out.empty()) return std::string();
    return "[区域内的本地感知元素/文字]\n" + out;
}

std::string MotionHintLocked(VisionEngine* engine, const RectI& region) {
    if (!engine || !engine->ready()) return std::string();
    WatchResult w = engine->watch(0.4, 20.0, region);
    if (!w.ok || w.summary.empty()) return std::string();
    return "[0.4 秒动态观察] " + w.summary;
}

// ---------------------------------------------------------------------------
// Small local models (CPU, ~1-3 tok/s) spit out filler and sometimes echo the
// prompt; trim it so sub-agents get a short actionable answer. Keeping this in
// the VLM layer means callers do not have to post-process every reply.
// ---------------------------------------------------------------------------
size_t Utf8CharCount(const std::string& s) {
    size_t n = 0;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = (unsigned char)s[i];
        i += (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
        n++;
    }
    return n;
}

std::string Utf8TruncateChars(const std::string& s, size_t maxChars) {
    size_t chars = 0;
    size_t i = 0;
    while (i < s.size() && chars < maxChars) {
        const unsigned char c = (unsigned char)s[i];
        i += (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
        chars++;
    }
    if (i >= s.size()) return s;
    return s.substr(0, i);
}

// Remove a leading punctuation run (ASCII + the common full-width marks).
void TrimLeadingPunctuation(std::string& s) {
    static const char* kMarks[] = {"，", "：", "。", "、", "；", "！", "？", "—", "…"};
    for (;;) {
        size_t before = s.size();
        s = trim(s);
        while (!s.empty()) {
            const char c = s[0];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',' || c == ':' ||
                c == ';' || c == '.' || c == '!' || c == '?' || c == '-' || c == '"' ||
                c == '\'') {
                s.erase(0, 1);
                continue;
            }
            break;
        }
        bool removedMark = false;
        for (const char* mark : kMarks) {
            const size_t len = strlen(mark);
            if (s.size() >= len && s.compare(0, len, mark) == 0) {
                s.erase(0, len);
                removedMark = true;
                break;
            }
        }
        if (!removedMark && s.size() == before) break;
    }
}

// Strip model filler ("根据图片…", repeated prompt, markdown fences) and cap the
// answer length. 300 characters is plenty for a sub-agent observation and keeps
// the parent planner context small.
std::string CleanModelAnswer(const std::string& raw, const std::string& prompt) {
    if (raw.empty()) return raw;
    std::string s = trim(raw);

    // markdown code fences: ```text ... ```
    if (s.rfind("```", 0) == 0) {
        const size_t nl = s.find('\n');
        if (nl != std::string::npos) s = trim(s.substr(nl + 1));
        const size_t end = s.rfind("```");
        if (end != std::string::npos) s = trim(s.substr(0, end));
    }

    static const char* kPrefixes[] = {
        "根据图片内容，", "根据图片，", "根据图片", "根据这张图片，", "根据您提供的图片，",
        "根据你提供的图片，", "根据提供的图片，", "从图片来看，", "从图中可以看出，", "从图中可以看出",
        "图片中显示，", "图片中", "图片里", "这张图片显示，", "这张图片是", "这张图片", "该图片", "图中的",
        "图中", "答案是", "答案：", "回答是", "回答：", "结果是", "结果：", "答：",
        "Based on the image,", "Based on the image", "In the image,", "In the image",
        "The image shows", "This image shows", "Answer:", "Answer：",
    };
    for (int iter = 0; iter < 4; iter++) {
        std::string t = trim(s);
        bool changed = false;
        for (const char* p : kPrefixes) {
            const size_t len = strlen(p);
            if (t.size() >= len && t.compare(0, len, p) == 0) {
                t = trim(t.substr(len));
                changed = true;
                break;
            }
        }
        if (changed) {
            TrimLeadingPunctuation(t);
            s = t;
        } else if (t.size() == s.size()) {
            break;
        } else {
            s = t;
        }
    }
    // Drop an echoed prompt at the start (local 1-3B models often repeat it).
    const std::string p = trim(prompt);
    if (!p.empty() && s.size() > p.size()) {
        std::string head = s.substr(0, p.size());
        if (head == p) {
            s = trim(s.substr(p.size()));
            TrimLeadingPunctuation(s);
        }
    }
    // Remove wrapping quotes if the whole answer is quoted.
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                          (s.front() == '\'' && s.back() == '\'') ||
                          (s.rfind("“", 0) == 0 && s.size() >= 4 &&
                           s.compare(s.size() - 3, 3, "”") == 0))) {
        if (s.front() == '"' || s.front() == '\'') {
            s = trim(s.substr(1, s.size() - 2));
        } else {
            s = trim(s.substr(3, s.size() - 6));
        }
    }
    // Collapse whitespace/newlines: one line is enough for an observation.
    std::string one;
    one.reserve(s.size());
    bool lastSpace = false;
    for (char c : s) {
        const bool isSpace = (c == ' ' || c == '\t' || c == '\r' || c == '\n');
        if (isSpace) {
            if (!lastSpace && !one.empty()) one.push_back(' ');
            lastSpace = true;
        } else {
            one.push_back(c);
            lastSpace = false;
        }
    }
    s = trim(one);
    // Cap at 300 characters (UTF-8 aware) and keep the ellipsis inside the cap.
    if (Utf8CharCount(s) > 300) s = Utf8TruncateChars(s, 299) + "…";
    return s;
}

// ---------------------------------------------------------------------------
// PNG + base64 upload payload
// ---------------------------------------------------------------------------
bool EncodePngBase64(const Image& img, int maxWidth, std::string& outBase64, int& outW, int& outH,
                     std::string& err) {
    if (img.empty()) {
        err = "empty image";
        return false;
    }
    Image scaled = img;
    if (maxWidth > 0 && scaled.width() > maxWidth) {
        scaled = scaled.scaledToWidth(maxWidth);
        if (scaled.empty()) {
            err = "downscale failed";
            return false;
        }
    }
    // Upload as RGB24: no alpha is needed by vision models, and PNG with 3
    // channels is ~25% smaller/faster than RGBA. encodePng writes the stored
    // channel order as-is, so BGRA must be converted (otherwise red/blue swap).
    Image rgb = scaled.format() == PixelFormat::RGB24 ? scaled : scaled.convert(PixelFormat::RGB24);
    if (rgb.empty()) {
        err = "RGB24 conversion failed";
        return false;
    }
    std::vector<uint8_t> png = rgb.encodePng();
    if (png.empty()) {
        err = "PNG encoding failed";
        return false;
    }
    outBase64 = base64Encode(png);
    outW = rgb.width();
    outH = rgb.height();
    if (outBase64.empty()) {
        err = "base64 encoding failed";
        return false;
    }
    return true;
}

// ===========================================================================
// Token-saving layer (2026-11): local-first OCR/grounding, client LRU cache,
// llama-server prompt cache, upload width cap, auto max_tokens, cost budget.
// See docs/VISION_GUIDE.md "省 token 策略".
// ===========================================================================

std::mutex& CostMutex() {
    static std::mutex m;
    return m;
}

// ---- tiny SHA-256: LRU key = sha256(image bytes + system + prompt + model) --
struct Sha256 {
    uint32_t h[8];
    uint64_t total = 0;
    uint8_t buf[64];
    size_t bufLen = 0;
    Sha256() {
        static const uint32_t init[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                         0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
        memcpy(h, init, sizeof(h));
    }
    static uint32_t Ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    void Block(const uint8_t* p) {
        static const uint32_t k[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
            0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
            0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
            0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
            0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
            0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
            0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
            0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
            0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
                   ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
        for (int i = 16; i < 64; i++) {
            const uint32_t s0 = Ror(w[i - 15], 7) ^ Ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = Ror(w[i - 2], 17) ^ Ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            const uint32_t S1 = Ror(e, 6) ^ Ror(e, 11) ^ Ror(e, 25);
            const uint32_t ch = (e & f) ^ (~e & g);
            const uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            const uint32_t S0 = Ror(a, 2) ^ Ror(a, 13) ^ Ror(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    void Update(const void* data, size_t n) {
        const uint8_t* p = (const uint8_t*)data;
        total += n;
        while (n > 0) {
            const size_t take = std::min(n, sizeof(buf) - bufLen);
            memcpy(buf + bufLen, p, take);
            bufLen += take;
            p += take;
            n -= take;
            if (bufLen == sizeof(buf)) {
                Block(buf);
                bufLen = 0;
            }
        }
    }
    std::string Hex() {
        const uint64_t bits = total * 8;
        const uint8_t pad = 0x80;
        Update(&pad, 1);
        const uint8_t zero = 0;
        while (bufLen != 56) Update(&zero, 1);
        uint8_t len[8];
        for (int i = 0; i < 8; i++) len[i] = (uint8_t)((bits >> (56 - 8 * i)) & 0xFF);
        Update(len, 8);
        static const char* hexd = "0123456789abcdef";
        std::string out;
        out.reserve(64);
        for (int i = 0; i < 8; i++)
            for (int j = 3; j >= 0; j--) {
                const uint8_t byte = (uint8_t)((h[i] >> (8 * j)) & 0xFF);
                out.push_back(hexd[byte >> 4]);
                out.push_back(hexd[byte & 0x0F]);
            }
        return out;
    }
};

std::string Sha256Hex(const std::string& data) {
    Sha256 s;
    s.Update(data.data(), data.size());
    return s.Hex();
}

// ---- client LRU cache (key: image + question + model; TTL 60s, cap 64) -----
struct CachedAnswer {
    VlmAnswer answer;
    double createdMs = 0;
};
using CachePair = std::pair<std::string, CachedAnswer>;
using CacheIter = std::list<CachePair>::iterator;
constexpr size_t kCacheCapacity = 64;
constexpr double kCacheTtlMs = 60000.0;

std::mutex& CacheMutex() {
    static std::mutex m;
    return m;
}
std::list<CachePair>& CacheList() {
    static std::list<CachePair> l;
    return l;
}
std::unordered_map<std::string, CacheIter>& CacheIndex() {
    static std::unordered_map<std::string, CacheIter> m;
    return m;
}
int& CacheHitCount() {
    static int v = 0;
    return v;
}
int& CacheMissCount() {
    static int v = 0;
    return v;
}

bool CacheLookup(const std::string& key, VlmAnswer& out) {
    std::lock_guard<std::mutex> lock(CacheMutex());
    auto& idx = CacheIndex();
    auto it = idx.find(key);
    if (it == idx.end()) {
        CacheMissCount()++;
        return false;
    }
    auto listIt = it->second;
    if (nowMs() - listIt->second.createdMs > kCacheTtlMs) {
        CacheList().erase(listIt);
        idx.erase(it);
        CacheMissCount()++;
        return false;
    }
    CacheList().splice(CacheList().begin(), CacheList(), listIt);
    out = listIt->second.answer;
    CacheHitCount()++;
    return true;
}

void CacheStore(const std::string& key, const VlmAnswer& answer) {
    std::lock_guard<std::mutex> lock(CacheMutex());
    auto& idx = CacheIndex();
    auto& list = CacheList();
    auto it = idx.find(key);
    if (it != idx.end()) {
        list.erase(it->second);
        idx.erase(it);
    }
    list.push_front(CachePair(key, CachedAnswer{answer, nowMs()}));
    idx[key] = list.begin();
    while (list.size() > kCacheCapacity) {
        auto last = list.end();
        --last;
        idx.erase(last->first);
        list.erase(last);
    }
}

VlmCacheStats CacheSnapshot() {
    std::lock_guard<std::mutex> lock(CacheMutex());
    VlmCacheStats s;
    s.hits = CacheHitCount();
    s.misses = CacheMissCount();
    s.size = (int)CacheList().size();
    s.capacity = (int)kCacheCapacity;
    return s;
}

void CacheClear() {
    std::lock_guard<std::mutex> lock(CacheMutex());
    CacheList().clear();
    CacheIndex().clear();
    CacheHitCount() = 0;
    CacheMissCount() = 0;
}

// ---- question classification (local-first + auto max_tokens) ---------------
std::string LowerAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        const unsigned char u = (unsigned char)c;
        if (u < 0x80) c = (char)std::tolower(u);
    }
    return out;
}

bool ContainsAny(const std::string& haystack, std::initializer_list<const char*> needles) {
    for (const char* n : needles) {
        if (n && *n && haystack.find(n) != std::string::npos) return true;
    }
    return false;
}

bool IsTextQuestion(const std::string& promptLower) {
    return ContainsAny(promptLower, {"文字", "读", "写的是", "内容", "验证码", "按钮", "标题",
                                     "数字", "编号", "金额", "订单号", "字母", "字符", "号码",
                                     "text", "read", "captcha", "button", "number", "label"});
}

bool IsExistenceQuestion(const std::string& promptLower) {
    return ContainsAny(promptLower, {"有没有", "是否", "在不在", "出现", "存在"});
}

bool IsShortAnswerQuestion(const std::string& promptLower) {
    if (IsTextQuestion(promptLower)) return true;
    return ContainsAny(promptLower, {"颜色", "主色", "形状", "方向", "左", "右", "上", "下",
                                     "几个", "多少", "数量", "百分比", "百分之", "是否", "有没有"});
}

// Extract a target from 「...」『...』“...” or "...".
bool ExtractQuotedTarget(const std::string& prompt, std::string& out) {
    struct Pair {
        const char* open;
        const char* close;
    };
    static const Pair pairs[] = {{"「", "」"}, {"『", "』"}, {"“", "”"}};
    for (const Pair& p : pairs) {
        const size_t a = prompt.find(p.open);
        if (a == std::string::npos) continue;
        const size_t b = prompt.find(p.close, a + strlen(p.open));
        if (b == std::string::npos || b <= a) continue;
        out = prompt.substr(a + strlen(p.open), b - a - strlen(p.open));
        out = trim(out);
        if (!out.empty()) return true;
    }
    const size_t q1 = prompt.find('"');
    if (q1 != std::string::npos) {
        const size_t q2 = prompt.find('"', q1 + 1);
        if (q2 != std::string::npos && q2 > q1 + 1) {
            out = trim(prompt.substr(q1 + 1, q2 - q1 - 1));
            if (!out.empty()) return true;
        }
    }
    return false;
}

bool IsLoopbackUrl(const std::string& url) {
    const std::string lower = LowerAscii(url);
    return lower.find("127.0.0.1") != std::string::npos ||
           lower.find("localhost") != std::string::npos ||
           lower.find("[::1]") != std::string::npos;
}

// Local-only answer: Windows OCR for text/number questions, UIA/OCR grounding for
// existence questions. Never sends a network request.
VlmAnswer TryLocalAnswer(VisionEngine* engine, const Image& image, const RectI& region,
                         const VlmQuery& query, std::string& whyNot) {
    VlmAnswer answer;
    answer.region = region;
    const double t0 = nowMs();
    if (!query.localFirst) {
        whyNot = "localFirst=false";
        return answer;
    }
    if (query.includeElements || query.includeMotion) {
        whyNot = "caller requested element/motion hints; local shortcut skipped";
        return answer;
    }
    const std::string promptLower = LowerAscii(query.prompt);
    const bool textQ = IsTextQuestion(promptLower);
    std::string target;
    const bool existsQ = IsExistenceQuestion(promptLower) && ExtractQuotedTarget(query.prompt, target);
    if (!textQ && !existsQ) {
        whyNot = "not a text/number or quoted-existence question";
        return answer;
    }

    std::vector<std::string> lines;
    std::string method = "local_ocr";
    if (engine && engine->ready() && engine->ocr().ready() &&
        engine->ocr().backendName() != "none") {
        OcrOptions opt;
        opt.maxWidth = 1600;
        opt.wordBoxes = true;
        opt.upscaleSmall = true;
        std::vector<OcrLine> ocrLines = engine->ocr().recognize(image, opt);
        for (const auto& l : ocrLines) {
            const std::string t = trim(l.text);
            if (!t.empty()) lines.push_back(t);
        }
    }

    std::string text;
    for (const std::string& l : lines) {
        if (!text.empty()) text += " ";
        text += l;
        if (Utf8CharCount(text) > 200) break;
    }
    text = trim(text);

    if (existsQ) {
        std::string hit;
        for (const std::string& l : lines) {
            if (LowerAscii(l).find(LowerAscii(target)) != std::string::npos) {
                hit = l;
                break;
            }
        }
        if (!hit.empty()) {
            answer.ok = true;
            answer.text = "有：" + trim(hit);
            answer.method = method;
            answer.savedPromptTokens = 0;  // estimated by caller from last VLM prompt
            answer.latencyMs = nowMs() - t0;
            return answer;
        }
        if (lines.size() >= 3) {
            answer.ok = true;
            answer.text = "没有看到『" + target + "』";
            answer.method = method;
            answer.latencyMs = nowMs() - t0;
            return answer;
        }
        whyNot = "OCR 覆盖不足，无法判断存在性";
        return answer;
    }

    // text/number question
    if (text.empty()) {
        whyNot = "OCR 未识别到文字";
        return answer;
    }
    if (Utf8CharCount(text) > 200) text = Utf8TruncateChars(text, 200);
    if (ContainsAny(promptLower, {"验证码", "captcha"})) {
        // Prefer the 3-8 char alphanumeric token (captcha answers are short).
        std::string best, run;
        for (char c : text) {
            if (isalnum((unsigned char)c)) {
                run.push_back(c);
            } else {
                if (run.size() >= 3 && run.size() <= 8 &&
                    (best.empty() || run.size() > best.size()))
                    best = run;
                run.clear();
            }
        }
        if (run.size() >= 3 && run.size() <= 8 && (best.empty() || run.size() > best.size()))
            best = run;
        if (!best.empty()) text = best;
    }
    answer.ok = true;
    answer.text = text;
    answer.method = method;
    answer.latencyMs = nowMs() - t0;
    return answer;
}

// ---- raw vision chat request: cache_prompt + temperature + usage parsing ---
struct RawChatResult {
    bool ok = false;
    std::string text;
    std::string error;
    std::string rawJson;
    std::string finishReason;
    int promptTokens = 0;
    int completionTokens = 0;
    int cachedPromptTokens = 0;
    double latencyMs = 0;
    long status = 0;
    bool transport = false;  // network-level failure (retry/fallback-worthy)
};

int JsonInt(const nlohmann::json& j, const char* key, int fallback) {
    if (!j.is_object() || !j.contains(key)) return fallback;
    const auto& v = j[key];
    if (v.is_number_integer()) return (int)v.get<long long>();
    if (v.is_number_unsigned()) return (int)v.get<unsigned long long>();
    if (v.is_number_float()) return (int)v.get<double>();
    return fallback;
}

// Forward declarations (definitions follow below, after PostVisionChat).
bool IsGlmEndpoint(const std::string& baseUrl);
bool IsOpenRouterEndpoint(const std::string& baseUrl);
std::string CollapseSnippet(const std::string& raw, size_t maxLen);
std::string ClassifyHttpError(long status, const std::string& body, const std::string& endpoint);
std::string ClassifyTransportError(const std::string& rawError, const std::string& endpoint);
RawChatResult PostVisionChat(const ModelConfig& model, const std::string& system,
                             const std::string& userText, const std::string& pngBase64,
                             int maxTokens, double temperature, bool cachePrompt) {
    RawChatResult r;
    using nlohmann::json;
    json body;
    body["model"] = model.model.empty() ? model.name : model.model;
    body["max_tokens"] = maxTokens;
    body["temperature"] = temperature;
    body["stream"] = false;
    // llama-server prompt cache: reuse the image+system prefix across questions.
    // Only send it to loopback servers; strict cloud APIs may reject unknown keys.
    const bool loopback = IsLoopbackUrl(model.baseUrl);
    if (cachePrompt && loopback) body["cache_prompt"] = true;
    json content = json::array();
    // Image first: the image tokens then form a stable prefix, so llama-server's
    // prompt cache can be reused across different questions about the same crop.
    // Keep the image before text for stable llama-server prompt prefix reuse.
    const std::string modelLower = LowerAscii(model.model);
    // Zhipu's current chat-completions endpoint accepts raw base64 in
    // image_url.url; account /models may not enumerate every enabled VLM.
    // Other OpenAI-compatible providers commonly require a data URL.
    const bool glmRawBase64 = IsGlmEndpoint(model.baseUrl);
    const std::string imageUrl = glmRawBase64 ? pngBase64
                                               : ("data:image/png;base64," + pngBase64);
    content.push_back({{"type", "image_url"}, {"image_url", {{"url", imageUrl}}}});
    content.push_back({{"type", "text"}, {"text", userText}});
    json messages = json::array();
    messages.push_back({{"role", "system"}, {"content", system}});
    messages.push_back({{"role", "user"}, {"content", content}});
    body["messages"] = messages;

    std::string url = model.baseUrl;
    if (url.empty()) {
        r.error = "vision model base_url is empty";
        return r;
    }
    if (!endsWith(url, "/chat/completions")) {
        if (url.back() == '/') url.pop_back();
        url += "/chat/completions";
    }
    std::vector<std::string> headers = {"Content-Type: application/json"};
    if (!model.apiKey.empty()) headers.push_back("Authorization: Bearer " + model.apiKey);
    if (IsOpenRouterEndpoint(model.baseUrl)) {
        // OpenRouter recommends attribution headers (optional but harmless).
        headers.push_back("HTTP-Referer: https://paperclip.local");
        headers.push_back("X-Title: Paperclip");
    }
    const int timeoutSec = model.timeoutSec > 0 ? model.timeoutSec : 120;
    const std::string bodyText = body.dump(-1, ' ', false, json::error_handler_t::replace);

    const double t0 = nowMs();
    HttpResponse resp = Http::postJson(url, bodyText, headers, timeoutSec);
    r.latencyMs = nowMs() - t0;
    if (!resp.error.empty()) {
        r.transport = true;
        r.error = ClassifyTransportError(resp.error, model.baseUrl);
        r.rawJson = CollapseSnippet(resp.error, 200);
        return r;
    }
    if (resp.status < 200 || resp.status >= 300) {
        r.status = resp.status;
        r.error = ClassifyHttpError(resp.status, resp.body, model.baseUrl);
        r.rawJson = CollapseSnippet(resp.body, 600);
        return r;
    }
    json j = json::parse(resp.body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        r.error = "视觉 API 返回内容不是 JSON（provider 不兼容？）：" +
                  CollapseSnippet(resp.body, 200) + "；endpoint=" + model.baseUrl;
        r.rawJson = resp.body.substr(0, 600);
        return r;
    }
    if (j.contains("error")) {
        const auto& e = j["error"];
        const std::string msg = e.is_object() ? e.value("message", e.dump()) : e.dump();
        r.error = "视觉 API 返回错误: " + CollapseSnippet(msg, 240) +
                  "；请检查 设置→API 的 Key/模型名（endpoint=" + model.baseUrl + "）";
        r.rawJson = CollapseSnippet(resp.body, 600);
        return r;
    }
    if (!j.contains("choices") || !j["choices"].is_array() || j["choices"].empty()) {
        r.error = "视觉 API 响应缺少 choices（provider 不兼容或模型无视觉能力）：" +
                  CollapseSnippet(resp.body, 200) + "；endpoint=" + model.baseUrl;
        r.rawJson = resp.body.substr(0, 600);
        return r;
    }
    const auto& choice = j["choices"][0];
    r.finishReason = choice.value("finish_reason", "");
    if (choice.contains("message") && choice["message"].contains("content")) {
        const auto& c = choice["message"]["content"];
        if (c.is_string()) {
            r.text = c.get<std::string>();
        } else if (c.is_array()) {
            for (const auto& part : c) {
                if (part.is_object() && part.value("type", "") == "text" && part.contains("text"))
                    r.text += part["text"].get<std::string>();
            }
        }
    }
    if (j.contains("usage") && j["usage"].is_object()) {
        const auto& u = j["usage"];
        r.promptTokens = JsonInt(u, "prompt_tokens", 0);
        r.completionTokens = JsonInt(u, "completion_tokens", 0);
        // llama.cpp reports tokens served from the prompt cache in a few shapes.
        r.cachedPromptTokens = JsonInt(u, "cached_tokens", 0);
        if (u.contains("prompt_tokens_details") && u["prompt_tokens_details"].is_object())
            r.cachedPromptTokens =
                std::max(r.cachedPromptTokens,
                         JsonInt(u["prompt_tokens_details"], "cached_tokens", 0));
    }
    if (j.contains("tokens_cached"))
        r.cachedPromptTokens = std::max(r.cachedPromptTokens, JsonInt(j, "tokens_cached", 0));
    if (j.contains("timings") && j["timings"].is_object())
        r.cachedPromptTokens =
            std::max(r.cachedPromptTokens, JsonInt(j["timings"], "prompt_cached", 0));
    r.ok = true;
    return r;
}

// ---------------------------------------------------------------------------
// Cloud vision providers (Beta 0.0.9): endpoint quirks, actionable errors and a
// fast reachability probe so a dead local server never blocks a task.
// ---------------------------------------------------------------------------
bool IsGlmEndpoint(const std::string& baseUrl) {
    const std::string lower = LowerAscii(baseUrl);
    return lower.find("bigmodel.cn") != std::string::npos ||
           lower.find("zhipu") != std::string::npos ||
           lower.find("/paas/v4") != std::string::npos;
}

bool IsOpenRouterEndpoint(const std::string& baseUrl) {
    return LowerAscii(baseUrl).find("openrouter") != std::string::npos;
}

std::string CollapseSnippet(const std::string& raw, size_t maxLen) {
    std::string out;
    out.reserve(raw.size());
    bool lastSpace = false;
    for (char c : raw) {
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (c == ' ') {
            if (!lastSpace && !out.empty()) out.push_back(' ');
            lastSpace = true;
        } else {
            out.push_back(c);
            lastSpace = false;
        }
    }
    out = trim(out);
    if (out.size() > maxLen) out = out.substr(0, maxLen) + "…";
    return out;
}

// A chat-only model cannot see the screen. Some OpenAI-compatible gateways accept
// the image anyway and answer from the prompt alone, which produces confident and
// completely fabricated descriptions ("窗口标题是：Claude。有弹窗…") that the agent
// then acts on. Observed live with deepseek-v4-pro behind api.ginka.cloud.
bool LooksTextOnlyModelName(const std::string& rawName) {
    const std::string name = LowerAscii(rawName);
    if (name.empty()) return false;
    static const char* kVisionMarkers[] = {"vl",      "vision",  "-v-",    "4.5v",   "4.6v",
                                           "4v",      "gpt-4o",  "gpt-4.1", "o3",    "o4",
                                           "claude",  "gemini",  "llava",  "pixtral", "internvl",
                                           "qvq",     "glm-4.1v", "glm-4v"};
    for (const char* marker : kVisionMarkers)
        if (name.find(marker) != std::string::npos) return false;
    static const char* kTextFamilies[] = {"deepseek-chat", "deepseek-reasoner", "deepseek-v3",
                                          "deepseek-v4",  "glm-4.5",           "glm-4.6",
                                          "glm-4.7",      "glm-5",             "qwen-max",
                                          "qwen-plus",    "qwen-turbo",        "moonshot-v1",
                                          "kimi-k2",      "gpt-3.5",           "text-davinci"};
    for (const char* family : kTextFamilies)
        if (name.find(family) != std::string::npos) return true;
    return false;
}

// Turn an HTTP status + body into an actionable Chinese error (user-facing).
std::string ClassifyHttpError(long status, const std::string& body, const std::string& endpoint) {
    const std::string detail = CollapseSnippet(body, 240);
    std::string hint;
    if (status == 401 || status == 403) {
        hint = "视觉 API 鉴权失败（Key 无效或没有视觉权限）：请在 设置→API 检查/更换视觉 API Key；"
               "不想用云端时可在 设置→模型 打开本地视觉模型（可选下载）";
    } else if (status == 429) {
        hint = "视觉 API 限流/额度用尽：稍后重试，或切换到免费档（GLM-4.6V-Flash / Gemini），"
               "或使用本地视觉模型（设置→模型）；可在 设置→API 检查 Key/额度并切换 provider";
    } else if (status == 404) {
        hint = "视觉 API 路径或模型不存在：检查 base_url 是否以 /v1（或 provider 规定路径）结尾、"
               "model 名称是否正确（设置→API）";
    } else if (status == 400 || status == 422) {
        hint = "bad_request：视觉请求被服务端拒绝（HTTP " + std::to_string(status) + "）。"
               "常见原因：① 该 model 不是视觉模型或账户未开通；② provider 图片编码格式不符（智谱 GLM-4.6V 用原始 Base64，其他 OpenAI 兼容 API 通常用 data URL）；③ 把视觉模型当聊天模型用"
               "（设置→分级路由：chat 要用文本模型，vision 才指向视觉模型）；④ 图片格式/大小超限。"
               "请检查 设置→API 的 model 名称与用途";
    } else if (status == 413 || status == 415) {
        hint = "bad_request：图片太大/格式不支持（HTTP " + std::to_string(status) + "）："
               "已默认缩到宽 640（option vision.max_width），图片用 PNG；仍失败请换小区域";
    } else if (status >= 500) {
        hint = "视觉服务暂时不可用（HTTP " + std::to_string(status) + "）：稍后重试或切换 provider；可在 设置→API 检查端点/Key";
    } else {
        hint = "视觉 API 返回 HTTP " + std::to_string(status) + "：请检查 设置→API 配置";
    }
    std::string msg = hint + "；endpoint=" + endpoint;
    if (!detail.empty()) msg += "；响应: " + detail;
    return msg;
}

std::string ClassifyTransportError(const std::string& rawError, const std::string& endpoint) {
    const std::string lower = LowerAscii(rawError);
    std::string hint;
    if (lower.find("timeout") != std::string::npos || lower.find("timed out") != std::string::npos) {
        hint = "视觉 API 超时（网络慢或服务未就绪）";
    } else if (lower.find("resolve") != std::string::npos ||
               lower.find("host") != std::string::npos ||
               lower.find("dns") != std::string::npos) {
        hint = "视觉 API 域名解析失败（网络/DNS 问题）";
    } else if (lower.find("connect") != std::string::npos ||
               lower.find("refused") != std::string::npos) {
        hint = "视觉 API 无法连接（服务未启动/端口不对/网络被拒）";
    } else if (lower.find("ssl") != std::string::npos ||
               lower.find("certificate") != std::string::npos) {
        hint = "视觉 API TLS/证书错误（代理或防火墙可能拦截）";
    } else {
        hint = "视觉 API 网络错误";
    }
    std::string msg = hint + "：端点和 Key 可在 设置→API 检查；本地模型需先启动 llama-server";
    msg += "；endpoint=" + endpoint;
    if (!rawError.empty()) msg += "；" + CollapseSnippet(rawError, 160);
    return msg;
}

// ---- fast TCP reachability probe (cached ~5s, ~300ms timeout) --------------
bool ParseEndpointHostPort(const std::string& baseUrl, std::string& host, std::string& port) {
    std::string rest = baseUrl;
    bool https = false;
    const size_t scheme = rest.find("://");
    if (scheme != std::string::npos) {
        https = LowerAscii(rest.substr(0, scheme)) == "https";
        rest = rest.substr(scheme + 3);
    }
    const size_t slash = rest.find('/');
    if (slash != std::string::npos) rest = rest.substr(0, slash);
    if (rest.empty()) return false;
    host = rest;
    port = https ? "443" : "80";
    if (rest[0] == '[') {  // IPv6 literal
        const size_t end = rest.find(']');
        if (end == std::string::npos) return false;
        host = rest.substr(1, end - 1);
        if (end + 1 < rest.size() && rest[end + 1] == ':') port = rest.substr(end + 2);
    } else {
        const size_t colon = rest.rfind(':');
        if (colon != std::string::npos) {
            host = rest.substr(0, colon);
            port = rest.substr(colon + 1);
        }
    }
    return !host.empty() && !port.empty();
}

bool TcpQuickConnect(const std::string& baseUrl, int timeoutMs) {
    std::string host, port;
    if (!ParseEndpointHostPort(baseUrl, host, port)) return false;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    bool ok = false;
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result = nullptr;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &result) == 0 && result) {
        for (addrinfo* it = result; it && !ok; it = it->ai_next) {
            const SOCKET s = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
            if (s == INVALID_SOCKET) continue;
            u_long nonBlocking = 1;
            ioctlsocket(s, FIONBIO, &nonBlocking);
            const int rc = connect(s, it->ai_addr, (int)it->ai_addrlen);
            if (rc == 0) {
                ok = true;
            } else if (WSAGetLastError() == WSAEWOULDBLOCK) {
                fd_set writeSet;
                FD_ZERO(&writeSet);
                FD_SET(s, &writeSet);
                timeval tv;
                tv.tv_sec = timeoutMs / 1000;
                tv.tv_usec = (timeoutMs % 1000) * 1000;
                if (select(0, nullptr, &writeSet, nullptr, &tv) > 0) {
                    int soError = 0;
                    int len = sizeof(soError);
                    getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&soError, &len);
                    ok = (soError == 0);
                }
            }
            closesocket(s);
        }
    }
    if (result) freeaddrinfo(result);
    WSACleanup();
    return ok;
}

struct EndpointProbeEntry {
    bool open = false;
    double checkedMs = 0;
};
std::mutex& EndpointProbeMutex() {
    static std::mutex m;
    return m;
}
std::map<std::string, EndpointProbeEntry>& EndpointProbeCache() {
    static std::map<std::string, EndpointProbeEntry> cache;
    return cache;
}

bool EndpointReachableCached(const std::string& baseUrl, int timeoutMs) {
    {
        std::lock_guard<std::mutex> lock(EndpointProbeMutex());
        auto it = EndpointProbeCache().find(baseUrl);
        if (it != EndpointProbeCache().end() && nowMs() - it->second.checkedMs < 5000.0)
            return it->second.open;
    }
    const bool open = TcpQuickConnect(baseUrl, timeoutMs);
    {
        std::lock_guard<std::mutex> lock(EndpointProbeMutex());
        EndpointProbeCache()[baseUrl] = EndpointProbeEntry{open, nowMs()};
    }
    return open;
}

void InvalidateEndpointProbeCache() {
    std::lock_guard<std::mutex> lock(EndpointProbeMutex());
    EndpointProbeCache().clear();
}

// Local fallback answer used when the VLM is unreachable / not configured.
VlmAnswer MakeLocalFallbackAnswer(VisionEngine* engine, const Image& image, const RectI& region,
                                  const VlmQuery& query, const std::string& hints,
                                  const std::string& reason, double tStart) {
    VlmAnswer answer;
    answer.region = region;
    std::string desc;
    if (!query.windowHandle && !query.windowPid) {
        std::lock_guard<std::mutex> lock(CaptureMutex());
        desc = DescribeRegionLocal(engine, region, query.includeMotion);
    }
    if (desc.empty()) desc = DescribeImageLocally(image, region);
    if (desc.empty()) {
        answer.error = reason;
        answer.latencyMs = nowMs() - tStart;
        return answer;
    }
    answer.ok = true;
    answer.localFallback = true;
    answer.method = "local_fallback";
    answer.text = "[本地视觉回退] " + desc;
    if (!hints.empty()) answer.text += "\n" + hints;
    answer.error = reason;
    answer.latencyMs = nowMs() - tStart;
    PC_LOGW(kTag, "%s（已回退本地 OCR/UIA）", reason.c_str());
    return answer;
}

}  // namespace

// ===========================================================================
// VisionModelClient
// ===========================================================================
VisionModelClient::VisionModelClient(const Config& config, VisionEngine* engine)
    : config_(config), engine_(engine) {}

bool VisionModelClient::available(std::string* whyNot) const {
    std::string why;
    const ModelConfig* m = PickVisionModel(config_, "vision", &why);
    if (!m) {
        if (whyNot) *whyNot = why;
        return false;
    }
    if (m->baseUrl.empty() || m->model.empty()) {
        if (whyNot) {
            *whyNot = "vision 模型 \"" + m->name +
                      "\" 缺少 base_url 或 model 字段，无法发起请求";
        }
        return false;
    }
    if (IsLocalEndpoint(m->baseUrl)) {
        // Local llama-server: a TCP probe with a ~300ms budget, cached for 5s.
        // Never waits for the full HTTP timeout ("输入什么都没反应").
        if (!EndpointReachableCached(m->baseUrl, 300)) {
            if (whyNot) {
                *whyNot = "本地视觉模型未就绪（" + m->baseUrl +
                          " 未监听）：请启动 llama-server（设置→模型→本地视觉），"
                          "或在 设置→API 添加云端视觉 API（Qwen-VL / glm-4v-flash / Gemini / "
                          "OpenRouter / OpenAI）；本地 OCR/UIA 仍可用";
            }
            PC_LOGW(kTag, "available()=false: local vision endpoint not reachable: %s",
                    m->baseUrl.c_str());
            return false;
        }
        return true;
    }
    if (m->apiKey.empty()) {
        if (whyNot) {
            *whyNot = "视觉 API 未配置 Key：请在 设置→API 添加视觉 API（Qwen-VL / "
                      "glm-4v-flash 免费档 / Gemini / OpenRouter / gpt-4o-mini），"
                      "或在 设置→模型 启用本地视觉模型";
        }
        return false;
    }
    return true;
}

VisionProbeResult VisionModelClient::probe(bool allowNetwork) {
    VisionProbeResult out;
    std::string why;
    const ModelConfig* m = PickVisionModel(config_, "vision", &why);
    if (!m) {
        out.state = "未配置";
        out.detail = why;
        return out;
    }
    out.model = m->model.empty() ? m->name : m->model;
    out.endpoint = m->baseUrl;
    out.configured = !m->baseUrl.empty() && !m->model.empty();
    if (!out.configured) {
        out.state = "未配置";
        out.detail = "vision 路由缺少 base_url/model：请在 设置→API 或 Public/config.txt 配置";
        return out;
    }
    const double t0 = nowMs();
    if (IsLocalEndpoint(m->baseUrl)) {
        out.online = EndpointReachableCached(m->baseUrl, 300);
        out.latencyMs = nowMs() - t0;
        out.state = out.online ? "在线" : "离线";
        out.detail = out.online
                         ? "本地视觉模型可用（" + out.model + "）"
                         : "本地视觉模型未监听：启动 llama-server 或在 设置→API 用云端视觉";
        PC_LOGI(kTag, "probe vision(local) state=%s online=%d detail=%s",
                out.state.c_str(), out.online ? 1 : 0, out.detail.c_str());
        return out;
    }
    if (m->apiKey.empty()) {
        out.state = "未配置";
        out.detail = "缺少 API Key：设置→API 添加视觉 API";
        return out;
    }
    if (!allowNetwork) {
        out.online = true;
        out.state = "在线（未探测）";
        out.detail = "已配置云端视觉 API（未发起网络探测，避免启动变慢）";
        return out;
    }
    std::string base = m->baseUrl;
    while (!base.empty() && base.back() == '/') base.pop_back();
    std::vector<std::string> headers;
    headers.push_back("Authorization: Bearer " + m->apiKey);
    const double t1 = nowMs();
    HttpResponse resp = Http::get(base + "/models", headers, 4);
    out.latencyMs = nowMs() - t1;
    if (!resp.error.empty()) {
        out.state = "离线";
        out.detail = ClassifyTransportError(resp.error, base);
    } else if (resp.status < 200 || resp.status >= 300) {
        out.state = "离线";
        out.detail = ClassifyHttpError(resp.status, resp.body, base);
    } else {
        out.online = true;
        out.state = "在线";
        out.detail = "视觉 API 可用（" + out.model + "）";
    }
    PC_LOGI(kTag, "probe vision(cloud) state=%s online=%d latency=%.1fms detail=%s",
            out.state.c_str(), out.online ? 1 : 0, out.latencyMs, out.detail.c_str());
    return out;
}

void VisionModelClient::invalidateProbeCache() { InvalidateEndpointProbeCache(); }

bool VisionModelClient::IsLocalEndpoint(const std::string& baseUrl) {
    return IsLoopbackUrl(baseUrl);
}

VlmAnswer VisionModelClient::ask(const VlmQuery& query) {
    const double tStart = nowMs();
    VlmAnswer answer;
    answer.region = query.region;

    std::string whyNot;
    const ModelConfig* model = PickVisionModel(config_, query.modelTask, &whyNot);

    // ---- capture (+ optional local hints), serialised -------------------
    Image image;
    RectI capturedRegion;
    std::string captureErr;
    std::string hints;
    {
        std::lock_guard<std::mutex> lock(CaptureMutex());
        if (!CaptureLocked(engine_, query, image, capturedRegion, captureErr, &answer.windowEvidence)) {
            answer.error = captureErr;
            answer.latencyMs = nowMs() - tStart;
            std::lock_guard<std::mutex> el(ErrorMutex());
            lastError_ = captureErr;
            return answer;
        }
        const bool scoped = query.windowHandle || query.windowPid;
        if (!scoped && query.includeElements) {
            hints = ElementHintsLocked(engine_, capturedRegion);
        }
        if (!scoped && query.includeMotion) {
            std::string motion = MotionHintLocked(engine_, capturedRegion);
            if (!motion.empty()) {
                if (!hints.empty()) hints += "\n";
                hints += motion;
            }
        }
    }
    answer.region = capturedRegion;
    const double captureDone = nowMs();

    // Effective upload width: default 640 (token saving), configurable via the
    // `vision.max_width` option, with the per-task policy as a hard cap.
    int widthCap = 640;
    const int optWidth = config_.optInt("vision.max_width", 0);
    if (optWidth > 0) widthCap = optWidth;
    {
        std::lock_guard<std::mutex> lock(CostMutex());
        if (costPolicy_ && costPolicy_->maxWidth > 0)
            widthCap = std::min(widthCap, costPolicy_->maxWidth);
    }
    const int maxWidth = query.maxWidth > 0 ? std::min(query.maxWidth, widthCap) : widthCap;

    // ---- local-first: text/number/existence questions need 0 VLM tokens -----
    if (query.localFirst) {
        std::string localWhy;
        VlmAnswer local = TryLocalAnswer(engine_, image, capturedRegion, query, localWhy);
        if (local.ok) {
            local.latencyMs = nowMs() - tStart;
            // Estimate the prompt tokens a VLM call would have cost for this crop
            // (image tokens only; used for the "省了多少" report, not billing).
            const int estW = maxWidth > 0 ? std::min(maxWidth, image.width()) : image.width();
            const int estH = image.width() > 0 ? image.height() * estW / image.width() : 0;
            local.savedPromptTokens = std::max(1, (estW * estH) / 600);
            {
                std::lock_guard<std::mutex> lock(CostMutex());
                costStats_.localAnswers++;
                costStats_.savedPromptTokens += local.savedPromptTokens;
            }
            PC_LOGD(kTag,
                    "ask LOCAL method=%s region=(%d,%d %dx%d) latency=%.2fms saved~%d promptTokens",
                    local.method.c_str(), capturedRegion.x, capturedRegion.y, capturedRegion.w,
                    capturedRegion.h, local.latencyMs, local.savedPromptTokens);
            local.windowEvidence = answer.windowEvidence;
            return local;
        }
        if (!localWhy.empty()) whyNot = localWhy;
    }

    // ---- no vision model: answer from the local vision stack ------------
    if (!model) {

        std::string desc;
        if (!query.windowHandle && !query.windowPid) {
            std::lock_guard<std::mutex> lock(CaptureMutex());
            desc = DescribeRegionLocal(engine_, capturedRegion, query.includeMotion);
        }
        if (desc.empty()) desc = DescribeImageLocally(image, capturedRegion);
        if (desc.empty()) desc = "无法获取本地视觉描述";
        answer.localFallback = true;
        answer.ok = true;
        answer.method = "local_fallback";
        answer.text = "[本地视觉回退] " + desc;
        if (!hints.empty()) answer.text += "\n" + hints;
        answer.error = whyNot;
        answer.model.clear();
        answer.latencyMs = nowMs() - tStart;
        PC_LOGD(kTag,
                "ask localFallback region=(%d,%d %dx%d) capture=%.2fms local=%.2fms why=\"%s\"",
                capturedRegion.x, capturedRegion.y, capturedRegion.w, capturedRegion.h,
                captureDone - tStart, nowMs() - tStart, whyNot.c_str());
        return answer;
    }

    // ---- a text-only model must never be asked to look at the screen ------
    if (model && LooksTextOnlyModelName(model->model)) {
        const std::string reason =
            "配置的视觉模型 \"" + model->model +
            "\" 看起来是纯文本模型，看不到画面；部分网关仍会返回凭空的「描述」。"
            "请在 设置→API 把 vision 指向真正的视觉模型（glm-4.6v-flash / qwen-vl-max / gemini 等），"
            "或留空改用本地 OCR/UIA；已按本地视觉处理";
        VlmAnswer local =
            MakeLocalFallbackAnswer(engine_, image, capturedRegion, query, hints, reason, tStart);
        if (local.ok) {
            std::lock_guard<std::mutex> lock(CostMutex());
            costStats_.localAnswers++;
            std::lock_guard<std::mutex> el(ErrorMutex());
            lastError_ = reason;
            local.windowEvidence = answer.windowEvidence;
            return local;
        }
        answer.error = reason + (local.error.empty() ? "" : "；本地引擎不可用: " + local.error);
        answer.latencyMs = nowMs() - tStart;
        std::lock_guard<std::mutex> el(ErrorMutex());
        lastError_ = answer.error;
        PC_LOGW(kTag, "ask text-only model refused: %s", model->model.c_str());
        return answer;
    }

    // ---- fast offline check for a local llama-server --------------------
    // Never wait for the full HTTP timeout when the local service is simply down.
    if (model && IsLocalEndpoint(model->baseUrl) &&
        !EndpointReachableCached(model->baseUrl, 300)) {
        const std::string reason =
            "本地视觉模型未就绪（" + model->baseUrl +
            " 未监听）：请启动 llama-server（设置→模型→本地视觉），或在 设置→API 添加云端视觉 API；"
            "已回退本地 OCR/UIA";
        VlmAnswer local =
            MakeLocalFallbackAnswer(engine_, image, capturedRegion, query, hints, reason, tStart);
        if (local.ok) {
            std::lock_guard<std::mutex> lock(CostMutex());
            costStats_.localAnswers++;
            local.windowEvidence = answer.windowEvidence;
            return local;
        }
        answer.error = reason + (local.error.empty() ? "" : "；本地引擎不可用: " + local.error);
        answer.latencyMs = nowMs() - tStart;
        std::lock_guard<std::mutex> el(ErrorMutex());
        lastError_ = answer.error;
        return answer;
    }

    // ---- encode + upload ------------------------------------------------
    const double encodeStart = nowMs();
    std::string pngBase64;
    int upW = 0, upH = 0;
    std::string encodeErr;
    if (!EncodePngBase64(image, maxWidth, pngBase64, upW, upH, encodeErr)) {
        answer.error = "上传图编码失败: " + encodeErr;
        answer.latencyMs = nowMs() - tStart;
        std::lock_guard<std::mutex> el(ErrorMutex());
        lastError_ = answer.error;
        return answer;
    }
    const double encodeMs = nowMs() - encodeStart;

    // ---- auto max_tokens / temperature / short system prompt ------------
    const std::string promptLower = LowerAscii(query.prompt);
    const int defaultMaxTokens = IsShortAnswerQuestion(promptLower) ? 24 : 120;
    int maxTokens = defaultMaxTokens;
    if (query.maxTokens > 0 && query.maxTokens < maxTokens) maxTokens = query.maxTokens;
    const std::string system = query.system.empty() ? kDefaultSystem : query.system;
    answer.model = model->model.empty() ? model->name : model->model;

    // ---- client LRU cache: same image + question + model -> 0 tokens ----
    std::string cacheKey;
    if (!query.includeElements && !query.includeMotion) {
        cacheKey = Sha256Hex(pngBase64 + "\x1f" + system + "\x1f" + query.prompt + "\x1f" +
                             model->model + "|" + model->name + "\x1f" +
                             std::to_string(maxTokens));
        VlmAnswer cached;
        if (CacheLookup(cacheKey, cached)) {
            cached.region = capturedRegion;
            cached.windowEvidence = answer.windowEvidence;
            cached.cached = true;
            cached.method = "cache";
            cached.promptTokens = 0;
            cached.completionTokens = 0;
            cached.latencyMs = nowMs() - tStart;
            const int saved = cached.savedPromptTokens;
            {
                std::lock_guard<std::mutex> lock(CostMutex());
                costStats_.cacheHits++;
                costStats_.savedPromptTokens += saved;
            }
            PC_LOGD(kTag,
                    "ask CACHE HIT model=%s region=(%d,%d %dx%d) savedPromptTokens=%d latency=%.2fms",
                    cached.model.c_str(), capturedRegion.x, capturedRegion.y, capturedRegion.w,
                    capturedRegion.h, saved, cached.latencyMs);
            return cached;
        }
    }

    // ---- per-task budget: allowVlm / call count / prompt-token budget ----
    {
        std::lock_guard<std::mutex> lock(CostMutex());
        if (costPolicy_) {
            std::string why;
            if (!costPolicy_->allowVlm) {
                why = "allowVlm=false";
            } else if (costPolicy_->maxVlmCallsPerTask > 0 &&
                       costStats_.vlmCalls >= costPolicy_->maxVlmCallsPerTask) {
                why = "VLM 调用次数已达上限 " +
                      std::to_string(costPolicy_->maxVlmCallsPerTask);
            } else if (costPolicy_->maxTokensPerTask > 0 &&
                       costStats_.promptTokens >= costPolicy_->maxTokensPerTask) {
                why = "prompt token 预算已用完 " +
                      std::to_string(costPolicy_->maxTokensPerTask);
            }
            if (!why.empty()) {
                answer.error = "budget_exceeded: " + why + "（已用 calls=" +
                               std::to_string(costStats_.vlmCalls) + " promptTokens=" +
                               std::to_string(costStats_.promptTokens) +
                               "）；请改用本地 OCR/模板，或用 <ask_vision> 指定更小区域/更短问题";
                answer.method = "budget";
                answer.latencyMs = nowMs() - tStart;
                std::lock_guard<std::mutex> el(ErrorMutex());
                lastError_ = answer.error;
                PC_LOGW(kTag, "ask budget_exceeded: %s", answer.error.c_str());
                return answer;
            }
        }
    }

    // ---- request with one retry ------------------------------------------
    std::string userText = query.prompt;
    if (!hints.empty()) {
        userText += "\n\n";
        userText += hints;
    }
    RawChatResult reply;
    std::string lastFailure;
    int attempts = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        attempts = attempt + 1;
        reply = PostVisionChat(*model, system, userText, pngBase64, maxTokens, query.temperature,
                               query.cachePrompt);
        const bool okText = reply.ok && !trim(reply.text).empty();
        if (okText) break;
        lastFailure = !reply.ok ? (reply.error.empty() ? "请求失败（无错误详情）" : reply.error)
                                : "模型返回空文本";
        if (!reply.rawJson.empty())
            lastFailure += " | " + reply.rawJson.substr(0, 200);
        PC_LOGW(kTag, "ask model=%s attempt %d/2 failed: %s", answer.model.c_str(), attempts,
                lastFailure.c_str());
        // Retrying the same request cannot fix an invalid image, model, or credential.
        if (reply.status >= 400 && reply.status < 500 &&
            reply.status != 408 && reply.status != 429) break;
        if (attempt == 0) sleepMs(200);
    }
    if (!reply.ok || trim(reply.text).empty()) {
        answer.error = attempts > 1 ? ("重试 1 次后仍失败: " + lastFailure) : lastFailure;
        // Transport-level failure (network/DNS/timeout/refused): don't block the
        // task. Fall back to the local vision engine with an actionable reason.
        if (reply.transport) {
            const std::string reason =
                "视觉 API 不可达：" + CollapseSnippet(lastFailure, 200) +
                "；已回退本地 OCR/UIA。可在 设置→API 检查云端视觉 API（Qwen-VL/glm-4v/Gemini/"
                "OpenRouter/OpenAI），或启动本地 llama-server";
            VlmAnswer local = MakeLocalFallbackAnswer(engine_, image, capturedRegion, query, hints,
                                                     reason, tStart);
            if (local.ok) {
                std::lock_guard<std::mutex> lock(CostMutex());
                costStats_.localAnswers++;
                std::lock_guard<std::mutex> el(ErrorMutex());
                lastError_ = reason;
                local.windowEvidence = answer.windowEvidence;
                return local;
            }
            answer.error = reason + "；本地视觉引擎也不可用（" + local.error + "）";
        }
        std::lock_guard<std::mutex> el(ErrorMutex());
        lastError_ = answer.error;
        PC_LOGD(kTag, "ask model=%s region=(%d,%d %dx%d) FAILED (%d attempts): %s",
                answer.model.c_str(), capturedRegion.x, capturedRegion.y, capturedRegion.w,
                capturedRegion.h, attempts, answer.error.c_str());
        return answer;
    }
    answer.ok = true;
    answer.method = "vlm";
    answer.text = CleanModelAnswer(reply.text, query.prompt);
    if (answer.text.empty()) answer.text = trim(reply.text);  // never lose a non-empty reply
    answer.promptTokens = reply.promptTokens;
    answer.completionTokens = reply.completionTokens;
    answer.cachedPromptTokens = reply.cachedPromptTokens;
    answer.cached = reply.cachedPromptTokens > 0;
    answer.latencyMs = nowMs() - tStart;
    {
        std::lock_guard<std::mutex> lock(CostMutex());
        costStats_.vlmCalls++;
        costStats_.promptTokens += reply.promptTokens;
        costStats_.completionTokens += reply.completionTokens;
    }
    if (!cacheKey.empty()) CacheStore(cacheKey, answer);
    PC_LOGD(kTag,
            "ask model=%s region=(%d,%d %dx%d) upload=%dx%d capture=%.2fms encode=%.2fms "
            "http=%.2fms attempts=%d tokens(prompt=%d completion=%d cached=%d) maxTokens=%d "
            "cache_prompt=%d method=vlm rawLen=%d cleanLen=%d",
            answer.model.c_str(), capturedRegion.x, capturedRegion.y, capturedRegion.w,
            capturedRegion.h, upW, upH, captureDone - tStart, encodeMs, reply.latencyMs,
            attempts, reply.promptTokens, reply.completionTokens, reply.cachedPromptTokens,
            maxTokens, query.cachePrompt ? 1 : 0, (int)reply.text.size(),
            (int)answer.text.size());
    return answer;
}

WindowEvidence VisionModelClient::captureWindowEvidence(void* hwnd, uint32_t pid,
                                                        const RectI& region, Image& image,
                                                        std::string* error) {
    image = {};
    if (error) error->clear();
    if (!hwnd || !pid) {
        if (error) *error = "指定窗口无法截图：窗口参数无效；未截取桌面，未发送视觉数据。";
        return {};
    }
    std::lock_guard<std::mutex> lock(CaptureMutex());
    VlmQuery query;
    query.windowHandle = hwnd;
    query.windowPid = pid;
    query.region = region;
    RectI captured;
    std::string localError;
    std::string& captureError = error ? *error : localError;
    WindowEvidence evidence;
    if (!CaptureLocked(nullptr, query, image, captured, captureError, &evidence)) {
        image = {};
        return WindowEvidence{};
    }
    return evidence;
}

WindowEvidenceCheck VisionModelClient::verifyWindowEvidence(const WindowEvidence& evidence,
                                                            double maxAgeMs) {
    if (!evidence.handle || !evidence.pid || evidence.windowBounds.empty() || evidence.region.empty() ||
        !evidence.windowBounds.contains(evidence.region) || !std::isfinite(evidence.capturedMs) ||
        !std::isfinite(maxAgeMs) || maxAgeMs <= 0 || evidence.capturedMs <= 0 ||
        evidence.capturedMs > nowMs()) return WindowEvidenceCheck::Invalid;
    std::lock_guard<std::mutex> lock(CaptureMutex());
    if (nowMs() - evidence.capturedMs >= maxAgeMs) return WindowEvidenceCheck::Expired;
    VlmQuery query;
    query.windowHandle = evidence.handle;
    query.windowPid = evidence.pid;
    query.region = evidence.region;
    WindowEvidence current;
    Image image;
    RectI region;
    std::string error;
    if (!CaptureLocked(nullptr, query, image, region, error, &current))
        return WindowEvidenceCheck::Unavailable;
    if (nowMs() - evidence.capturedMs >= maxAgeMs) return WindowEvidenceCheck::Expired;
    if (!(current.windowBounds == evidence.windowBounds) || !(current.region == evidence.region) ||
        current.pixelFingerprint != evidence.pixelFingerprint) return WindowEvidenceCheck::Changed;
    return WindowEvidenceCheck::Match;
}

void VisionModelClient::setCostPolicy(VisionCostPolicy* policy) {
    std::lock_guard<std::mutex> lock(CostMutex());
    costPolicy_ = policy;
}

const VisionCostPolicy* VisionModelClient::costPolicy() const {
    std::lock_guard<std::mutex> lock(CostMutex());
    return costPolicy_;
}

void VisionModelClient::resetCostStats() {
    std::lock_guard<std::mutex> lock(CostMutex());
    costStats_ = VisionCostStats();
}

VisionCostStats VisionModelClient::costStats() const {
    std::lock_guard<std::mutex> lock(CostMutex());
    return costStats_;
}

VlmCacheStats VisionModelClient::cacheStats() const { return CacheSnapshot(); }

void VisionModelClient::clearCache() { CacheClear(); }

VlmAnswer VisionModelClient::canAnswerLocally(const VlmQuery& query) {
    const double tStart = nowMs();
    VlmAnswer answer;
    Image image;
    RectI capturedRegion;
    std::string captureErr;
    {
        std::lock_guard<std::mutex> lock(CaptureMutex());
        if (!CaptureLocked(engine_, query, image, capturedRegion, captureErr, &answer.windowEvidence)) {
            answer.error = captureErr;
            answer.method = "local";
            answer.latencyMs = nowMs() - tStart;
            return answer;
        }
    }
    std::string whyNot;
    const WindowEvidence evidence = answer.windowEvidence;
    answer = TryLocalAnswer(engine_, image, capturedRegion, query, whyNot);
    answer.windowEvidence = evidence;
    if (!answer.ok) answer.error = whyNot.empty() ? "本地无法回答该问题" : whyNot;
    answer.latencyMs = nowMs() - tStart;
    if (answer.ok) {
        std::lock_guard<std::mutex> lock(CostMutex());
        costStats_.localAnswers++;
    }
    return answer;
}

std::vector<VlmAnswer> VisionModelClient::askMany(const std::vector<VlmQuery>& queries) {
    std::vector<VlmAnswer> results(queries.size());
    if (queries.empty()) return results;
    // Parallel sub-agents: at most 8 model calls in flight; captures inside ask()
    // are serialised by CaptureMutex(), the HTTP calls overlap.
    const size_t workers = std::min<size_t>(queries.size(), 8);
    std::atomic<size_t> next{0};
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (size_t t = 0; t < workers; t++) {
        threads.emplace_back([&]() {
            for (;;) {
                const size_t i = next.fetch_add(1);
                if (i >= queries.size()) break;
                results[i] = ask(queries[i]);  // order preserved by index
            }
        });
    }
    for (auto& th : threads) th.join();
    return results;
}

// ===========================================================================
// Cloud vision provider presets (Beta 0.0.9: vision defaults to cloud API;
// local llama-server stays available as an optional download in settings).
// ===========================================================================
std::vector<CloudVisionProviderPreset> DefaultCloudVisionProviders() {
    return {
        {"qwen-vl", "Qwen-VL（阿里云 DashScope，国内直连）",
         "https://dashscope.aliyuncs.com/compatible-mode/v1", "qwen-vl-max",
         "PC_PROVIDER_QWEN_VL_KEY", "https://bailian.console.aliyun.com/",
         "OpenAI 兼容；qwen-vl-max 效果好，qwen2.5-vl-72b-instruct 更便宜",
         {"qwen-vl-max", "qwen2.5-vl-72b-instruct", "qwen-vl-plus", "qwen3-vl-plus"}},
        {"glm-4v", "GLM-4V（智谱）", "https://open.bigmodel.cn/api/paas/v4",
         "glm-4.6v-flash", "PC_PROVIDER_GLM_4V_KEY",
         "https://open.bigmodel.cn/usercenter/apikeys",
          "默认 glm-4.6v-flash；支持图片输入。若 /models 未列出模型，请按账号权限确认模型 ID。",
         {"glm-4.6v-flash", "glm-4.6v", "glm-4.6v-flashx", "glm-5v-turbo",
          "glm-4.1v-thinking-flash", "glm-4.1v-thinking-flashx", "glm-4v-flash"}},
        {"gemini", "Gemini（Google，免费额度）",
         "https://generativelanguage.googleapis.com/v1beta/openai", "gemini-2.0-flash",
         "PC_PROVIDER_GEMINI_KEY", "https://aistudio.google.com/apikey",
         "OpenAI 兼容端点；有免费额度；国内访问可能需要代理",
         {"gemini-2.0-flash", "gemini-2.5-flash", "gemini-1.5-flash"}},
        {"openrouter", "OpenRouter（聚合多 provider）", "https://openrouter.ai/api/v1",
         "google/gemini-2.0-flash-001", "PC_PROVIDER_OPENROUTER_KEY",
         "https://openrouter.ai/keys",
         "一个 Key 用多家模型；model 选支持 vision 的（如 qwen/qwen2.5-vl-72b-instruct）",
         {"google/gemini-2.0-flash-001", "qwen/qwen2.5-vl-72b-instruct",
          "openai/gpt-4o-mini"}},
        {"openai-vision", "OpenAI 视觉", "https://api.openai.com/v1", "gpt-4o-mini",
         "PC_PROVIDER_OPENAI_VISION_KEY", "https://platform.openai.com/api-keys",
         "gpt-4o-mini 便宜稳定；需要可访问 OpenAI 的网络",
         {"gpt-4o-mini", "gpt-4o", "gpt-4.1-mini"}},
    };
}

std::string ChooseCloudVisionModel(const std::string& providerId,
                                   const std::vector<std::string>& availableModels) {
    // Empty or vision-less /models is OK (Zhipu often omits callable VLMs): fall back to preset default below.
    std::vector<std::string> availableLower;
    availableLower.reserve(availableModels.size());
    for (const auto& m : availableModels) availableLower.push_back(LowerAscii(m));
    auto nearMatch = [](const std::string& haystack, const std::string& needle) -> bool {
        return haystack.find(needle) != std::string::npos;
    };
    // 1) exact match against the provider preset's preference order
    for (const auto& preset : DefaultCloudVisionProviders()) {
        if (preset.id != providerId) continue;
        for (const auto& candidate : preset.modelCandidates) {
            const std::string cLower = LowerAscii(candidate);
            for (size_t i = 0; i < availableModels.size(); i++) {
                if (availableLower[i] == cLower) return availableModels[i];
            }
        }
        // 2) fuzzy: vision-ish ids of the same family (never embeddings/rerank/tts)
        for (size_t i = 0; i < availableModels.size(); i++) {
            const std::string& m = availableLower[i];
            if (nearMatch(m, "embed") || nearMatch(m, "rerank") || nearMatch(m, "tts") ||
                nearMatch(m, "asr") || nearMatch(m, "chat") || nearMatch(m, "coder"))
                continue;
            if (providerId == "glm-4v" && nearMatch(m, "glm-") && nearMatch(m, "v"))
                return availableModels[i];
            if (providerId == "qwen-vl" && nearMatch(m, "vl")) return availableModels[i];
            if (providerId == "openai-vision" && nearMatch(m, "gpt-") &&
                (nearMatch(m, "4o") || nearMatch(m, "4.1")))
                return availableModels[i];
        }
        // 3) /models may omit enabled vision models while still callable (Zhipu);
        //    fall back to the preset default instead of failing provider setup.
        return preset.model;
    }
    return std::string();
}
}  // namespace pc
