// paperclip/include/paperclip/vision/engine.h
// VisionEngine - the local perception + interaction core used by the agent, the
// CLI and the Studio. It owns capture, UIA, OCR, CV, grounding, verification,
// learning and recording, and gives callers a single "act like a human" API.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "paperclip/core/config.h"
#include "paperclip/vision/capture.h"
#include "paperclip/vision/cv.h"
#include "paperclip/vision/elements.h"
#include "paperclip/vision/memory.h"
#include "paperclip/vision/motion.h"
#include "paperclip/vision/ocr.h"
#include "paperclip/vision/recorder.h"
#include "paperclip/vision/resolver.h"
#include "paperclip/vision/uia.h"
#include "paperclip/vision/verifier.h"

namespace pc {

struct PerceiveOptions {
    bool wantFrame = true;
    bool wantUia = true;
    bool wantCv = true;
    bool wantOcr = true;          // ignored when ocrOnDemand and quick=true
    bool quick = false;           // background/cheap pass (no OCR unless configured)
    RectI roi;                    // empty = full desktop
    int timeoutMs = 0;
    const Frame* scopedFrame = nullptr; // captured window pixels, in desktop coordinates
    void* scopedHwnd = nullptr;
};

struct ActionRecord {
    enum Kind { Click, Type, Key, Scroll, Invoke, SetValue, Move } kind = Click;
    int elementId = -1;
    std::string target;           // original query
    PointI screenPoint;
    std::string text;
    RectI region;
    double startedMs = 0;
    double durationMs = 0;
};

struct ActionResult {
    bool ok = false;
    std::string observation;      // text to feed back to the model
    bool verified = false;
    VerifyResult verification;
    ActionRecord action;
    Candidate used;
    std::string error;
};

// Result of a "watch this area for N seconds" observation (dynamic vision).
struct WatchResult {
    bool ok = false;
    std::string error;
    double durationMs = 0;
    int frames = 0;
    double avgChangedRatio = 0;
    double peakChangedRatio = 0;
    int sceneChanges = 0;
    std::vector<motion::MotionRegion> tracks;
    std::string summary;   // Chinese one-liner for the model
};

// Visual (non-text) description of a screen area. UIA/OCR only tell the model
// what widgets and glyphs exist; a game or a canvas has neither, so this derives
// a compact textual "look": dominant colours, brightness, edge density and how
// much the area moves. Text-only models can reason about the picture with it,
// and multimodal models can additionally be sent the PNG.
struct VisualDescription {
    bool ok = false;
    std::string error;
    std::string text;              // Chinese one-liner + key numbers
    RectI region;                  // screen region inspected
    int width = 0;
    int height = 0;
    double brightness = 0;         // 0..1 average luma
    double edgeDensity = 0;        // canny edge ratio
    double changedRatio = 0;       // motion over ~120ms
    double dominantShare[3] = {0, 0, 0};
    uint32_t dominantColor[3] = {0, 0, 0};
    std::string dominantName[3];
    bool flat = false;
};

struct EngineStats {
    uint64_t snapshots = 0;
    uint64_t actions = 0;
    uint64_t verifiedOk = 0;
    uint64_t verifiedFail = 0;
    double avgPerceiveMs = 0;
    double avgUiaMs = 0;
    double avgOcrMs = 0;
    double avgCvMs = 0;
    double avgCaptureMs = 0;
    bool uiaAvailable = false;
    bool ocrAvailable = false;
    std::string captureBackend;
    std::string ocrBackend;
};

class VisionEngine {
public:
    VisionEngine();
    ~VisionEngine();
    VisionEngine(const VisionEngine&) = delete;
    VisionEngine& operator=(const VisionEngine&) = delete;

    bool initialize(const VisionConfig& config);
    void shutdown();
    bool ready() const { return ready_; }
    const VisionConfig& config() const { return config_; }
    void updateConfig(const VisionConfig& config) { config_ = config; }

    // ---------------- perception ----------------
    // Full snapshot: frame + UIA elements + CV candidates (+ OCR text).
    Snapshot perceive(const PerceiveOptions& options = {});
    // Cheap snapshot for change detection (frame + UIA only, no OCR/CV).
    Snapshot perceiveQuick();

    // Tools that draw themselves on screen (Studio) should exclude their own
    // window: when it is the foreground window, perception looks through it to
    // the last real application window instead of reporting the tool's own UI.
    void setSelfExcludedHwnd(void* hwnd);
    void* selfExcludedHwnd() const;

    // ---------------- grounding ----------------
    GroundResult find(const std::string& query, const GroundOptions& options = {});
    GroundResult findIn(const Snapshot& snapshot, const std::string& query,
                        const GroundOptions& options = {}) const;

    // ---------------- interaction ----------------
    ActionResult click(const std::string& target, int count = 1, Role roleHint = Role::Unknown);
    ActionResult clickElement(const Snapshot& snapshot, int elementId,
                              const PointI* preferPoint = nullptr);
    ActionResult clickPoint(const PointI& screenPoint, int count = 1);
    ActionResult doubleClick(const std::string& target);
    ActionResult rightClick(const std::string& target);
    ActionResult typeText(const std::string& target, const std::string& utf8,
                          bool clearFirst = true);
    ActionResult setValue(const std::string& target, const std::string& utf8);
    ActionResult keyPress(const std::string& combo);
    ActionResult scroll(const std::string& target, int verticalTicks);
    ActionResult hover(const std::string& target);

    // Generic: perceive -> ground -> act -> verify.
    ActionResult perform(const std::string& intent);

    // ---------------- verification / learning ----------------
    // Verify the last action by taking a fresh snapshot and comparing.
    VerifyResult verifyLast(const ActionExpectation& expectation = {});
    void feedback(bool success);        // reinforce/penalize the last grounding
    Memory& memory() { return *memory_; }
    const Memory& memory() const { return *memory_; }
    UiaModel& uia() { return *uia_; }
    OcrEngine& ocr() { return *ocr_; }
    ScreenCapture& capture() { return *capture_; }
    Resolver& resolver() { return resolver_; }
    Verifier& verifier() { return verifier_; }
    Recorder& recorder() { return *recorder_; }

    // ---------------- serial tasks / games ----------------
    // Watch a region at high frequency and call `tick` with each new frame.
    // Returns false when the callback asks to stop. Used for game/serial loops.
    bool runVisionLoop(const RectI& region, double fps, int maxFrames,
                       const std::function<bool(const Frame&, int frameIndex)>& tick);

    // Dynamic vision: watch the screen (or a region) for N seconds at `fps` and
    // summarise what moved (regions, speed, direction, scene changes).
    WatchResult watch(double seconds, double fps = 15.0, const RectI& region = RectI());

    // Compact visual description (colours / brightness / complexity / motion) of
    // a screen area. Works for games, video and canvas UIs where UIA/OCR see
    // nothing useful.
    VisualDescription describe(const RectI& region = RectI(), bool includeMotion = true);

    EngineStats stats() const;
    int workerThreads() const;

    // Screenshot helpers for the remote multimodal model (PNG/JPEG base64).
    std::vector<uint8_t> screenshotPng(int maxWidth = 0);
    std::string screenshotBase64Png(int maxWidth = 0);
    std::string screenshotBase64Jpeg(int maxWidth = 0, int quality = 80);

    // Last snapshot (thread-safe copy) - handy for the Studio UI.
    Snapshot lastSnapshot() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    VisionConfig config_;
    Resolver resolver_;
    Verifier verifier_;
    std::unique_ptr<ScreenCapture> capture_;
    std::unique_ptr<UiaModel> uia_;
    std::unique_ptr<OcrEngine> ocr_;
    std::unique_ptr<Memory> memory_;
    std::unique_ptr<Recorder> recorder_;
    bool ready_ = false;
};

}  // namespace pc
