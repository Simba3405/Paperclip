// paperclip/src/studio/studio_ui.h
// Internal declarations shared by the Studio implementation files (not public API).
// Holds the cross-panel UI state, colour/format helpers and the small engine
// wrappers the panels use so that no panel talks to the engine unsynchronised.
#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "imgui.h"
#include "paperclip/core/config.h"
#include "paperclip/core/log.h"
#include "paperclip/studio/app.h"
#include "paperclip/vision/elements.h"
#include "paperclip/vision/memory.h"
#include "paperclip/vision/recorder.h"
#include "paperclip/vision/resolver.h"

namespace pc {

// One Studio window per process; every panel shares this state.
struct StudioUiState {
    // ---- canvas view ----
    float zoom = 1.0f;
    ImVec2 pan{0.0f, 0.0f};
    bool viewInitialized = false;
    float canvasW = 0.0f;
    float canvasH = 0.0f;
    ImVec2 canvasOrigin{0.0f, 0.0f};

    // ---- selection / focus ----
    int selectedElementId = -1;
    int selectedOcrLine = -1;
    int hoveredElementId = -1;
    int hoveredOcrLine = -1;
    int focusElementId = -1;      // consumed by the canvas: centre on this element
    RectI focusRect;              // consumed by the canvas: centre on this rect
    bool hasFocusRect = false;
    double flashUntilMs = 0.0;    // highlight the focused thing until this time

    // ---- overlays ----
    bool overlayUia = true;
    bool overlayCv = true;
    bool overlayOcr = true;
    bool overlayGrounding = true;
    bool overlayLabels = true;
    bool showCrosshair = true;
    // Live screen view: off by default (perception snapshots are ~2-10 fps and
    // uploading the 8MB frame every pass is pure waste while the tab is hidden).
    bool showVisionLive = false;
    double liveOverlayBuildMs = 0;    // throttled overlay cache rebuild timestamp

    // ---- grounding playground options (written by the panel, read by the app) ----
    Role groundRoleHint = Role::Unknown;
    int groundMaxResults = 10;
    float groundMinScore = 0.18f;
    bool groundIncludeOcr = true;
    bool groundIncludeCv = true;
    bool groundWantTextInput = false;

    // ---- safety ----
    // Real (non-dry-run) input injection is only allowed when the user ticks the
    // explicit checkbox. Everything else must stay dry-run.
    bool allowRealInput = false;

    // ---- lifecycle ----
    bool quit = false;
    bool perceptionRunning = true;
    bool agentBusy = false;
};

StudioUiState& studioUi();

// Every VisionEngine call is serialised through this mutex: the perception
// worker holds it while it perceives, panel buttons hold it while they act.
std::mutex& studioEngineMutex();

// ---------------------------------------------------------------- helpers ----
ImU32 roleColor(Role role);
ImU32 sourceColor(ElementSource source);
ImU32 levelColor(LogLevel level);

std::string formatRect(const RectI& r);
std::string capsString(uint32_t caps);
std::string clockString(double epochMs);          // "14:03:22.512"
std::string truncateUtf8(const std::string& text, size_t maxChars);
std::string yesNo(bool v);
const char* roleCStr(Role role);
const char* sourceCStr(ElementSource source);

void textColored(ImU32 color, const char* fmt, ...);
void drawKeyValue(const char* key, const std::string& value);
void drawScoreBar(float score, float width);
bool sectionHeader(const char* label, bool open = true);
bool roleCombo(const char* label, Role& role, bool allowAll = true);
bool sourceCombo(const char* label, int& sourceIndex);

// ------------------------------------------------------- engine wrappers ----
struct StudioEngineStatus {
    bool ready = false;
    bool uiaAvailable = false;
    bool ocrAvailable = false;
    std::string captureBackend;
    std::string ocrBackend;
    std::string error;
};

StudioEngineStatus studioEngineStatus(StudioApp& app);

struct StudioActionResult {
    bool ok = false;
    bool dryRun = false;
    std::string message;
};

StudioActionResult studioClickElement(StudioApp& app, int elementId, bool dryRun);
StudioActionResult studioTypeInto(StudioApp& app, const std::string& target,
                                  const std::string& text, bool dryRun);
bool studioRestartEngine(StudioApp& app, std::string* error);
bool studioSaveConfigJson(const Config& config, const std::string& path, std::string* error);
std::string studioConfigJson(const Config& config);

// ------------------------------------------------- app-backed UI helpers ----
// Implemented in app.cpp / view.cpp because they need the DX11 backend.
void studioSetPerceptionPaused(StudioApp& app, bool paused);
void studioRequestGrounding(StudioApp& app, const std::string& query);
bool studioGroundingPending(StudioApp& app);
void studioFitView(StudioApp& app);
bool studioCvEnabled();
void studioSetCvEnabled(bool enabled);
// Upload the live-view texture if enabled and a new snapshot is available.
bool studioMaybeUploadFrame(StudioApp& app);
// True while the Microsoft IME has an uncommitted composition string (so the
// Enter key means "confirm candidate", not "send message").
bool studioImeComposing();
bool studioSaveBackbufferPng(StudioApp& app, const std::string& path, std::string* error);
std::string studioSaveScreenshot(StudioApp& app);
bool studioSaveStatsJson(StudioApp& app, const std::string& path);
std::string studioEngineError(StudioApp& app);

}  // namespace pc
