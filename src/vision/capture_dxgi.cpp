// paperclip/src/vision/capture_dxgi.cpp
// ScreenCapture: DXGI Desktop Duplication primary backend (GPU duplicate ->
// staging texture -> CPU readback) with a GDI BitBlt fallback. Frames are BGRA8;
// the cursor is composited manually because Desktop Duplication never includes it.

#include "paperclip/vision/capture.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_2.h>
#include <emmintrin.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/platform/screen.h"

namespace pc {
namespace {

template <typename T>
void releaseCom(T*& ptr) {
    if (ptr) {
        ptr->Release();
        ptr = nullptr;
    }
}

std::string hresultText(HRESULT hr) {
    char buf[48];
    snprintf(buf, sizeof(buf), "hr=0x%08lX", (unsigned long)hr);
    return buf;
}

std::string dxgiErrorHint(HRESULT hr) {
    switch ((unsigned long)hr) {
        case (unsigned long)DXGI_ERROR_NOT_CURRENTLY_AVAILABLE:
            return " (no duplication slot: max 4 apps / session busy)";
        case (unsigned long)DXGI_ERROR_UNSUPPORTED:
            return " (unsupported: remote session / session 0 / driver)";
        case (unsigned long)E_ACCESSDENIED:
            return " (access denied: secure desktop or DRM content)";
        case (unsigned long)DXGI_ERROR_SESSION_DISCONNECTED:
            return " (session disconnected)";
        default:
            return std::string();
    }
}

RectI rectFromDxgi(const RECT& r) {
    return RectI(r.left, r.top, r.right - r.left, r.bottom - r.top);
}

// One-pass row copy GPU staging -> tight BGRA8 buffer, forcing alpha to 255.
// SSE2 is baseline on x86_64, so this stays a single read+write pass over the
// frame (the main cost of a 1080p readback is memory bandwidth).
void copyRowsOpaqueBgra(uint8_t* dst, const uint8_t* src, int width, int height, int srcPitch) {
    const int rowBytes = width * 4;
    const int vecBytes = rowBytes & ~15;
    const __m128i alphaMask = _mm_set1_epi32((int)0xFF000000u);
    for (int y = 0; y < height; y++) {
        const uint8_t* s = src + (size_t)y * (size_t)srcPitch;
        uint8_t* d = dst + (size_t)y * (size_t)rowBytes;
        int x = 0;
        for (; x < vecBytes; x += 16) {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s + x));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(d + x), _mm_or_si128(v, alphaMask));
        }
        for (; x < rowBytes; x += 4) {
            uint32_t v = 0;
            memcpy(&v, s + x, 4);
            v |= 0xFF000000u;
            memcpy(d + x, &v, 4);
        }
    }
}

}  // namespace

// ===========================================================================
struct ScreenCapture::Impl {
    // --- DXGI objects ---
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIOutputDuplication* duplication = nullptr;
    ID3D11Texture2D* staging = nullptr;
    int stagingW = 0;
    int stagingH = 0;

    bool usingDxgi = false;
    int outputIndex = -1;
    RectI outputRect;                 // physical desktop rect of captured output
    std::vector<RectI> outputs;       // all attached outputs (desktop coords)

    // --- region fast path (dynamic vision / watch()): copy only the target
    // rectangle into a small staging texture; cost scales with the region.
    // Readback is deferred by one frame: the GPU copy for frame N is mapped
    // non-blocking on the next call, so a grabRegion() call never waits on the
    // GPU (static/scene GPU load makes a blocking Map() take 3-5 ms even for a
    // 320x200 region; deferred readback measures ~0.2-0.5 ms per call).
    static constexpr int kRegionSlots = 2;
    ID3D11Texture2D* regionStaging[kRegionSlots] = {nullptr, nullptr};
    int regionStagingW[kRegionSlots] = {0, 0};
    int regionStagingH[kRegionSlots] = {0, 0};
    std::vector<std::shared_ptr<std::vector<uint8_t>>> regionPool;
    int regionPoolNext = 0;

    bool regionDeferSupported = true;   // false => driver rejected DO_NOT_WAIT
    // Two-slot pending queue: frame N is copied into slot A while frame N-1's
    // copy in slot B is mapped. This keeps every produced frame while a single
    // pending slot would have to drop frames whenever the GPU is a little behind.
    struct PendingRegion {
        bool valid = false;
        RectI rect;
        int w = 0;
        int h = 0;
        double submitMs = 0;
        std::shared_ptr<std::vector<uint8_t>> buffer;
    };
    PendingRegion regionPending[kRegionSlots];
    int pendingCount = 0;

    int oldestPending() const {
        int best = -1;
        double bestMs = 0;
        for (int i = 0; i < kRegionSlots; i++) {
            if (!regionPending[i].valid) continue;
            if (best < 0 || regionPending[i].submitMs < bestMs) {
                best = i;
                bestMs = regionPending[i].submitMs;
            }
        }
        return best;
    }
    void discardPending() {
        for (int i = 0; i < kRegionSlots; i++) {
            regionPending[i].valid = false;
            regionPending[i].buffer.reset();
        }
        pendingCount = 0;
    }

    Frame lastRegionFrame;
    bool haveLastRegion = false;
    RectI lastRegionRect;

    // --- frame buffer pool (avoids a fresh 8 MB allocation every frame) ---
    std::vector<std::shared_ptr<std::vector<uint8_t>>> pool;
    int poolNext = 0;
    Frame lastFrame;
    bool haveLastFrame = false;
    double lastFrameMonoMs = 0;       // nowMs() of the last *real* capture
    uint64_t seq = 0;
    CaptureStats stats;

    // --- cursor composition scratch (64x64 DIB, same trick as the validated
    // spike probe; works for both mask icons and modern alpha icons) ---
    HDC cursorDc = nullptr;
    HBITMAP cursorBitmap = nullptr;
    void* cursorBits = nullptr;

    ~Impl() { releaseAll(); }

    void releaseCursorDib() {
        if (cursorBitmap) {
            DeleteObject(cursorBitmap);
            cursorBitmap = nullptr;
        }
        if (cursorDc) {
            DeleteDC(cursorDc);
            cursorDc = nullptr;
        }
        cursorBits = nullptr;
    }

    void releaseDxgi() {
        releaseCom(duplication);
        releaseCom(staging);
        for (int i = 0; i < kRegionSlots; i++) {
            releaseCom(regionStaging[i]);
            regionStagingW[i] = regionStagingH[i] = 0;
        }
        discardPending();
        stagingW = stagingH = 0;
        releaseCom(adapter);
        releaseCom(context);
        releaseCom(device);
    }

    void releaseAll() {
        releaseDxgi();
        releaseCursorDib();
        outputs.clear();
        pool.clear();
        poolNext = 0;
        regionPool.clear();
        regionPoolNext = 0;
        lastFrame = Frame();
        haveLastFrame = false;
        lastRegionFrame = Frame();
        haveLastRegion = false;
        lastRegionRect = RectI();
        lastFrameMonoMs = 0;
        seq = 0;
        usingDxgi = false;
        outputIndex = -1;
        outputRect = RectI();
        stats = CaptureStats();
    }

    bool initDxgi(ScreenCapture& owner, const CaptureConfig& cfg, std::string& err);
    bool initGdi(const CaptureConfig& cfg, std::string& err);
    bool recreateDuplication(ScreenCapture& owner, std::string& err);
    bool ensureStaging(const D3D11_TEXTURE2D_DESC& td);
    bool ensureRegionStaging(int slot, int w, int h, DXGI_FORMAT format);
    bool finalizePendingRegion(ScreenCapture& owner, Frame& out, bool blocking);
    std::shared_ptr<std::vector<uint8_t>> acquireBuffer(size_t bytes);
    std::shared_ptr<std::vector<uint8_t>> acquireRegionBuffer(size_t bytes);
    void ensureCursorDib();
    void compositeCursor(Image& img, const RectI& origin);
    void noteCapture(double ms, int w, int h);
    // GDI fallback frame: used when Desktop Duplication has no frame yet (static
    // desktop can time out forever on the first AcquireNextFrame) and to keep a
    // stale frame fresh for callers that asked to wait.
    bool gdiRefresh(ScreenCapture& owner);
    bool grab(ScreenCapture& owner, Frame& out, int timeoutMs, bool& changed);
    bool grabDxgi(ScreenCapture& owner, Frame& out, int timeoutMs, bool& changed);
    bool grabGdi(ScreenCapture& owner, Frame& out, int timeoutMs, bool& changed);
};

// ---------------------------------------------------------------- init: DXGI
bool ScreenCapture::Impl::initDxgi(ScreenCapture& owner, const CaptureConfig& cfg, std::string& err) {
    (void)owner;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                  D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3,
                                  D3D_FEATURE_LEVEL_9_2,  D3D_FEATURE_LEVEL_9_1};
    const UINT levelCount = (UINT)(sizeof(levels) / sizeof(levels[0]));
    // DuplicateOutput requires the device to be created with BGRA support.
    const UINT createFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL gotLevel = D3D_FEATURE_LEVEL_11_0;

    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, createFlags, levels,
                                   levelCount, D3D11_SDK_VERSION, &device, &gotLevel, &context);
    if (FAILED(hr)) {
        std::string hwErr = hresultText(hr);
        releaseCom(device);
        releaseCom(context);
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, createFlags, levels, levelCount,
                               D3D11_SDK_VERSION, &device, &gotLevel, &context);
        if (FAILED(hr)) {
            err = "D3D11CreateDevice failed (hw " + hwErr + ", warp " + hresultText(hr) + ")";
            return false;
        }
        PC_LOGW("vision", "DXGI: hardware D3D11 device unavailable (%s), using WARP", hwErr.c_str());
    }

    IDXGIDevice* dxgiDevice = nullptr;
    hr = device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDevice);
    if (FAILED(hr) || !dxgiDevice) {
        err = "QueryInterface(IDXGIDevice) failed " + hresultText(hr);
        return false;
    }
    hr = dxgiDevice->GetAdapter(&adapter);
    dxgiDevice->Release();
    if (FAILED(hr) || !adapter) {
        err = "IDXGIDevice::GetAdapter failed " + hresultText(hr);
        return false;
    }

    outputs.clear();
    for (UINT i = 0;; i++) {
        IDXGIOutput* output = nullptr;
        HRESULT e = adapter->EnumOutputs(i, &output);
        if (e == DXGI_ERROR_NOT_FOUND || FAILED(e) || !output) break;
        DXGI_OUTPUT_DESC od{};
        if (SUCCEEDED(output->GetDesc(&od))) {
            outputs.push_back(rectFromDxgi(od.DesktopCoordinates));
        }
        output->Release();
    }
    if (outputs.empty()) {
        err = "no DXGI outputs attached to adapter";
        return false;
    }

    int chosen = cfg.outputIndex;
    if (chosen < 0) {
        // -1 == primary. Virtual desktop puts the primary output at (0,0).
        RectI primary = platform::primaryMonitorBounds();
        chosen = 0;
        for (size_t i = 0; i < outputs.size(); i++) {
            if (outputs[i] == primary) {
                chosen = (int)i;
                break;
            }
        }
        for (size_t i = 0; i < outputs.size(); i++) {
            if (outputs[i].contains(PointI(0, 0))) {
                chosen = (int)i;
                break;
            }
        }
    }
    if (chosen < 0 || chosen >= (int)outputs.size()) {
        err = "outputIndex " + std::to_string(cfg.outputIndex) + " out of range (" +
              std::to_string(outputs.size()) + " outputs)";
        return false;
    }

    IDXGIOutput* output = nullptr;
    hr = adapter->EnumOutputs((UINT)chosen, &output);
    if (FAILED(hr) || !output) {
        err = "EnumOutputs(" + std::to_string(chosen) + ") failed " + hresultText(hr);
        return false;
    }
    DXGI_OUTPUT_DESC od{};
    if (SUCCEEDED(output->GetDesc(&od))) {
        outputRect = rectFromDxgi(od.DesktopCoordinates);
        if (!od.AttachedToDesktop) {
            PC_LOGW("vision", "DXGI output %d reports AttachedToDesktop=false", chosen);
        }
    }
    IDXGIOutput1* output1 = nullptr;
    hr = output->QueryInterface(__uuidof(IDXGIOutput1), (void**)&output1);
    output->Release();
    if (FAILED(hr) || !output1) {
        err = "IDXGIOutput1 unavailable " + hresultText(hr);
        return false;
    }
    hr = output1->DuplicateOutput(device, &duplication);
    output1->Release();
    if (FAILED(hr) || !duplication) {
        err = "DuplicateOutput failed " + hresultText(hr) + dxgiErrorHint(hr);
        return false;
    }
    outputIndex = chosen;
    return true;
}

// ---------------------------------------------------------------- init: GDI
bool ScreenCapture::Impl::initGdi(const CaptureConfig& cfg, std::string& err) {
    std::vector<platform::MonitorInfo> mons = platform::monitors();
    outputs.clear();
    for (const auto& m : mons) outputs.push_back(m.desktopBounds);
    if (outputs.empty()) {
        err = "no monitors reported by EnumDisplayMonitors";
        return false;
    }
    // monitors() is sorted primary-first, so -1 resolves to index 0.
    int chosen = cfg.outputIndex < 0 ? 0 : cfg.outputIndex;
    if (chosen >= (int)outputs.size()) {
        err = "outputIndex " + std::to_string(cfg.outputIndex) + " out of range (GDI backend, " +
              std::to_string(outputs.size()) + " monitors)";
        return false;
    }
    outputIndex = chosen;
    outputRect = outputs[(size_t)chosen];
    if (outputRect.empty()) {
        err = "selected monitor has empty bounds";
        return false;
    }
    return true;
}

bool ScreenCapture::Impl::recreateDuplication(ScreenCapture& owner, std::string& err) {
    releaseCom(duplication);
    releaseCom(staging);
    for (int i = 0; i < kRegionSlots; i++) {
        releaseCom(regionStaging[i]);
        regionStagingW[i] = regionStagingH[i] = 0;
    }
    discardPending();
    stagingW = stagingH = 0;
    pool.clear();
    poolNext = 0;
    regionPool.clear();
    regionPoolNext = 0;
    lastFrame = Frame();
    haveLastFrame = false;
    lastRegionFrame = Frame();
    haveLastRegion = false;
    lastRegionRect = RectI();

    if (!adapter) {
        err = "DXGI adapter already released";
        return false;
    }
    IDXGIOutput* output = nullptr;
    HRESULT hr = adapter->EnumOutputs((UINT)outputIndex, &output);
    if (FAILED(hr) || !output) {
        err = "re-EnumOutputs failed " + hresultText(hr);
        return false;
    }
    DXGI_OUTPUT_DESC od{};
    if (SUCCEEDED(output->GetDesc(&od))) {
        outputRect = rectFromDxgi(od.DesktopCoordinates);
        owner.desktopBounds_ = outputRect;
    }
    IDXGIOutput1* output1 = nullptr;
    hr = output->QueryInterface(__uuidof(IDXGIOutput1), (void**)&output1);
    output->Release();
    if (FAILED(hr) || !output1) {
        err = "IDXGIOutput1 unavailable on recreate " + hresultText(hr);
        return false;
    }
    hr = output1->DuplicateOutput(device, &duplication);
    output1->Release();
    if (FAILED(hr) || !duplication) {
        err = "DuplicateOutput failed on recreate " + hresultText(hr) + dxgiErrorHint(hr);
        return false;
    }
    return true;
}

bool ScreenCapture::Impl::ensureStaging(const D3D11_TEXTURE2D_DESC& td) {
    const int w = (int)td.Width;
    const int h = (int)td.Height;
    if (staging && stagingW == w && stagingH == h) return true;
    releaseCom(staging);
    stagingW = stagingH = 0;
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = td.Width;
    sd.Height = td.Height;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = td.Format;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    HRESULT hr = device->CreateTexture2D(&sd, nullptr, &staging);
    if (FAILED(hr)) {
        PC_LOGE("vision", "CreateTexture2D(staging) %dx%d failed %s", w, h, hresultText(hr).c_str());
        return false;
    }
    stagingW = w;
    stagingH = h;
    return true;
}

std::shared_ptr<std::vector<uint8_t>> ScreenCapture::Impl::acquireBuffer(size_t bytes) {
    if (bytes == 0) return nullptr;
    if (!pool.empty()) {
        const size_t n = pool.size();
        for (size_t k = 0; k < n; k++) {
            const size_t idx = (size_t)(poolNext + (int)k) % n;
            auto& candidate = pool[idx];
            // refcount 1 = only the pool itself, 2 = pool + lastFrame. Anything
            // higher means a caller still holds the pixels, so do not overwrite.
            if (candidate && candidate.use_count() <= 2 && candidate->size() == bytes) {
                poolNext = (int)((idx + 1) % n);
                return candidate;
            }
        }
    }
    auto buffer = std::make_shared<std::vector<uint8_t>>(bytes);
    if (pool.size() < 4) {
        pool.push_back(buffer);
    }
    return buffer;
}

// Small staging texture sized exactly to the requested region. Created once per
// region size and reused, so the steady-state fast path allocates nothing.
bool ScreenCapture::Impl::ensureRegionStaging(int slot, int w, int h, DXGI_FORMAT format) {
    if (slot < 0 || slot >= kRegionSlots) return false;
    if (w <= 0 || h <= 0) return false;
    if (regionStaging[slot] && regionStagingW[slot] == w && regionStagingH[slot] == h) return true;
    releaseCom(regionStaging[slot]);
    regionStagingW[slot] = regionStagingH[slot] = 0;
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = (UINT)w;
    sd.Height = (UINT)h;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = format;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    HRESULT hr = device->CreateTexture2D(&sd, nullptr, &regionStaging[slot]);
    if (FAILED(hr)) {
        PC_LOGE("vision", "CreateTexture2D(region staging[%d]) %dx%d failed %s", slot, w, h,
                hresultText(hr).c_str());
        return false;
    }
    regionStagingW[slot] = w;
    regionStagingH[slot] = h;
    return true;
}

// Turn the pending (previous frame) GPU copy into a CPU Frame. Non-blocking in
// the steady state: if the GPU copy is not finished yet, returns false and the
// caller serves the cached frame instead of stalling.
bool ScreenCapture::Impl::finalizePendingRegion(ScreenCapture& owner, Frame& out, bool blocking) {
    const int slot = oldestPending();
    if (slot < 0) return false;
    PendingRegion& pending = regionPending[slot];
    if (!pending.buffer || pending.w <= 0 || pending.h <= 0) {
        pending.valid = false;
        if (pendingCount > 0) pendingCount--;
        return false;
    }
    D3D11_MAPPED_SUBRESOURCE map{};
    UINT flags = (blocking || !regionDeferSupported) ? 0u : (UINT)D3D11_MAP_FLAG_DO_NOT_WAIT;
    HRESULT hr = context->Map(regionStaging[slot], 0, D3D11_MAP_READ, flags, &map);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return false;
    if (FAILED(hr) && !blocking && hr == E_INVALIDARG) {
        // Driver does not support DO_NOT_WAIT: fall back to blocking maps.
        regionDeferSupported = false;
        hr = context->Map(regionStaging[slot], 0, D3D11_MAP_READ, 0, &map);
    }
    if (FAILED(hr)) {
        pending.valid = false;
        pending.buffer.reset();
        if (pendingCount > 0) pendingCount--;
        owner.lastError_ = "Map(region staging) failed " + hresultText(hr);
        return false;
    }
    copyRowsOpaqueBgra(pending.buffer->data(), (const uint8_t*)map.pData, pending.w, pending.h,
                       (int)map.RowPitch);
    context->Unmap(regionStaging[slot], 0);

    Frame frame;
    frame.image = Image::wrap(pending.buffer, pending.w, pending.h, PixelFormat::BGRA8,
                              pending.w * 4);
    frame.screenOrigin = pending.rect;
    platform::CursorState cs = platform::cursorState();
    frame.cursor = cs.screenPos;
    frame.cursorVisible = false;   // never composited in the fast region path
    frame.seq = ++seq;
    frame.timestampMs = wallClockMs();
    frame.image.setId(frame.seq);
    frame.image.setTimestampMs(frame.timestampMs);
    // Time from "GPU copy submitted" to "pixels ready" (pipeline latency).
    frame.captureMs = nowMs() - pending.submitMs;

    pending.valid = false;
    pending.buffer.reset();
    if (pendingCount > 0) pendingCount--;
    lastRegionFrame = frame;
    haveLastRegion = true;
    lastRegionRect = frame.screenOrigin;
    out = frame;
    return true;
}

std::shared_ptr<std::vector<uint8_t>> ScreenCapture::Impl::acquireRegionBuffer(size_t bytes) {
    if (bytes == 0) return nullptr;
    if (!regionPool.empty()) {
        const size_t n = regionPool.size();
        for (size_t k = 0; k < n; k++) {
            const size_t idx = (size_t)(regionPoolNext + (int)k) % n;
            auto& candidate = regionPool[idx];
            if (candidate && candidate.use_count() <= 2 && candidate->size() == bytes) {
                regionPoolNext = (int)((idx + 1) % n);
                return candidate;
            }
        }
    }
    auto buffer = std::make_shared<std::vector<uint8_t>>(bytes);
    if (regionPool.size() < 4) regionPool.push_back(buffer);
    return buffer;
}

void ScreenCapture::Impl::ensureCursorDib() {
    if (cursorDc && cursorBitmap && cursorBits) return;
    releaseCursorDib();
    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return;
    cursorDc = CreateCompatibleDC(screenDc);
    if (cursorDc) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = 64;
        bi.bmiHeader.biHeight = -64;   // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        cursorBitmap = CreateDIBSection(cursorDc, &bi, DIB_RGB_COLORS, &cursorBits, nullptr, 0);
    }
    ReleaseDC(nullptr, screenDc);
    if (!cursorDc || !cursorBitmap || !cursorBits) releaseCursorDib();
}

void ScreenCapture::Impl::compositeCursor(Image& img, const RectI& origin) {
    if (img.empty() || img.format() != PixelFormat::BGRA8) return;
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;

    ICONINFO ii{};
    if (!GetIconInfo(ci.hCursor, &ii)) return;

    ensureCursorDib();
    if (!cursorDc || !cursorBitmap || !cursorBits) {
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        return;
    }
    const int kBox = 64;
    memset(cursorBits, 0, (size_t)kBox * kBox * 4);
    HGDIOBJ oldBmp = SelectObject(cursorDc, cursorBitmap);
    DrawIconEx(cursorDc, 0, 0, ci.hCursor, kBox, kBox, 0, nullptr, DI_NORMAL);
    SelectObject(cursorDc, oldBmp);

    const int imgW = img.width();
    const int imgH = img.height();
    const int cx = ci.ptScreenPos.x - (int)ii.xHotspot - origin.x;
    const int cy = ci.ptScreenPos.y - (int)ii.yHotspot - origin.y;
    if (cx < imgW && cy < imgH && cx + kBox > 0 && cy + kBox > 0) {
        const uint8_t* src = (const uint8_t*)cursorBits;
        const int stride = img.stride();
        uint8_t* base = img.pixels();
        for (int y = 0; y < kBox; y++) {
            const int sy = cy + y;
            if (sy < 0 || sy >= imgH) continue;
            uint8_t* dstRow = base + (size_t)sy * stride;
            for (int x = 0; x < kBox; x++) {
                const int sx = cx + x;
                if (sx < 0 || sx >= imgW) continue;
                const uint8_t* s = src + ((size_t)y * kBox + x) * 4;
                const int a = s[3];
                if (a == 0) continue;
                uint8_t* d = dstRow + (size_t)sx * 4;
                d[0] = (uint8_t)((s[0] * a + d[0] * (255 - a)) / 255);
                d[1] = (uint8_t)((s[1] * a + d[1] * (255 - a)) / 255);
                d[2] = (uint8_t)((s[2] * a + d[2] * (255 - a)) / 255);
                d[3] = 255;
            }
        }
    }
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
}

void ScreenCapture::Impl::noteCapture(double ms, int w, int h) {
    stats.frames++;
    stats.lastCaptureMs = ms;
    if (stats.frames == 1) {
        stats.avgCaptureMs = ms;
    } else {
        stats.avgCaptureMs += (ms - stats.avgCaptureMs) / (double)stats.frames;
    }
    if (ms > stats.maxCaptureMs) stats.maxCaptureMs = ms;
    stats.width = w;
    stats.height = h;
}

// ---------------------------------------------------------------- grabbing
bool ScreenCapture::Impl::grab(ScreenCapture& owner, Frame& out, int timeoutMs, bool& changed) {
    changed = false;
    if (usingDxgi) return grabDxgi(owner, out, timeoutMs, changed);
    return grabGdi(owner, out, timeoutMs, changed);
}

bool ScreenCapture::Impl::grabDxgi(ScreenCapture& owner, Frame& out, int timeoutMs, bool& changed) {
    if (!duplication || !device || !context) {
        owner.lastError_ = "DXGI duplication not initialized";
        return false;
    }
    const UINT acquireTimeout = timeoutMs > 0 ? (UINT)timeoutMs : 0;
    DXGI_OUTDUPL_FRAME_INFO info{};
    IDXGIResource* resource = nullptr;
    const double t0 = nowMs();

    // First frame: don't burn the caller's whole timeout on a desktop that may
    // be static (Desktop Duplication can time out forever). Keep the DXGI probe
    // short; the GDI bootstrap below delivers an immediate first frame.
    UINT probeTimeout = acquireTimeout;
    if (!haveLastFrame && probeTimeout > 50) probeTimeout = 50;

    HRESULT hr = duplication->AcquireNextFrame(probeTimeout, &info, &resource);
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        PC_LOGW("vision", "DXGI duplication access lost (display change?), recreating");
        std::string err;
        haveLastFrame = false;
        lastFrame = Frame();
        if (!recreateDuplication(owner, err)) {
            owner.lastError_ = err;
            PC_LOGE("vision", "%s", err.c_str());
            return false;
        }
        hr = duplication->AcquireNextFrame(probeTimeout, &info, &resource);
    }

    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        stats.timeouts++;
        stats.lastCaptureMs = 0;
        const double now = nowMs();
        // (1) First frame on a static desktop: Desktop Duplication can keep
        // timing out until something changes. Fall back to GDI once so callers
        // (vision engine, benchmark, Studio) always get an initial frame.
        if (!haveLastFrame) {
            if (gdiRefresh(owner)) {
                out = lastFrame;
                changed = true;
                return true;
            }
            owner.lastError_ = "DXGI: timeout waiting for the first frame (GDI fallback failed)";
            return false;
        }
        // (2) Keep-alive: a very stale frame is useless for callers that asked
        // to wait for freshness (screenshot -> multimodal model, Studio preview).
        // Best effort; if GDI fails we still return the cached frame.
        if (timeoutMs > 0 && (now - lastFrameMonoMs) > 350.0) {
            if (!gdiRefresh(owner)) {
                PC_LOGW("vision", "DXGI stale-frame GDI refresh failed: %s", owner.lastError_.c_str());
            }
        }
        // Nothing changed on screen: hand back the previous frame by reference
        // (no copy, caller can compare seq to detect a stale frame).
        out = lastFrame;
        return true;
    }
    if (FAILED(hr) || !resource) {
        owner.lastError_ = "AcquireNextFrame failed " + hresultText(hr);
        PC_LOGE("vision", "%s", owner.lastError_.c_str());
        return false;
    }

    ID3D11Texture2D* texture = nullptr;
    HRESULT qhr = resource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&texture);
    resource->Release();
    if (FAILED(qhr) || !texture) {
        duplication->ReleaseFrame();
        owner.lastError_ = "IDXGIResource -> ID3D11Texture2D failed " + hresultText(qhr);
        return false;
    }
    D3D11_TEXTURE2D_DESC td{};
    texture->GetDesc(&td);
    if (!ensureStaging(td)) {
        texture->Release();
        duplication->ReleaseFrame();
        owner.lastError_ = "failed to create staging texture";
        return false;
    }
    context->CopyResource(staging, texture);

    const int w = (int)td.Width;
    const int h = (int)td.Height;
    if (w <= 0 || h <= 0) {
        texture->Release();
        duplication->ReleaseFrame();
        owner.lastError_ = "invalid DXGI frame size";
        return false;
    }
    const size_t bytes = (size_t)w * (size_t)h * 4;
    std::shared_ptr<std::vector<uint8_t>> buffer = acquireBuffer(bytes);
    if (!buffer) {
        texture->Release();
        duplication->ReleaseFrame();
        owner.lastError_ = "frame buffer allocation failed";
        return false;
    }

    // Keep the duplicated frame held until the readback completed: releasing it
    // before Map() makes the driver stall on the queued GPU copy.
    D3D11_MAPPED_SUBRESOURCE map{};
    hr = context->Map(staging, 0, D3D11_MAP_READ, 0, &map);
    if (FAILED(hr)) {
        texture->Release();
        duplication->ReleaseFrame();
        owner.lastError_ = "Map(staging) failed " + hresultText(hr);
        PC_LOGE("vision", "%s", owner.lastError_.c_str());
        return false;
    }
    copyRowsOpaqueBgra(buffer->data(), (const uint8_t*)map.pData, w, h, (int)map.RowPitch);
    context->Unmap(staging, 0);
    texture->Release();
    duplication->ReleaseFrame();

    Image image = Image::wrap(buffer, w, h, PixelFormat::BGRA8, w * 4);
    if (owner.config_.includeCursor) compositeCursor(image, outputRect);
    if (owner.config_.maxWidth > 0 && image.width() > owner.config_.maxWidth) {
        Image scaled = image.scaledToWidth(owner.config_.maxWidth);
        if (!scaled.empty()) image = std::move(scaled);
    }

    Frame frame;
    frame.image = std::move(image);
    frame.screenOrigin = outputRect;
    platform::CursorState cs = platform::cursorState();
    frame.cursor = cs.screenPos;
    frame.cursorVisible = cs.visible;
    frame.seq = ++seq;
    frame.captureMs = nowMs() - t0;
    frame.timestampMs = wallClockMs();
    frame.image.setId(frame.seq);
    frame.image.setTimestampMs(frame.timestampMs);
    noteCapture(frame.captureMs, frame.image.width(), frame.image.height());

    lastFrame = frame;
    haveLastFrame = true;
    lastFrameMonoMs = nowMs();
    out = frame;
    changed = true;
    return true;
}

bool ScreenCapture::Impl::grabGdi(ScreenCapture& owner, Frame& out, int timeoutMs, bool& changed) {
    (void)timeoutMs;   // GDI has no change notification; every call re-captures.
    changed = false;
    const double t0 = nowMs();
    Image image = platform::captureGdi(outputRect);
    if (image.empty()) {
        owner.lastError_ = "GDI captureGdi failed";
        return false;
    }
    if (owner.config_.maxWidth > 0 && image.width() > owner.config_.maxWidth) {
        Image scaled = image.scaledToWidth(owner.config_.maxWidth);
        if (!scaled.empty()) image = std::move(scaled);
    }
    Frame frame;
    frame.image = std::move(image);
    frame.screenOrigin = outputRect;
    platform::CursorState cs = platform::cursorState();
    frame.cursor = cs.screenPos;
    frame.cursorVisible = cs.visible;
    frame.seq = ++seq;
    frame.captureMs = nowMs() - t0;
    frame.timestampMs = wallClockMs();
    frame.image.setId(frame.seq);
    frame.image.setTimestampMs(frame.timestampMs);
    noteCapture(frame.captureMs, frame.image.width(), frame.image.height());

    lastFrame = frame;
    haveLastFrame = true;
    lastFrameMonoMs = nowMs();
    out = frame;
    changed = true;
    return true;
}

bool ScreenCapture::Impl::gdiRefresh(ScreenCapture& owner) {
    const double t0 = nowMs();
    Image image = platform::captureGdi(outputRect);
    if (image.empty()) {
        owner.lastError_ = "GDI fallback frame capture failed";
        return false;
    }
    if (owner.config_.maxWidth > 0 && image.width() > owner.config_.maxWidth) {
        Image scaled = image.scaledToWidth(owner.config_.maxWidth);
        if (!scaled.empty()) image = std::move(scaled);
    }
    Frame frame;
    frame.image = std::move(image);
    frame.screenOrigin = outputRect;
    platform::CursorState cs = platform::cursorState();
    frame.cursor = cs.screenPos;
    frame.cursorVisible = cs.visible;
    frame.seq = ++seq;
    frame.captureMs = nowMs() - t0;
    frame.timestampMs = wallClockMs();
    frame.image.setId(frame.seq);
    frame.image.setTimestampMs(frame.timestampMs);
    noteCapture(frame.captureMs, frame.image.width(), frame.image.height());

    lastFrame = frame;
    haveLastFrame = true;
    lastFrameMonoMs = nowMs();
    return true;
}

// ===========================================================================
ScreenCapture::ScreenCapture() : impl_(new Impl()) {}

ScreenCapture::~ScreenCapture() { shutdown(); }

bool ScreenCapture::initialize(const CaptureConfig& config) {
    shutdown();
    config_ = config;
    lastError_.clear();
    // Capture must see physical pixels; idempotent and harmless if the host
    // already opted into DPI awareness.
    platform::enableDpiAwareness();

    const bool tryDxgi = config.backend != CaptureBackend::Gdi;
    if (tryDxgi) {
        std::string err;
        if (impl_->initDxgi(*this, config, err)) {
            impl_->usingDxgi = true;
            ready_ = true;
            desktopBounds_ = impl_->outputRect;
            impl_->stats.usingDxgi = true;
            impl_->stats.backendName = "dxgi";
            impl_->stats.width = impl_->outputRect.w;
            impl_->stats.height = impl_->outputRect.h;
            PC_LOGI("vision", "ScreenCapture: DXGI output %d, %dx%d at (%d,%d), cursor=%d",
                    impl_->outputIndex, impl_->outputRect.w, impl_->outputRect.h,
                    impl_->outputRect.x, impl_->outputRect.y, (int)config_.includeCursor);
            return true;
        }
        impl_->releaseDxgi();
        lastError_ = err;
        PC_LOGW("vision", "DXGI capture unavailable: %s", err.c_str());
        if (config.backend == CaptureBackend::Dxgi) {
            ready_ = false;
            return false;
        }
    }

    std::string err;
    if (!impl_->initGdi(config, err)) {
        lastError_ = err;
        ready_ = false;
        PC_LOGE("vision", "ScreenCapture: GDI fallback unavailable: %s", err.c_str());
        return false;
    }
    impl_->usingDxgi = false;
    ready_ = true;
    desktopBounds_ = impl_->outputRect;
    impl_->stats.usingDxgi = false;
    impl_->stats.backendName = "gdi";
    impl_->stats.width = impl_->outputRect.w;
    impl_->stats.height = impl_->outputRect.h;
    PC_LOGI("vision", "ScreenCapture: GDI fallback, %dx%d at (%d,%d)", impl_->outputRect.w,
            impl_->outputRect.h, impl_->outputRect.x, impl_->outputRect.y);
    return true;
}

void ScreenCapture::shutdown() {
    if (impl_) impl_->releaseAll();
    ready_ = false;
    desktopBounds_ = RectI();
}

bool ScreenCapture::grab(Frame& out, int timeoutMs) {
    if (!impl_ || !ready_) {
        lastError_ = "capture not initialized";
        return false;
    }
    bool changed = false;
    return impl_->grab(*this, out, timeoutMs, changed);
}

bool ScreenCapture::waitForChange(Frame& out, int timeoutMs) {
    if (!impl_ || !ready_) {
        lastError_ = "capture not initialized";
        return false;
    }
    bool changed = false;
    if (!impl_->grab(*this, out, timeoutMs, changed)) return false;
    return changed;
}

bool ScreenCapture::grabRegion(Frame& out, const RectI& screenRect, int timeoutMs) {
    if (!impl_ || !ready_) {
        lastError_ = "capture not initialized";
        return false;
    }
    if (screenRect.empty()) return grab(out, timeoutMs);

    // GDI backend: BitBlt only the requested rectangle (naturally cheap).
    if (!impl_->usingDxgi) {
        RectI clipped = screenRect.intersect(impl_->outputRect);
        if (clipped.empty()) {
            lastError_ = "requested region is outside the captured output";
            return false;
        }
        const double t0 = nowMs();
        Image image = platform::captureGdi(clipped);
        if (image.empty()) {
            lastError_ = "GDI region capture failed";
            return false;
        }
        if (config_.maxWidth > 0 && image.width() > config_.maxWidth) {
            Image scaled = image.scaledToWidth(config_.maxWidth);
            if (!scaled.empty()) image = std::move(scaled);
        }
        Frame frame;
        frame.image = std::move(image);
        frame.screenOrigin = clipped;
        platform::CursorState cs = platform::cursorState();
        frame.cursor = cs.screenPos;
        frame.cursorVisible = cs.visible;
        frame.seq = ++impl_->seq;
        frame.captureMs = nowMs() - t0;
        frame.timestampMs = wallClockMs();
        frame.image.setId(frame.seq);
        frame.image.setTimestampMs(frame.timestampMs);
        impl_->noteCapture(frame.captureMs, frame.image.width(), frame.image.height());
        impl_->lastFrame = frame;
        impl_->haveLastFrame = true;
        out = frame;
        return true;
    }

    // ---- DXGI region fast path (deferred readback) ----
    // 1) finalize the previous frame's GPU copy if it is ready (never blocks);
    // 2) acquire the newest desktop frame and queue a region copy that the next
    //    call will map. The caller gets a valid frame on every call while the
    //    per-call CPU cost stays tiny even when the GPU is busy. A blocking
    //    Map() of a 320x200 region measures 3-5 ms under desktop animation load,
    //    which is what made this path miss its latency target.
    // Cursor compositing is intentionally skipped: motion analysis must not see
    // the mouse as content.
    RectI wanted = screenRect.intersect(impl_->outputRect);
    if (wanted.empty()) {
        lastError_ = "requested region is outside the captured output";
        return false;
    }
    if (!impl_->duplication || !impl_->context) {
        lastError_ = "DXGI duplication not initialized";
        return false;
    }
    const int localX = wanted.x - impl_->outputRect.x;
    const int localY = wanted.y - impl_->outputRect.y;
    const int rw = wanted.w;
    const int rh = wanted.h;
    const double callStart = nowMs();

    // GDI bootstrap helper: used only when no usable cached pixels exist for the
    // requested rectangle (first call of a new region / static desktop).
    auto deliverGdiBootstrap = [&]() -> bool {
        Image bootstrap = platform::captureGdi(wanted);
        if (bootstrap.empty()) return false;
        if (config_.maxWidth > 0 && bootstrap.width() > config_.maxWidth) {
            Image scaled = bootstrap.scaledToWidth(config_.maxWidth);
            if (!scaled.empty()) bootstrap = std::move(scaled);
        }
        Frame frame;
        frame.image = std::move(bootstrap);
        frame.screenOrigin = wanted;
        platform::CursorState cs = platform::cursorState();
        frame.cursor = cs.screenPos;
        frame.cursorVisible = false;
        frame.seq = ++impl_->seq;
        frame.captureMs = nowMs() - callStart;
        frame.timestampMs = wallClockMs();
        frame.image.setId(frame.seq);
        frame.image.setTimestampMs(frame.timestampMs);
        impl_->noteCapture(frame.captureMs, frame.image.width(), frame.image.height());
        impl_->lastRegionFrame = frame;
        impl_->haveLastRegion = true;
        impl_->lastRegionRect = wanted;
        out = frame;
        return true;
    };

    // 1) Finish the previous frame's readback if the GPU copy has completed.
    //    A pending copy belongs to one rectangle; when the caller asks for a
    //    different rectangle, finish (discard) it so a staging slot is free.
    Frame produced;
    bool hasProduced = false;
    // Any queued readback for a different rectangle is useless for this call.
    for (int i = 0; i < Impl::kRegionSlots; i++) {
        if (impl_->regionPending[i].valid && !(impl_->regionPending[i].rect == wanted)) {
            impl_->discardPending();
            break;
        }
    }
    if (impl_->pendingCount > 0) {
        if (impl_->finalizePendingRegion(*this, produced, false)) hasProduced = true;
    }

    // 2) Acquire the newest desktop frame and queue a region-sized GPU copy.
    const UINT acquireTimeout = timeoutMs > 0 ? (UINT)timeoutMs : 0;
    DXGI_OUTDUPL_FRAME_INFO info{};
    IDXGIResource* resource = nullptr;
    HRESULT hr = impl_->duplication->AcquireNextFrame(acquireTimeout, &info, &resource);
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        PC_LOGW("vision", "DXGI region: duplication access lost, recreating");
        std::string err;
        impl_->discardPending();
        impl_->haveLastFrame = false;
        impl_->lastFrame = Frame();
        impl_->haveLastRegion = false;
        impl_->lastRegionFrame = Frame();
        if (!impl_->recreateDuplication(*this, err)) {
            lastError_ = err;
            return false;
        }
        hr = impl_->duplication->AcquireNextFrame(acquireTimeout, &info, &resource);
    }
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        impl_->stats.timeouts++;
        impl_->stats.lastCaptureMs = 0;
        // No new desktop change: never sleep/retry, serve what we already have.
        if (hasProduced) {
            produced.captureMs = nowMs() - callStart;
            impl_->noteCapture(produced.captureMs, produced.image.width(),
                               produced.image.height());
            out = produced;
            return true;
        }
        if (impl_->haveLastRegion && impl_->lastRegionRect == wanted) {
            Frame cached = impl_->lastRegionFrame;
            cached.captureMs = 0;
            out = cached;
            return true;
        }
        if (impl_->haveLastFrame) {
            const Frame& full = impl_->lastFrame;
            const RectI capRect = full.screenOrigin;
            if (capRect.w > 0 && capRect.h > 0) {
                const double sx = (double)full.image.width() / (double)capRect.w;
                const double sy = (double)full.image.height() / (double)capRect.h;
                RectI imageRect((int)std::lround((wanted.x - capRect.x) * sx),
                                (int)std::lround((wanted.y - capRect.y) * sy),
                                (int)std::lround(wanted.w * sx), (int)std::lround(wanted.h * sy));
                imageRect = imageRect.intersect(full.image.bounds());
                if (!imageRect.empty()) {
                    Frame frame;
                    frame.image = full.image.crop(imageRect);
                    frame.screenOrigin = wanted;
                    frame.cursor = full.cursor;
                    frame.cursorVisible = full.cursorVisible;
                    frame.seq = full.seq;
                    frame.captureMs = 0;   // served from cache
                    frame.timestampMs = full.timestampMs;
                    out = frame;
                    return true;
                }
            }
        }
        // First call on a static desktop: GDI bootstrap so callers get pixels.
        if (deliverGdiBootstrap()) return true;
        lastError_ = "DXGI region timeout and GDI bootstrap failed";
        return false;
    }
    if (FAILED(hr) || !resource) {
        lastError_ = "AcquireNextFrame failed " + hresultText(hr);
        PC_LOGE("vision", "%s", lastError_.c_str());
        return false;
    }

    ID3D11Texture2D* texture = nullptr;
    HRESULT qhr = resource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&texture);
    resource->Release();
    if (FAILED(qhr) || !texture) {
        impl_->duplication->ReleaseFrame();
        lastError_ = "IDXGIResource -> ID3D11Texture2D failed " + hresultText(qhr);
        return false;
    }
    D3D11_TEXTURE2D_DESC td{};
    texture->GetDesc(&td);
    if (localX < 0 || localY < 0 || localX + rw > (int)td.Width || localY + rh > (int)td.Height) {
        texture->Release();
        impl_->duplication->ReleaseFrame();
        lastError_ = "requested region is outside the DXGI frame";
        return false;
    }
    // Pick a free staging slot. With two slots, the previous frame's copy can be
    // mapped while the new one is in flight; only when the GPU is two frames
    // behind do we drop this frame instead of stalling (rare).
    int slot = -1;
    for (int i = 0; i < Impl::kRegionSlots; i++) {
        if (!impl_->regionPending[i].valid) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        texture->Release();
        impl_->duplication->ReleaseFrame();
        if (hasProduced) {
            produced.captureMs = nowMs() - callStart;
            impl_->noteCapture(produced.captureMs, produced.image.width(),
                               produced.image.height());
            impl_->lastRegionFrame = produced;
            impl_->haveLastRegion = true;
            impl_->lastRegionRect = wanted;
            out = produced;
            return true;
        }
        if (impl_->haveLastRegion && impl_->lastRegionRect == wanted) {
            Frame cached = impl_->lastRegionFrame;
            cached.captureMs = nowMs() - callStart;
            out = cached;
            return true;
        }
        if (deliverGdiBootstrap()) return true;
        lastError_ = "region pipeline stalled";
        return false;
    }
    if (!impl_->ensureRegionStaging(slot, rw, rh, td.Format)) {
        texture->Release();
        impl_->duplication->ReleaseFrame();
        lastError_ = "failed to create region staging texture";
        return false;
    }
    D3D11_BOX box{};
    box.left = (UINT)localX;
    box.top = (UINT)localY;
    box.front = 0;
    box.right = (UINT)(localX + rw);
    box.bottom = (UINT)(localY + rh);
    box.back = 1;
    impl_->context->CopySubresourceRegion(impl_->regionStaging[slot], 0, 0, 0, 0, texture, 0, &box);
    std::shared_ptr<std::vector<uint8_t>> buffer =
        impl_->acquireRegionBuffer((size_t)rw * (size_t)rh * 4);
    texture->Release();
    impl_->duplication->ReleaseFrame();
    if (!buffer) {
        lastError_ = "region buffer allocation failed";
        return false;
    }
    {
        Impl::PendingRegion& pending = impl_->regionPending[slot];
        pending.valid = true;
        pending.rect = wanted;
        pending.w = rw;
        pending.h = rh;
        pending.submitMs = nowMs();
        pending.buffer = buffer;
        impl_->pendingCount++;
    }

    // 3) Deliver this call's frame.
    if (hasProduced) {
        produced.captureMs = nowMs() - callStart;
        impl_->noteCapture(produced.captureMs, produced.image.width(), produced.image.height());
        impl_->lastRegionFrame = produced;
        impl_->haveLastRegion = true;
        impl_->lastRegionRect = wanted;
        out = produced;
        return true;
    }
    if (impl_->haveLastRegion && impl_->lastRegionRect == wanted) {
        Frame cached = impl_->lastRegionFrame;
        cached.captureMs = nowMs() - callStart;
        out = cached;
        return true;
    }
    // Very first call for this rectangle: the copy is still in flight, hand out
    // a GDI frame instead of returning nothing.
    if (deliverGdiBootstrap()) return true;
    lastError_ = "GDI region bootstrap failed";
    return false;
}

int ScreenCapture::outputCount() const { return impl_ ? (int)impl_->outputs.size() : 0; }

CaptureStats ScreenCapture::stats() const { return impl_ ? impl_->stats : CaptureStats(); }

}  // namespace pc
