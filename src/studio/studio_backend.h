// paperclip/src/studio/studio_backend.h
// Private state of the Studio window (DX11 device, ImGui context, perception
// worker). Only src/studio/*.cpp include this header.
#pragma once

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "paperclip/studio/app.h"
#include "paperclip/vision/engine.h"

namespace pc {

struct StudioBackend {
    StudioOptions options;
    StudioApp* app = nullptr;

    // ---- Win32 / DX11 ----
    HWND hwnd = nullptr;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain* swap = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    int width = 0;
    int height = 0;
    bool occluded = false;

    // ---- live frame texture (BGRA/RGBA8 -> SRV) ----
    ID3D11Texture2D* frameTex = nullptr;
    ID3D11ShaderResourceView* frameSrv = nullptr;
    int frameW = 0;
    int frameH = 0;
    bool frameDirty = false;
    uint64_t uploadedSeq = 0;          // screenSeq currently in frameTex
    double lastUploadMs = 0;
    int uploadMaxWidth = 1280;         // preview texture is downscaled (GPU scales up)
    uint64_t overlaySeq = 0;           // seq the cached overlay primitives were built for

    // ---- WM_SIZE debounce ----
    bool pendingResize = false;
    int pendingResizeW = 0;
    int pendingResizeH = 0;
    double resizeRequestedMs = 0;

    // ---- profiling (PC_STUDIO_PROFILE=1 / stats json percentiles) ----
    bool profileEnabled = false;
    bool scrollStress = false;         // PC_STUDIO_SCROLL_STRESS=1 (probe regression)
    bool settingsModalOpen = false;    // PC_STUDIO_SETTINGS=1 (probe screenshot)
    int settingsModalTab = -1;         // PC_STUDIO_SETTINGS_TAB=0..4
    int scrollStressFrame = 0;
    std::vector<float> frameTimes;     // ms, for p50/p95/p99 regression assertions
    double lastFrameWallMs = 0;
    double lastChatDrawMs = 0;
    double lastLiveDrawMs = 0;
    double lastInspectorDrawMs = 0;

    // ---- worker -> UI snapshot hand-off ----
    std::mutex pubMutex;
    std::shared_ptr<Snapshot> latest;
    std::shared_ptr<Snapshot> adopted;
    EngineStats stats;                 // guarded by pubMutex
    uint64_t published = 0;

    // ---- perception worker ----
    std::thread worker;
    std::atomic<bool> stopWorker{false};
    std::atomic<bool> paused{false};
    std::atomic<bool> wantFull{false};
    std::atomic<bool> oneShot{false};
    std::atomic<bool> engineReady{false};
    std::atomic<bool> engineInitDone{false};
    std::atomic<bool> engineRestartRequested{false};
    bool workerRunning = false;
    std::mutex workerDoneMutex;
    std::condition_variable workerDoneCv;
    bool workerDone = false;
    std::string engineError;           // UI thread writes, UI thread reads
    int perceiveIntervalMs = 100;
    double lastFullPerceiveMs = 0;     // worker: last full (UIA+OCR) pass
    bool quit = false;

    // ---- frame loop stats ----
    int frameCount = 0;
    double startMs = 0;
    double lastFrameMs = 0;
    float fps = 60.0f;
    double lastCaptureMs = 0;
    double lastUiaMs = 0;
    double lastCvMs = 0;
    double lastOcrMs = 0;
    double lastTotalMs = 0;
    double lastSnapAtMs = 0;

    // ---- probe mode (env driven, no public API changes) ----
    int autoFrames = 0;
    std::string shotPath;
    int shotFrame = 0;
    std::string statsPath;
    bool shotSaved = false;

    // ---- grounding playground ----
    bool groundDirty = false;

    // ---- probe / demo hooks (env driven) ----
    std::string pendingPanel;          // select this tab on the next frame
    std::string pendingGroundQuery;    // auto-run this grounding query once
    bool groundQueryApplied = false;
    std::string inputText;             // PC_STUDIO_INPUT_TEXT: seed the chat input
    std::string imePreedit;            // IME composition string (UTF-8), drawn near the caret
    // Branding logo decoded from assets/branding/logo.png into a D3D11 SRV.
    void* logoSrv = nullptr;
    int logoWidth = 0;
    int logoHeight = 0;

    // ---- misc ----
    bool initialized = false;
    bool shutDown = false;
    bool windowVisible = true;
    bool hotkeyOk = false;
    bool disableCv = false;  // CV detection kill switch (Settings "启用 CV")
    int screenshotCount = 0;
};

// Backend of the single Studio window of this process (null before initialize).
StudioBackend* studioBackend();

}  // namespace pc
