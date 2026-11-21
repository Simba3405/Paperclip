// paperclip/include/paperclip/vision/capture.h
// Screen capture with DXGI Desktop Duplication primary backend and GDI fallback.
// The DXGI path keeps frames GPU resident and only reads back on demand, which
// keeps the Studio UI smooth while the CV pipeline gets CPU pixels when needed.
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "paperclip/vision/image.h"

namespace pc {

enum class CaptureBackend { Auto = 0, Dxgi = 1, Gdi = 2 };

struct CaptureConfig {
    CaptureBackend backend = CaptureBackend::Auto;
    int outputIndex = -1;          // -1 = primary
    bool includeCursor = true;
    int maxWidth = 0;              // 0 = native resolution
};

struct CaptureStats {
    uint64_t frames = 0;
    uint64_t timeouts = 0;
    double lastCaptureMs = 0;
    double avgCaptureMs = 0;
    double maxCaptureMs = 0;
    bool usingDxgi = false;
    int width = 0;
    int height = 0;
    std::string backendName;
};

// Owns the DXGI duplication object. Not thread safe: create one per worker.
class ScreenCapture {
public:
    ScreenCapture();
    ~ScreenCapture();
    ScreenCapture(const ScreenCapture&) = delete;
    ScreenCapture& operator=(const ScreenCapture&) = delete;

    bool initialize(const CaptureConfig& config = {});
    void shutdown();
    bool ready() const { return ready_; }
    const CaptureConfig& config() const { return config_; }
    void setIncludeCursor(bool on) { config_.includeCursor = on; }

    // Grab the current frame. timeoutMs=0 returns immediately (may reuse last
    // frame when nothing changed); timeoutMs>0 waits for a change.
    // Returns false only on hard failure.
    bool grab(Frame& out, int timeoutMs = 0);

    // Wait until the desktop changes or timeout; fills out with the new frame.
    bool waitForChange(Frame& out, int timeoutMs = 250);

    // Capture only a sub-rectangle (desktop coordinates) at reduced cost.
    bool grabRegion(Frame& out, const RectI& screenRect, int timeoutMs = 0);

    RectI desktopBounds() const { return desktopBounds_; }
    int outputCount() const;
    CaptureStats stats() const;
    const std::string& lastError() const { return lastError_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    CaptureConfig config_;
    RectI desktopBounds_;
    bool ready_ = false;
    std::string lastError_;
};

}  // namespace pc
