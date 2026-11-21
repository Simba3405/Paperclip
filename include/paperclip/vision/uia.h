// paperclip/include/paperclip/vision/uia.h
// Windows UI Automation snapshot model + pattern invocation.
// This is the highest-precision grounding source: real element bounds and real
// accessible names, plus programmatic invocation that needs no coordinates.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "paperclip/vision/elements.h"

namespace pc {

struct UiaOptions {
    bool fullDesktop = true;        // whole desktop tree vs foreground window only
    bool foregroundOnly = false;
    bool includeOffscreen = false;
    int maxElements = 4000;
    int maxDepth = 40;
    bool useCacheRequest = true;    // bulk property caching (much faster)
    bool visibleOnly = true;
    // When set (and not doing a full-desktop scan) this window is treated as the
    // "foreground" target instead of the real GetForegroundWindow(). Tools that
    // are themselves on screen (Studio) use this to look *through* themselves.
    void* targetHwnd = nullptr;
};

// Snapshot-oriented wrapper: refresh() re-reads the tree, all queries are local.
class UiaModel {
public:
    UiaModel();
    ~UiaModel();
    UiaModel(const UiaModel&) = delete;
    UiaModel& operator=(const UiaModel&) = delete;

    static bool available();        // cheap environment probe

    bool initialize();
    void shutdown();
    bool ready() const { return ready_; }

    // Refresh the element snapshot. Returns number of elements.
    int refresh(const UiaOptions& options = {});

    const std::vector<Element>& elements() const { return elements_; }
    const Element* find(int id) const;
    // Element under a screen point (authoritative hit test).
    const Element* elementFromPoint(const PointI& screenPoint) const;
    // Strict live identity check; no snapshot/geometric fallback.
    bool matchesPoint(int elementId, const PointI& screenPoint) const;

    // ---- pattern actions (return false when unsupported) ----
    bool invoke(int elementId);
    bool setValue(int elementId, const std::string& utf8);
    bool getValue(int elementId, std::string& out) const;
    bool toggle(int elementId, bool* outState = nullptr);
    bool select(int elementId);
    bool expand(int elementId, bool expand);
    bool setFocus(int elementId);
    bool scroll(int elementId, int horizontalTicks, int verticalTicks);
    bool getText(int elementId, std::string& out) const;
    // Window level helpers.
    bool activateWindow(int elementId);
    bool closeWindow(int elementId);

    // ---- event driven change detection (used by the verifier) ----
    // Subscribes to structure/property changes; events accumulate into a queue
    // that pollEvents() drains. Requires a message pump on the calling thread.
    bool subscribeChanges();
    void unsubscribeChanges();
    struct ChangeEvent {
        int elementId = -1;
        uint32_t eventId = 0;
        std::string propertyName;
        double timestampMs = 0;
    };
    std::vector<ChangeEvent> pollChanges();

    // Focus / foreground helpers (cheap, no tree walk).
    std::string foregroundWindowTitle() const;
    std::string foregroundProcessName() const;
    RectI foregroundWindowBounds() const;

    double lastRefreshMs() const { return lastRefreshMs_; }
    const std::string& lastError() const { return lastError_; }

    // Opaque implementation type (defined in uia_win.cpp). Declared public so
    // file-local helpers can take a reference; the instance stays private.
    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
    std::vector<Element> elements_;
    bool ready_ = false;
    double lastRefreshMs_ = 0;
    mutable std::string lastError_;
};

}  // namespace pc
