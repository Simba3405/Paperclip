// paperclip/include/paperclip/vision/vlm.h
// Vision-language model queries: send a screen crop to a multimodal model and
// get text back ("what does this CAPTCHA ask?", "which enemy is closest?").
//
// The main loop keeps the slow LLM for planning; these queries are meant for
// sub-agents that each watch one part of the screen, using cheap/free vision
// models. Many queries can run in parallel (askMany), which is how a team of
// agents "looks at everything" without serialising on one screenshot per step.
//
// Token-saving layers (2026-11, see docs/VISION_GUIDE.md "省 token 策略"):
//  * local-first: text/number questions are answered by local OCR when possible
//    (0 VLM tokens), existence questions by local UIA/OCR grounding;
//  * client LRU cache (same image + prompt + model within 60s -> 0 tokens/0 HTTP);
//  * llama-server prompt cache (`cache_prompt: true`) for repeated image prefixes;
//  * default upload width 640 (override config option "vision.max_width");
//  * short default system prompt ("只回答，不要解释。"), temperature 0,
//    auto max_tokens 24 (text/number) vs 120 (description);
//  * optional VisionCostPolicy budget (call-level + prompt-token budget).
#pragma once

#include <string>
#include <vector>

#include "paperclip/core/config.h"
#include "paperclip/vision/image.h"

namespace pc {

class VisionEngine;

// One question about one screen area.
struct VlmQuery {
    std::string prompt;                  // e.g. "这个验证码要求点击什么？只回答要点"
    std::string system;                  // optional role preamble
    RectI region;                        // screen coords; empty = whole screen
    std::string modelTask = "vision";    // config route (point it at a cheap/free VLM)
    int maxTokens = 0;                   // 0 = auto (24 text/number, 120 description)
    double temperature = 0.0;            // deterministic by default
    int maxWidth = 640;                  // downscale crop before upload (default 640)
    bool includeElements = false;        // append local UIA/OCR text as hints
    bool includeMotion = false;          // append a short motion summary
    bool localFirst = true;              // answer text/number questions with local OCR first
    bool cachePrompt = true;             // reuse llama-server prompt cache (cache_prompt)
    void* windowHandle = nullptr;        // optional explicit window; no desktop fallback
    uint32_t windowPid = 0;              // verify window identity at capture time
};

// In-process evidence from the original crop, before resizing or model inference.
struct WindowEvidence {
    void* handle = nullptr;
    uint32_t pid = 0;
    RectI windowBounds;
    RectI region;
    uint64_t pixelFingerprint = 0;  // change detector, not a security credential
    double capturedMs = 0;          // monotonic clock, not a wall-clock timestamp
    bool foregroundOnly = false;   // scoped observation requires the same foreground at dispatch
};

enum class WindowEvidenceCheck { Match, Invalid, Expired, Unavailable, Changed };

struct VlmAnswer {
    bool ok = false;
    std::string text;
    std::string model;                   // model id actually used
    std::string error;
    int promptTokens = 0;
    int completionTokens = 0;
    double latencyMs = 0;
    RectI region;
    WindowEvidence windowEvidence;
    bool localFallback = false;          // no VLM configured: text from local vision
    // ---- token-saving bookkeeping (2026-11) --------------------------------
    bool cached = false;                 // answered from the client LRU (no request)
    // "vlm" | "cache" | "local_ocr" | "local_template" | "local_fallback" | ""
    std::string method;
    int cachedPromptTokens = 0;          // prompt tokens served by llama-server cache
    int savedPromptTokens = 0;           // prompt tokens avoided (cache/local shortcut)
};

// Per-task vision budget. The agent layer owns the instance and hands a pointer
// to VisionModelClient (see setCostPolicy); reset() per task is the caller's job.
struct VisionCostPolicy {
    bool allowVlm = true;                // false = local OCR/templates only
    int maxVlmCallsPerTask = 6;          // 0 = unlimited
    int maxTokensPerTask = 3000;         // prompt+completion tokens, 0 = unlimited
    int maxWidth = 640;                  // hard upload-width cap for this task
};

struct VisionCostStats {
    int vlmCalls = 0;
    int cacheHits = 0;
    int localAnswers = 0;
    long long promptTokens = 0;
    long long completionTokens = 0;
    long long savedPromptTokens = 0;
};

struct VlmCacheStats {
    int hits = 0;
    int misses = 0;
    int size = 0;
    int capacity = 64;
};

// ---------------------------------------------------------------------------
// Cloud vision providers (Beta 0.0.9: vision defaults to cloud API; the local
// llama.cpp model stays supported but is no longer the default).
// The agent/settings layer owns persistence; these are ready-made defaults it can
// seed the settings UI with. All endpoints are OpenAI-compatible chat/completions
// with images as base64 (GLM-4V wants raw base64, handled inside vlm.cpp).
// ---------------------------------------------------------------------------
struct CloudVisionProviderPreset {
    std::string id;        // qwen-vl | glm-4v | gemini | openrouter | openai-vision
    std::string label;     // display name (Chinese)
    std::string baseUrl;   // OpenAI-compatible base URL (no /chat/completions)
    std::string model;     // default model id
    std::string keyEnv;    // environment variable for the API key
    std::string keyUrl;    // where the user gets a key
    std::string note;      // free tier / pricing / notes
    // Preference-ordered fallback model ids (valid vision models for this
    // provider). Use ChooseCloudVisionModel() with the provider's /models list to
    // pick the first one the account actually has.
    std::vector<std::string> modelCandidates;
};
std::vector<CloudVisionProviderPreset> DefaultCloudVisionProviders();

// Pick a usable vision model id from `availableModels` (e.g. the provider's
// GET /models response) using the preset's preference order. Returns "" when no
// candidate matches. Never throws, never prints keys.
std::string ChooseCloudVisionModel(const std::string& providerId,
                                   const std::vector<std::string>& availableModels);

// Startup / on-demand vision availability probe (readable from Studio/agent-core).
struct VisionProbeResult {
    bool configured = false;   // a vision route + base_url/model (+ key for cloud) exist
    bool online = false;       // endpoint reachable (local: TCP; cloud only with allowNetwork)
    std::string state;         // "在线" | "离线" | "未配置"
    std::string model;         // model id
    std::string endpoint;      // base_url
    std::string detail;        // actionable reason (设置→API …)
    double latencyMs = 0;
};

// Sends screen crops to a multimodal chat model (OpenAI-compatible image_url).
// Requires a `vision`-typed model in Public/config.txt and
// `route vision <name>` / per-call `modelTask` pointing at it.
class VisionModelClient {
public:
    VisionModelClient(const Config& config, VisionEngine* engine);

    // Blocking single query (local-first + cache + budget + VLM, in that order).
    VlmAnswer ask(const VlmQuery& query);

    // Local-only capture for scoped observation; never sends pixels to a model.
    // `error` (optional) receives a clear reason when no trustworthy image exists
    // (e.g. PrintWindow returned a blank white surface). No desktop fallback.
    static WindowEvidence captureWindowEvidence(void* hwnd, uint32_t pid, const RectI& region,
                                                Image& image, std::string* error = nullptr);

    // Read-only recapture; never falls back to the desktop or dispatches input.
    static WindowEvidenceCheck verifyWindowEvidence(const WindowEvidence& evidence,
                                                    double maxAgeMs = 2000);

    // Parallel queries (one per sub-agent region). Order matches the input.
    std::vector<VlmAnswer> askMany(const std::vector<VlmQuery>& queries);

    // True when a vision-capable model is routable.
    bool available(std::string* whyNot = nullptr) const;

    const std::string& lastError() const { return lastError_; }

    // ---- token-saving controls (2026-11) ----------------------------------
    // Non-owning pointer to the caller's per-task budget; nullptr = unlimited.
    void setCostPolicy(VisionCostPolicy* policy);
    const VisionCostPolicy* costPolicy() const;
    void resetCostStats();
    VisionCostStats costStats() const;
    VlmCacheStats cacheStats() const;
    void clearCache();

    // Local-only attempt (Windows OCR / UIA grounding), never sends a request.
    // ok=true -> method=local_ocr|local_template, promptTokens=completionTokens=0.
    // ok=false -> error explains why it cannot answer locally (caller should use ask()).
    VlmAnswer canAnswerLocally(const VlmQuery& query);

    // ---- cloud/local availability (Beta 0.0.9) ----------------------------
    // Fast availability check used by ask()/agent startup:
    //  * local llama-server: TCP connect probe (cached ~5s, 250-300ms timeout,
    //    never waits for a full HTTP timeout);
    //  * cloud: config-only check (routing + base_url + model + non-empty key).
    VisionProbeResult probe(bool allowNetwork = false);
    void invalidateProbeCache();
    static bool IsLocalEndpoint(const std::string& baseUrl);

private:
    const Config& config_;
    VisionEngine* engine_ = nullptr;
    std::string lastError_;
    VisionCostPolicy* costPolicy_ = nullptr;   // guarded by static CostMutex()
    VisionCostStats costStats_;                // guarded by static CostMutex()
};

}  // namespace pc
