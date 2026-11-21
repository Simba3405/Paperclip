// paperclip/include/paperclip/studio/app.h
// ImGui Studio application shell. The Studio is the human-facing half of the
// vision engine: live screen view, element overlays, grounding playground,
// agent transcript, recorder/replay and benchmarks.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "paperclip/core/config.h"
#include "paperclip/vision/engine.h"

namespace pc {

struct StudioOptions {
    int width = 1440;
    int height = 900;
    bool borderless = false;
    bool startHidden = false;
    bool captureOnStart = true;
    std::string title = "Paperclip Studio";
    int targetFps = 60;
};

// Panels implemented in src/studio/panel_*.cpp
class StudioPanels {
public:
    virtual ~StudioPanels() = default;
    virtual const char* name() const = 0;
    virtual void draw(class StudioApp& app) = 0;
    virtual bool visible() const { return true; }
    virtual void setVisible(bool visible) { (void)visible; }
};

class StudioApp {
public:
    StudioApp();
    ~StudioApp();
    StudioApp(const StudioApp&) = delete;
    StudioApp& operator=(const StudioApp&) = delete;

    // Creates the window + DX11 device + ImGui context. Returns false on failure.
    bool initialize(const StudioOptions& options = {});
    // Runs the message loop until the window closes. Returns process exit code.
    int run();
    void shutdown();

    // ---- shared state for panels ----
    Config& config() { return config_; }
    VisionEngine& vision() { return *vision_; }
    VisionEngine* visionOrNull() { return vision_.get(); }
    const Snapshot& snapshot() const { return snapshot_; }
    Snapshot& mutableSnapshot() { return snapshot_; }
    void requestPerception(bool full = true);
    void setGroundQuery(const std::string& query);
    const std::string& groundQuery() const { return groundQuery_; }
    GroundResult& groundResult() { return groundResult_; }

    // Shared UI helpers (draw the live screen with overlays).
    void drawScreenView(bool showUia, bool showCv, bool showOcr, float zoom);
    void drawStatusBar();

    // Register/owning panels (created in initialize).
    void addPanel(std::unique_ptr<StudioPanels> panel);
    std::vector<std::unique_ptr<StudioPanels>>& panels() { return panels_; }
    StudioPanels* findPanel(const std::string& name);

    // Native window handle (HWND) for imgui backends.
    void* hwnd() const { return hwnd_; }
    float fps() const { return fps_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    Config config_;
    std::unique_ptr<VisionEngine> vision_;
    Snapshot snapshot_;
    std::string groundQuery_;
    GroundResult groundResult_;
    std::vector<std::unique_ptr<StudioPanels>> panels_;
    void* hwnd_ = nullptr;
    float fps_ = 0;
};

// Factory helpers used by main().
std::unique_ptr<StudioPanels> createElementsPanel();
std::unique_ptr<StudioPanels> createOcrPanel();
std::unique_ptr<StudioPanels> createGroundingPanel();
std::unique_ptr<StudioPanels> createAgentPanel();
std::unique_ptr<StudioPanels> createLogPanel();
std::unique_ptr<StudioPanels> createRecorderPanel();
std::unique_ptr<StudioPanels> createBenchmarkPanel();
std::unique_ptr<StudioPanels> createSettingsPanel();

}  // namespace pc
