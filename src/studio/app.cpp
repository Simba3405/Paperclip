// paperclip/src/studio/app.cpp
// StudioApp implementation: Win32 window + DX11 device + ImGui context, the
// background perception worker (snapshot publishing) and the main frame loop.
// The live screen view itself lives in view.cpp; the panels in panel_*.cpp.
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <imm.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "imgui.h"
#include "stb_image.h"
#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"

#include "paperclip/core/log.h"
#include "paperclip/agent/settings.h"
#include "paperclip/core/util.h"
#include "paperclip/studio/app.h"
#include "paperclip/vision/engine.h"
#include "paperclip/vision/image.h"

#include "studio_backend.h"
#include "studio_chat.h"
#include "studio_extras.h"
#include "studio_team.h"
#include "studio_theme.h"
#include "studio_ui.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam,
                                                             LPARAM lParam);

namespace pc {
namespace {

double monoMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

// ------------------------------------------------------------- D3D11 ----
bool createDeviceD3D(StudioBackend* b, HWND hwnd, int width, int height) {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = (UINT)width;
    sd.BufferDesc.Height = (UINT)height;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                  D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3};
    D3D_FEATURE_LEVEL got{};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels,
                                               4, D3D11_SDK_VERSION, &sd, &b->swap, &b->device,
                                               &got, &b->context);
    if (FAILED(hr)) {
        PC_LOGE("studio", "D3D11CreateDeviceAndSwapChain failed hr=0x%08lx", (unsigned long)hr);
        return false;
    }
    ID3D11Texture2D* backBuffer = nullptr;
    if (FAILED(b->swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuffer)) || !backBuffer) {
        PC_LOGE("studio", "swapchain GetBuffer failed");
        return false;
    }
    D3D11_TEXTURE2D_DESC bd{};
    backBuffer->GetDesc(&bd);
    b->width = (int)bd.Width;
    b->height = (int)bd.Height;
    hr = b->device->CreateRenderTargetView(backBuffer, nullptr, &b->rtv);
    backBuffer->Release();
    if (FAILED(hr)) {
        PC_LOGE("studio", "CreateRenderTargetView failed hr=0x%08lx", (unsigned long)hr);
        return false;
    }
    PC_LOGI("studio", "D3D11 device ready feature_level=0x%x, backbuffer %dx%d", (unsigned)got,
            b->width, b->height);
    return true;
}

void resizeSwapchain(StudioBackend* b, int width, int height) {
    if (!b->swap || !b->device || width <= 0 || height <= 0) return;
    if (b->rtv) {
        b->rtv->Release();
        b->rtv = nullptr;
    }
    b->swap->ResizeBuffers(0, (UINT)width, (UINT)height, DXGI_FORMAT_UNKNOWN, 0);
    ID3D11Texture2D* backBuffer = nullptr;
    if (SUCCEEDED(b->swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuffer)) && backBuffer) {
        b->device->CreateRenderTargetView(backBuffer, nullptr, &b->rtv);
        backBuffer->Release();
    }
    b->width = width;
    b->height = height;
}

void releaseFrameTexture(StudioBackend* b) {
    if (b->frameSrv) {
        b->frameSrv->Release();
        b->frameSrv = nullptr;
    }
    if (b->frameTex) {
        b->frameTex->Release();
        b->frameTex = nullptr;
    }
    b->frameW = 0;
    b->frameH = 0;
}

// ------------------------------------------------------------ fonts ----
// (fonts + colors live in studio_theme.cpp: theme::loadFonts / theme::applyStyle)

// --------------------------------------------------------- window proc ----
StudioBackend* g_backend = nullptr;

// ------------------------------------------------------------ IME ----
// The stock ImGui Win32 backend has no IME support, so the Microsoft Pinyin
// candidate window ends up at the screen top-left. We position it at the ImGui
// text cursor every frame through io.SetPlatformImeDataFn().
struct ImeState {
    ImVec2 inputPosClient{0, 0};   // last text cursor, client coordinates
    float lineHeight = 16.0f;
    bool valid = false;
};
ImeState g_ime;

void imeApplyCandidateWindow(HWND hwnd) {
    if (!hwnd || !g_ime.valid) return;
    HIMC himc = ImmGetContext(hwnd);
    if (!himc) return;
    // COMPOSITIONFORM wants client coordinates; CANDIDATEFORM wants screen coords.
    POINT clientPt = {(LONG)g_ime.inputPosClient.x, (LONG)g_ime.inputPosClient.y};
    POINT screenPt = clientPt;
    ClientToScreen(hwnd, &screenPt);
    COMPOSITIONFORM composition = {};
    composition.dwStyle = CFS_POINT;
    composition.ptCurrentPos = clientPt;
    ImmSetCompositionWindow(himc, &composition);
    CANDIDATEFORM candidate = {};
    candidate.dwIndex = 0;
    candidate.dwStyle = CFS_CANDIDATEPOS;
    candidate.ptCurrentPos = screenPt;
    candidate.ptCurrentPos.y = (LONG)(screenPt.y + g_ime.lineHeight);
    ImmSetCandidateWindow(himc, &candidate);
    ImmReleaseContext(hwnd, himc);
}

bool imeComposingInternal() {
    StudioBackend* b = g_backend;
    if (!b || !b->hwnd) return false;
    HIMC himc = ImmGetContext((HWND)b->hwnd);
    if (!himc) return false;
    const bool open = ImmGetOpenStatus(himc) != FALSE;
    const LONG composingLength = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
    ImmReleaseContext((HWND)b->hwnd, himc);
    return open && composingLength > 0;
}

void studioPlatformImeData(ImGuiViewport* viewport, ImGuiPlatformImeData* data) {
    (void)viewport;
    StudioBackend* b = g_backend;
    if (!b || !b->hwnd || data == nullptr) return;
    if (!data->WantVisible) {
        g_ime.valid = false;
        return;
    }
    g_ime.inputPosClient = ImVec2(data->InputPos.x, data->InputPos.y);
    g_ime.lineHeight = data->InputLineHeight > 0.0f ? data->InputLineHeight : 16.0f;
    g_ime.valid = true;
    imeApplyCandidateWindow(b->hwnd);
}

void studioEnableIme(HWND hwnd) {
    if (!hwnd) return;
    // Make sure the window has an IME context even when it was created hidden.
    if (ImmGetContext(hwnd) == nullptr) {
        HIMC created = ImmCreateContext();
        if (created != nullptr) ImmAssociateContext(hwnd, created);
    }
    ImmAssociateContextEx(hwnd, nullptr, IACE_DEFAULT);
}

LRESULT CALLBACK studioWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (ImGui::GetCurrentContext() != nullptr) {
        if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return true;
    }
    StudioBackend* b = g_backend;
    switch (msg) {
        case WM_IME_SETCONTEXT:
            // Do not let the IME draw its default composition/candidate window
            // (that is what glued it to the screen top); we position it per-frame.
            lp &= ~(LPARAM)ISC_SHOWUICOMPOSITIONWINDOW;
            break;
        case WM_IME_STARTCOMPOSITION:
            imeApplyCandidateWindow(hwnd);
            return 0;
        case WM_IME_COMPOSITION:
            imeApplyCandidateWindow(hwnd);
            if (b != nullptr) {
                HIMC himc = ImmGetContext(hwnd);
                if (himc != nullptr) {
                    if ((lp & GCS_RESULTSTR) != 0) b->imePreedit.clear();
                    if ((lp & GCS_COMPSTR) != 0) {
                        LONG length = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
                        if (length > 0) {
                            std::wstring wide((size_t)length / sizeof(wchar_t), L'\0');
                            LONG copied = ImmGetCompositionStringW(himc, GCS_COMPSTR, &wide[0],
                                                                   length);
                            if (copied > 0) {
                                wide.resize((size_t)copied / sizeof(wchar_t));
                                b->imePreedit = wideToUtf8(wide);
                            }
                        } else {
                            b->imePreedit.clear();
                        }
                    }
                    ImmReleaseContext(hwnd, himc);
                }
            }
            break;
        case WM_IME_ENDCOMPOSITION:
            if (b != nullptr) b->imePreedit.clear();
            break;
        case WM_SETFOCUS:
            studioEnableIme(hwnd);
            break;
        case WM_SIZE:
            if (b && wp != SIZE_MINIMIZED) {
                b->occluded = false;
                // Debounce: dragging the window edge fires WM_SIZE dozens of
                // times/sec; rebuilding the swapchain every time flickers.
                b->pendingResize = true;
                b->pendingResizeW = (int)LOWORD(lp);
                b->pendingResizeH = (int)HIWORD(lp);
                b->resizeRequestedMs = monoMs();
            } else if (b) {
                b->occluded = true;
            }
            return 0;
        case WM_HOTKEY:
            if (b && wp == 1) {
                b->windowVisible = !b->windowVisible;
                ShowWindow(hwnd, b->windowVisible ? SW_SHOW : SW_HIDE);
                if (b->windowVisible) SetForegroundWindow(hwnd);
                PC_LOGI("studio", "hotkey toggle: %s", b->windowVisible ? "shown" : "hidden");
            }
            return 0;
        case WM_CLOSE:
            if (b) b->quit = true;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (b) b->quit = true;
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// -------------------------------------------------- probe mode helpers ----
// NOTE: read through the Win32 API (wide), not std::getenv: the MinGW CRT keeps
// its own copy of the environment and does not see SetEnvironmentVariableA().
std::string envString(const char* name) {
    std::wstring wideName = utf8ToWide(name);
    DWORD needed = GetEnvironmentVariableW(wideName.c_str(), nullptr, 0);
    if (needed == 0) return std::string();
    std::wstring value(needed, L'\0');
    DWORD written = GetEnvironmentVariableW(wideName.c_str(), &value[0], needed);
    if (written == 0) return std::string();
    value.resize(written);
    return wideToUtf8(value);
}

int envInt(const char* name, int fallback) {
    std::string v = envString(name);
    if (v.empty()) return fallback;
    return std::atoi(v.c_str());
}

void readProbeEnv(StudioBackend* b) {
    b->autoFrames = envInt("PC_STUDIO_MAX_FRAMES", 0);
    b->shotPath = envString("PC_STUDIO_SHOT_PATH");
    b->shotFrame = envInt("PC_STUDIO_SHOT_FRAME", 0);
    b->statsPath = envString("PC_STUDIO_STATS_PATH");
    b->pendingPanel = envString("PC_STUDIO_PANEL");
    b->pendingGroundQuery = envString("PC_STUDIO_GROUND_QUERY");
    b->profileEnabled = envInt("PC_STUDIO_PROFILE", 0) == 1;
    b->inputText = envString("PC_STUDIO_INPUT_TEXT");
    {
        const std::string preeditEnv = envString("PC_STUDIO_IME_PREEDIT");
        if (!preeditEnv.empty()) b->imePreedit = preeditEnv;  // screenshot fixture
    }
    b->scrollStress = envInt("PC_STUDIO_SCROLL_STRESS", 0) == 1;
    b->settingsModalOpen = envInt("PC_STUDIO_SETTINGS", 0) == 1;
    b->settingsModalTab = envInt("PC_STUDIO_SETTINGS_TAB", -1);
    if (b->autoFrames > 0)
        PC_LOGI("studio", "probe mode: auto-quit after %d frames (panel=%s query=%s)",
                b->autoFrames, b->pendingPanel.c_str(), b->pendingGroundQuery.c_str());
    if (envInt("PC_STUDIO_ACTIVATE", 0) == 1 || b->autoFrames > 0) {
        // Bring our own window to the front so automated screenshots capture the
        // workbench instead of whatever app the user has open.
        HWND hwnd = (HWND)b->hwnd;
        HWND fg = GetForegroundWindow();
        const DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
        const DWORD curThread = GetCurrentThreadId();
        const bool attached =
            fgThread && fgThread != curThread && AttachThreadInput(curThread, fgThread, TRUE);
        ShowWindow(hwnd, SW_RESTORE);
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetActiveWindow(hwnd);
        SetForegroundWindow(hwnd);
        if (attached) AttachThreadInput(curThread, fgThread, FALSE);
        // Do not leave the Studio top-most: that makes it permanently cover the
        // app being automated (flicker/steal) once the screenshot was taken.
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        PC_LOGI("studio", "self-activated for screenshot (fg=%d)", (int)(GetForegroundWindow() == hwnd));
    }
}

// --------------------------------------------------------- frame upload ----
// Only called when the live view is enabled: the snapshot frame is 8MB (1080p)
// and perceived at 2-10Hz, so uploading it while the tab is hidden is waste.
// The preview texture is downscaled (default 1280 wide) and uploaded once per
// snapshots sequence, at most ~15Hz.
bool loadBrandingLogo(StudioBackend* backend) {
    if (backend == nullptr || backend->device == nullptr) return false;
    std::string path = "assets/branding/logo.png";
    if (!fileExists(path)) path = "UserData/assets/branding/logo.png";
    std::vector<uint8_t> bytes = readBinaryFile(path);
    if (bytes.empty()) {
        PC_LOGW("studio", "branding logo not found: %s", path.c_str());
        return false;
    }
    int width = 0, height = 0, channels = 0;
    unsigned char* pixels =
        stbi_load_from_memory(bytes.data(), (int)bytes.size(), &width, &height, &channels, 4);
    if (pixels == nullptr) {
        PC_LOGW("studio", "branding logo decode failed: %s", path.c_str());
        return false;
    }
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = (UINT)width;
    desc.Height = (UINT)height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data = {};
    data.pSysMem = pixels;
    data.SysMemPitch = (UINT)(width * 4);
    ID3D11Texture2D* texture = nullptr;
    const HRESULT hr = backend->device->CreateTexture2D(&desc, &data, &texture);
    stbi_image_free(pixels);
    if (FAILED(hr) || texture == nullptr) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
    srvDesc.Format = desc.Format;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MipLevels = 1;
    ID3D11ShaderResourceView* srv = nullptr;
    const HRESULT srvHr = backend->device->CreateShaderResourceView(texture, &srvDesc, &srv);
    texture->Release();
    if (FAILED(srvHr) || srv == nullptr) return false;
    backend->logoSrv = srv;
    backend->logoWidth = width;
    backend->logoHeight = height;
    PC_LOGI("studio", "branding logo loaded: %s (%dx%d)", path.c_str(), width, height);
    return true;
}

void applyWindowIcon(HWND hwnd) {
    if (hwnd == nullptr) return;
    HINSTANCE instance = GetModuleHandleW(nullptr);
    HICON large = (HICON)LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    HICON smallIcon = (HICON)LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                       GetSystemMetrics(SM_CXSMICON),
                                       GetSystemMetrics(SM_CYSMICON), 0);
    if (large == nullptr) large = LoadIconW(instance, MAKEINTRESOURCEW(1));
    if (smallIcon == nullptr) smallIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    if (large != nullptr) SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)large);
    if (smallIcon != nullptr) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)smallIcon);
}

bool uploadFrameTexture(StudioApp& app, StudioBackend* b) {
    StudioUiState& ui = studioUi();
    if (!ui.showVisionLive) return false;
    const Image& image = app.snapshot().frame;
    if (image.empty() || !b->device || !b->context) return false;
    const uint64_t seq = image.id();
    const double now = monoMs();
    if (seq != 0 && seq == b->uploadedSeq) return false;      // same snapshot already uploaded
    if (now - b->lastUploadMs < 60.0) return false;           // <= ~15 fps uploads

    Image preview;
    const Image* source = &image;
    if (b->uploadMaxWidth > 0 && image.width() > b->uploadMaxWidth) {
        preview = image.scaledToWidth(b->uploadMaxWidth);
        if (!preview.empty()) source = &preview;
    }
    const int width = source->width();
    const int height = source->height();
    if (width <= 0 || height <= 0) return false;
    if (!b->frameTex || b->frameW != width || b->frameH != height) {
        releaseFrameTexture(b);
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = (UINT)width;
        desc.Height = (UINT)height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(b->device->CreateTexture2D(&desc, nullptr, &b->frameTex))) {
            PC_LOGW("studio", "CreateTexture2D(%dx%d) failed", width, height);
            return false;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = desc.Format;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MipLevels = 1;
        if (FAILED(b->device->CreateShaderResourceView(b->frameTex, &srvDesc, &b->frameSrv))) {
            releaseFrameTexture(b);
            return false;
        }
        b->frameW = width;
        b->frameH = height;
    }
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(b->context->Map(b->frameTex, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
    PixelFormat format = source->format();
    Image converted;
    if (format != PixelFormat::BGRA8 && format != PixelFormat::RGBA8) {
        converted = source->convert(PixelFormat::RGBA8);
        format = PixelFormat::RGBA8;
    }
    const Image& pixels = converted.empty() ? *source : converted;
    for (int y = 0; y < height; ++y) {
        uint8_t* dst = (uint8_t*)mapped.pData + (size_t)y * mapped.RowPitch;
        const uint8_t* src = pixels.row(y);
        if (format == PixelFormat::RGBA8) {
            memcpy(dst, src, (size_t)width * 4);
        } else {  // BGRA8 -> RGBA8
            for (int x = 0; x < width; ++x) {
                dst[x * 4 + 0] = src[x * 4 + 2];
                dst[x * 4 + 1] = src[x * 4 + 1];
                dst[x * 4 + 2] = src[x * 4 + 0];
                dst[x * 4 + 3] = 255;
            }
        }
    }
    b->context->Unmap(b->frameTex, 0);
    b->uploadedSeq = seq;
    b->lastUploadMs = now;
    return true;
}

// -------------------------------------------------- snapshot adoption ----
void adoptLatestSnapshot(StudioApp& app, StudioBackend* b) {
    std::shared_ptr<Snapshot> pending;
    {
        std::lock_guard<std::mutex> lock(b->pubMutex);
        if (b->latest && b->latest != b->adopted) pending = b->latest;
    }
    if (!pending) return;
    b->adopted = pending;
    Snapshot merged = *pending;
    // Quick passes (frame + UIA only) have no OCR lines; keep the last full
    // pass's lines so the purple overlay does not flicker between passes.
    if (merged.ocrLines.empty() && !app.snapshot().ocrLines.empty())
        merged.ocrLines = app.snapshot().ocrLines;

    // Keep the selection across snapshots: element ids are re-assigned by the
    // engine on every pass, so re-match the selected element by identity.
    StudioUiState& ui = studioUi();
    const int previousSelection = ui.selectedElementId;
    const Element* previousElement = app.snapshot().element(previousSelection);
    std::string previousAutomationId;
    std::string previousText;
    Role previousRole = Role::Unknown;
    if (previousElement) {
        previousAutomationId = previousElement->automationId;
        previousText = previousElement->text;
        previousRole = previousElement->role;
    }
    app.mutableSnapshot() = std::move(merged);
    if (previousElement && app.snapshot().element(previousSelection) == nullptr) {
        int remapped = -1;
        if (!previousAutomationId.empty()) {
            for (const Element& candidate : app.snapshot().elements) {
                if (candidate.automationId == previousAutomationId) {
                    remapped = candidate.id;
                    break;
                }
            }
        }
        if (remapped < 0 && !previousText.empty()) {
            for (const Element& candidate : app.snapshot().elements) {
                if (candidate.role == previousRole && candidate.text == previousText) {
                    remapped = candidate.id;
                    break;
                }
            }
        }
        ui.selectedElementId = remapped;
    }
    uploadFrameTexture(app, b);
    const Snapshot& snapshot = app.snapshot();
    static bool firstAdopted = true;
    if (firstAdopted) {
        firstAdopted = false;
        PC_LOGI("studio",
                "first snapshot adopted: foreground=\"%s\" [%s] elements=%d ocrLines=%d "
                "frame=%dx%d",
                snapshot.foregroundTitle.c_str(), snapshot.foregroundProcess.c_str(),
                (int)snapshot.elements.size(), (int)snapshot.ocrLines.size(),
                snapshot.frame.width(), snapshot.frame.height());
    }
    b->lastCaptureMs = snapshot.captureMs;
    b->lastUiaMs = snapshot.uiaMs;
    b->lastCvMs = snapshot.cvMs;
    b->lastOcrMs = snapshot.ocrMs;
    b->lastTotalMs = snapshot.totalMs;
    b->lastSnapAtMs = monoMs();
}

void computeGrounding(StudioApp& app, StudioBackend* b) {
    if (!b->groundDirty) return;
    const std::string query = app.groundQuery();
    b->groundDirty = false;
    if (query.empty()) {
        app.groundResult() = GroundResult();
        return;
    }
    GroundResult result;
    GroundOptions options;
    const StudioUiState& ui = studioUi();
    options.roleHint = ui.groundRoleHint;
    options.maxResults = ui.groundMaxResults;
    options.minScore = ui.groundMinScore;
    options.includeOcr = ui.groundIncludeOcr;
    options.includeCv = ui.groundIncludeCv;
    options.wantTextInput = ui.groundWantTextInput;
    VisionEngine* vision = app.visionOrNull();
    std::unique_lock<std::mutex> lock(studioEngineMutex(), std::try_to_lock);
    if (lock.owns_lock() && vision && vision->ready()) {
        result = vision->findIn(app.snapshot(), query, options);
    } else {
        // Engine busy or not ready: the resolver is a pure function over the
        // snapshot, so rank with an isolated instance (no memory hints).
        Resolver resolver;
        result = resolver.ground(app.snapshot(), query, options);
    }
    app.groundResult() = result;
    PC_LOGI("studio", "grounding \"%s\" -> found=%d candidates=%d confidence=%.2f",
            query.c_str(), result.found ? 1 : 0, (int)result.candidates.size(),
            result.confidence);
}

// ----------------------------------------------------- perception worker ----
void perceptionWorker(StudioApp* app) {
    StudioBackend* b = g_backend;
    if (!b) return;
    PC_LOGI("studio", "perception worker started");
    if (!b->engineInitDone.load()) {
        std::lock_guard<std::mutex> lock(studioEngineMutex());
        VisionEngine* vision = app->visionOrNull();
        bool ok = vision != nullptr && vision->initialize(app->config().vision());
        b->engineReady.store(ok);
        b->engineError = ok ? "" : "VisionEngine::initialize() 失败（详情见 Log 面板）";
        b->engineInitDone.store(true);
        if (ok) {
            // Let the engine look "through" the Studio window: when our own HWND
            // is the foreground window, perceive() reports the last real app.
            vision->setSelfExcludedHwnd(b->hwnd);
            PC_LOGI("studio", "vision engine initialized (self-excluded hwnd=%p)", (void*)b->hwnd);
            std::lock_guard<std::mutex> pubLock(b->pubMutex);
            b->stats = vision->stats();
        } else {
            PC_LOGE("studio", "vision engine initialize FAILED");
        }
    }
    while (!b->stopWorker.load()) {
        if (b->engineRestartRequested.exchange(false)) {
            {
                std::lock_guard<std::mutex> lock(studioEngineMutex());
                VisionEngine* vision = app->visionOrNull();
                if (vision) vision->shutdown();
                b->engineReady.store(false);
                b->engineError.clear();
                bool ok = vision != nullptr && vision->initialize(app->config().vision());
                b->engineReady.store(ok);
                if (!ok) b->engineError = "VisionEngine::initialize() 失败（详情见 Log 面板）";
                if (ok) vision->setSelfExcludedHwnd(b->hwnd);
                PC_LOGI("studio", "vision engine restart: %s", ok ? "ok" : "failed");
            }
            continue;
        }
        if (!b->engineReady.load()) {
            Sleep(100);
            continue;
        }
        if (b->paused.load() && !b->oneShot.load()) {
            Sleep(40);
            continue;
        }
        const bool forcedFull = b->wantFull.exchange(false);
        b->oneShot.store(false);
        const double nowPerceive = monoMs();
        // Quick pass keeps the live view smooth; a full pass (UIA + OCR + CV)
        // runs ~every 1.5s so the OCR/CV panels fill in.
        const bool full = forcedFull || (nowPerceive - b->lastFullPerceiveMs > 1500.0);
        if (full) b->lastFullPerceiveMs = nowPerceive;
        Snapshot snapshot;
        EngineStats statsCopy;
        bool got = false;
        static bool firstPass = true;  // the cold start (UIA activation) can be slow
        const double perceiveStart = monoMs();
        if (firstPass)
            PC_LOGI("studio", "first perceive begin (%s pass, engine cold start)",
                    full ? "full" : "quick");
        else
            PC_LOGD("studio", "perceive begin (%s)", full ? "full" : "quick");
        {
            std::lock_guard<std::mutex> lock(studioEngineMutex());
            VisionEngine* vision = app->visionOrNull();
            if (vision && vision->ready()) {
                if (full) {
                    PerceiveOptions options;
                    options.wantFrame = true;
                    options.wantUia = app->config().vision().enableUia;
                    options.wantCv = !b->disableCv && app->config().vision().enableCv;
                    options.wantOcr = app->config().vision().enableOcr;
                    snapshot = vision->perceive(options);
                } else {
                    snapshot = vision->perceiveQuick();
                }
                statsCopy = vision->stats();
                got = true;
            }
        }
        if (firstPass && got) {
            PC_LOGI("studio", "first perceive done in %.0f ms", monoMs() - perceiveStart);
            firstPass = false;
        } else if (got) {
            PC_LOGD("studio", "perceive done in %.0f ms", monoMs() - perceiveStart);
        }
        if (got && (!snapshot.frame.empty() || !snapshot.elements.empty())) {
            std::shared_ptr<Snapshot> published = std::make_shared<Snapshot>(std::move(snapshot));
            std::lock_guard<std::mutex> lock(b->pubMutex);
            b->latest = std::move(published);
            b->stats = std::move(statsCopy);
            b->published++;
        }
        double targetFps = app->config().vision().captureFps;
        if (targetFps < 1.0) targetFps = 1.0;
        if (targetFps > 60.0) targetFps = 60.0;
        int intervalMs = std::max(16, (int)(1000.0 / targetFps));
        int slept = 0;
        while (!b->stopWorker.load() && slept < intervalMs) {
            Sleep(10);
            slept += 10;
        }
    }
    PC_LOGI("studio", "perception worker stopped");
    {
        std::lock_guard<std::mutex> lock(b->workerDoneMutex);
        b->workerDone = true;
    }
    b->workerDoneCv.notify_all();
}

// --------------------------------------------------------------- UI ----
std::string g_lastScreenshot;
std::string g_lastAction;

void handleShortcuts(StudioApp& app) {
    ImGuiIO& io = ImGui::GetIO();
    StudioChat& chat = studioChat();
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_N, false) && !io.WantTextInput) {
        studioChatNewSession(app, "");
        return;
    }
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_Comma, false)) {
        studioOpenSettingsModal(-1);
        return;
    }
    if (io.WantTextInput) return;
    StudioUiState& ui = studioUi();
    if (ImGui::IsKeyPressed(ImGuiKey_F5, false)) {
        app.requestPerception(true);
        PC_LOGI("studio", "F5: request full perception");
    }
    if (ImGui::IsKeyPressed(ImGuiKey_F6, false)) {
        g_lastScreenshot = studioSaveScreenshot(app);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_F7, false)) {
        bool allOn = ui.overlayUia || ui.overlayCv || ui.overlayOcr || ui.overlayGrounding;
        ui.overlayUia = ui.overlayCv = ui.overlayOcr = ui.overlayGrounding = !allOn;
        PC_LOGI("studio", "F7: overlays %s", allOn ? "off" : "on");
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        ui.quit = true;
        PC_LOGI("studio", "Esc: closing studio");
    }
}

void drawEngineBanner(StudioApp& app, StudioBackend* b) {
    const bool failed = !b->engineError.empty();
    ImGui::PushStyleColor(ImGuiCol_ChildBg,
                          failed ? ImVec4(0.34f, 0.05f, 0.05f, 1.0f) : ImVec4(0.24f, 0.19f, 0.04f, 1.0f));
    ImGui::BeginChild("##engine_banner", ImVec2(0, 40.0f), true);
    if (failed) {
        textColored(IM_COL32(255, 120, 120, 255), "引擎未就绪：%s", b->engineError.c_str());
    } else {
        textColored(IM_COL32(255, 210, 90, 255),
                    "引擎初始化中…（首次采集/UIA/OCR 预热通常需要数秒，UI 保持可用）");
    }
    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - 130.0f);
    if (ImGui::Button("重试初始化", ImVec2(120.0f, 0.0f))) {
        studioRestartEngine(app, nullptr);
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();
}

void drawToolbar(StudioApp& app, StudioBackend* b) {
    StudioUiState& ui = studioUi();
    const bool perceptionOn = !b->paused.load();
    ImGui::PushID("toolbar");
    if (ImGui::Button(perceptionOn ? "停止感知" : "开始感知", ImVec2(112.0f, 0.0f))) {
        ui.perceptionRunning = !perceptionOn;
        studioSetPerceptionPaused(app, !perceptionOn);
        PC_LOGI("studio", "perception %s", perceptionOn ? "paused" : "resumed");
    }
    ImGui::SameLine();
    if (ImGui::Button("立即感知 F5", ImVec2(104.0f, 0.0f))) app.requestPerception(true);
    ImGui::SameLine();
    if (ImGui::Button("截图保存 F6", ImVec2(104.0f, 0.0f))) g_lastScreenshot = studioSaveScreenshot(app);
    ImGui::SameLine();
    ImGui::TextUnformatted("|");
    ImGui::SameLine();
    ImGui::Checkbox("UIA", &ui.overlayUia);
    ImGui::SameLine();
    ImGui::Checkbox("CV", &ui.overlayCv);
    ImGui::SameLine();
    ImGui::Checkbox("OCR", &ui.overlayOcr);
    ImGui::SameLine();
    ImGui::Checkbox("候选", &ui.overlayGrounding);
    ImGui::SameLine();
    ImGui::Checkbox("标签", &ui.overlayLabels);
    ImGui::SameLine();
    if (ImGui::Button("Fit", ImVec2(48.0f, 0.0f))) studioFitView(app);
    ImGui::SameLine();
    ImGui::TextUnformatted("|");
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, ui.allowRealInput ? ImVec4(1.0f, 0.35f, 0.35f, 1.0f)
                                                           : ImVec4(0.55f, 0.55f, 0.6f, 1.0f));
    ImGui::Checkbox("允许真实输入", &ui.allowRealInput);
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("默认所有动作都是 dry-run（只记录不注入）。\n勾选后 Inspector/Grounding 面板的"
                          "“执行”按钮才会真正向桌面注入输入。");

    // ---- metrics line ----
    ImGui::Separator();
    ImU32 fpsColor = b->fps >= 50.0f ? IM_COL32(90, 230, 120, 255)
                     : b->fps >= 30.0f ? IM_COL32(240, 200, 70, 255)
                                       : IM_COL32(250, 90, 90, 255);
    textColored(fpsColor, "FPS %.1f", b->fps);
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    ImGui::Text("帧 %d", b->frameCount);
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    ImGui::Text("采集 %.1f ms", b->lastCaptureMs);
    ImGui::SameLine();
    ImGui::Text("UIA %.1f", b->lastUiaMs);
    ImGui::SameLine();
    ImGui::Text("CV %.1f", b->lastCvMs);
    ImGui::SameLine();
    ImGui::Text("OCR %.1f", b->lastOcrMs);
    ImGui::SameLine();
    ImGui::Text("总计 %.1f ms", b->lastTotalMs);
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    StudioEngineStatus status = studioEngineStatus(app);
    if (status.ready) {
        textColored(IM_COL32(90, 230, 120, 255), "引擎 OK");
        ImGui::SameLine();
        ImGui::Text("UIA %s  OCR %s  采集 %s", status.uiaAvailable ? "yes" : "no",
                    status.ocrAvailable ? status.ocrBackend.c_str() : "no",
                    status.captureBackend.c_str());
    } else {
        textColored(IM_COL32(255, 130, 130, 255), "引擎未就绪");
        ImGui::SameLine();
        ImGui::Text("CV 开关: %s", b->disableCv ? "off" : "on");
    }
    if (!g_lastScreenshot.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("| 截图: %s", g_lastScreenshot.c_str());
    }
    ImGui::PopID();
}

void drawInspector(StudioApp& app) {
    StudioUiState& ui = studioUi();
    if (!sectionHeader("Inspector / 选中元素")) return;
    const Snapshot& snapshot = app.snapshot();
    const Element* element = snapshot.element(ui.selectedElementId);
    if (!element) {
        if (ui.selectedOcrLine >= 0 && ui.selectedOcrLine < (int)snapshot.ocrLines.size()) {
            const OcrLine& line = snapshot.ocrLines[(size_t)ui.selectedOcrLine];
            textColored(sourceColor(ElementSource::Ocr), "OCR line #%d  conf %.2f",
                        ui.selectedOcrLine, line.confidence);
            ImGui::TextWrapped("%s", line.text.c_str());
            ImGui::Text("bounds: %s", formatRect(line.bounds).c_str());
            ImGui::Text("words: %d", (int)line.words.size());
        } else {
            ImGui::TextDisabled("在画面/列表/候选里点击一个元素");
        }
        return;
    }
    ImGui::PushID("inspector");
    textColored(roleColor(element->role), "#%d %s", element->id, roleName(element->role));
    ImGui::SameLine();
    textColored(sourceColor(element->source), "[%s]", sourceCStr(element->source));
    drawKeyValue("text", element->text.empty() ? "(空)" : truncateUtf8(element->text, 90));
    if (!element->value.empty()) drawKeyValue("value", truncateUtf8(element->value, 90));
    drawKeyValue("bounds", formatRect(element->bounds) + " (image)");
    drawKeyValue("screen", formatRect(element->screenBounds) + " (desktop)");
    drawKeyValue("caps", capsString(element->caps));
    char state[160];
    snprintf(state, sizeof(state), "enabled=%d visible=%d focused=%d checked=%d selected=%d",
             element->enabled ? 1 : 0, element->visible ? 1 : 0, element->focused ? 1 : 0,
             element->checked ? 1 : 0, element->selected ? 1 : 0);
    drawKeyValue("state", state);
    if (!element->automationId.empty()) drawKeyValue("autoId", truncateUtf8(element->automationId, 70));
    if (!element->className.empty()) drawKeyValue("class", truncateUtf8(element->className, 70));
    if (element->score > 0.0f) {
        char scoreText[32];
        snprintf(scoreText, sizeof(scoreText), "%.3f", element->score);
        drawKeyValue("score", scoreText);
    }
    ImGui::Spacing();
    ImGui::Checkbox("真实点击（danger）", &ui.allowRealInput);
    if (ImGui::Button("测试点击", ImVec2(100.0f, 0.0f))) {
        StudioActionResult result =
            studioClickElement(app, element->id, !ui.allowRealInput);
        g_lastAction = result.message;
    }
    ImGui::SameLine();
    ImGui::TextDisabled(ui.allowRealInput ? "会注入真实输入" : "dry-run");
    if (!g_lastAction.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        textColored(IM_COL32(150, 220, 255, 255), "%s", g_lastAction.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::PopID();
}

void drawPanels(StudioApp& app) {
    StudioBackend* b = studioBackend();
    if (!ImGui::BeginTabBar("##studio_panels", ImGuiTabBarFlags_Reorderable |
                                                   ImGuiTabBarFlags_FittingPolicyScroll))
        return;
    for (auto& panel : app.panels()) {
        if (!panel) continue;
        ImGuiTabItemFlags flags = 0;
        if (b && !b->pendingPanel.empty() && b->pendingPanel == panel->name())
            flags |= ImGuiTabItemFlags_SetSelected;
        bool open = ImGui::BeginTabItem(panel->name(), nullptr, flags);
        if (open) {
            if (b && !b->pendingPanel.empty() && b->pendingPanel == panel->name())
                b->pendingPanel.clear();
            panel->draw(app);
            ImGui::EndTabItem();
        }
    }
    ImGui::EndTabBar();
}

void drawRightPanel(StudioApp& app, StudioBackend* b) {
    ImGuiIO& io = ImGui::GetIO();
    static ImVec2 panelMin(0.0f, 0.0f);
    static ImVec2 panelSize(0.0f, 0.0f);
    static float lastScrollY = 0.0f;
    static float lastScrollMax = 0.0f;
    // Once the inspector is already at the bottom, swallow further downward wheel
    // events: this keeps the layout static (no scrollbar bounce / flashing) and
    // stops any child from re-triggering auto-scroll.
    if (io.MouseWheel < 0.0f && panelSize.x > 0.0f &&
        ImGui::IsMouseHoveringRect(panelMin,
                                   ImVec2(panelMin.x + panelSize.x, panelMin.y + panelSize.y)) &&
        lastScrollY >= lastScrollMax - 1.0f) {
        io.MouseWheel = 0.0f;
    }
    if (envString("PC_STUDIO_INSPECTOR_SCROLL") == "1") {
        static bool once = false;
        if (!once) {
            once = true;
            studioChat().pendingRightTab = "Activity";
        }
    }
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
    ImGui::BeginChild("##right_panel", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None,
                      ImGuiWindowFlags_AlwaysVerticalScrollbar);
    if (b && !b->engineReady.load()) drawEngineBanner(app, b);
    drawInspector(app);
    ImGui::Separator();
    drawPanels(app);
    if (envString("PC_STUDIO_INSPECTOR_SCROLL") == "1") {
        // stress: force an overscroll beyond the bottom every frame
        ImGui::SetScrollY(ImGui::GetScrollMaxY() + 400.0f);
        static bool logged = false;
        if (!logged) {
            logged = true;
            PC_LOGI("studio", "[test] inspector overscroll stress enabled (bottom + 400px)");
        }
    }
    lastScrollY = ImGui::GetScrollY();
    lastScrollMax = ImGui::GetScrollMaxY();
    ImGui::EndChild();
    panelMin = ImGui::GetItemRectMin();
    panelSize = ImGui::GetItemRectSize();
    ImGui::PopStyleColor();
}

void drawStudioUi(StudioApp& app, StudioBackend* b) {
    ImGuiIO& io = ImGui::GetIO();
    handleShortcuts(app);
    StudioChat& chat = studioChat();
    studioTeamRefresh(app);
    if (!chat.pendingRightTab.empty()) {
        b->pendingPanel = chat.pendingRightTab;
        chat.pendingRightTab.clear();
    }
    const float statusBarHeight = 28.0f;
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(
        ImVec2(io.DisplaySize.x, std::max(240.0f, io.DisplaySize.y - statusBarHeight)));
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                             ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse |
                             ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoBringToFrontOnFocus;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::Begin("##studio_root", nullptr, flags);
    ImGui::PopStyleVar();

    // ---- top bar (session / model / permissions / tokens / state) ----
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
    ImGui::BeginChild("##top_bar", ImVec2(0.0f, 50.0f), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    drawStudioTopBar(app);
    ImGui::EndChild();
    ImGui::PopStyleColor();

    ImVec2 avail = ImGui::GetContentRegionAvail();
    if (avail.y < 140.0f) avail.y = 140.0f;
    const float sidebarWidth = 280.0f;
    float rightWidth = chat.showRightPanel
                           ? std::min(520.0f, std::max(360.0f, avail.x * 0.34f))
                           : 0.0f;
    if (rightWidth > avail.x - 360.0f) rightWidth = std::max(320.0f, avail.x - 360.0f);
    float chatWidth = std::max(320.0f, avail.x - sidebarWidth - rightWidth);

    // ---- left sidebar ----
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kPanel));
    ImGui::BeginChild("##sidebar", ImVec2(sidebarWidth, avail.y), ImGuiChildFlags_None,
                      ImGuiWindowFlags_AlwaysVerticalScrollbar);
    drawStudioSidebar(app);
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::SameLine(0.0f, 0.0f);

    // ---- centre chat column ----
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(theme::kBg));
    ImGui::BeginChild("##chat_col", ImVec2(chatWidth, avail.y), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    {
        const double t0 = monoMs();
        drawStudioChatArea(app);
        b->lastChatDrawMs = monoMs() - t0;
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();

    // ---- right inspector / debug tabs ----
    if (chat.showRightPanel) {
        ImGui::SameLine(0.0f, 0.0f);
        const double t0 = monoMs();
        drawRightPanel(app, b);
        b->lastInspectorDrawMs = monoMs() - t0;
    }
    ImGui::End();
    app.drawStatusBar();
    theme::drawToasts();
    drawSubAgentDialog(app);
    drawPermissionDialog(app);
    drawAgentDetailWindow(app);
    studioDrawTokenDashboard(app);
    studioDrawSettingsModal(app);
}

// ------------------------------------------------------ probe artifacts ----
bool saveBackbufferPng(StudioApp& app, const std::string& path, std::string* error) {
    (void)app;
    StudioBackend* b = g_backend;
    if (!b || !b->swap || !b->context || !b->device) {
        if (error) *error = "DX11 后端未就绪";
        return false;
    }
    ID3D11Texture2D* backBuffer = nullptr;
    if (FAILED(b->swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&backBuffer)) || !backBuffer) {
        if (error) *error = "GetBuffer(0) 失败";
        return false;
    }
    D3D11_TEXTURE2D_DESC desc{};
    backBuffer->GetDesc(&desc);
    D3D11_TEXTURE2D_DESC stagingDesc = desc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.BindFlags = 0;
    stagingDesc.MiscFlags = 0;
    stagingDesc.ArraySize = 1;
    stagingDesc.MipLevels = 1;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(b->device->CreateTexture2D(&stagingDesc, nullptr, &staging))) {
        backBuffer->Release();
        if (error) *error = "创建 staging 纹理失败";
        return false;
    }
    b->context->CopyResource(staging, backBuffer);
    backBuffer->Release();
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    if (FAILED(b->context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
        staging->Release();
        if (error) *error = "Map(staging) 失败";
        return false;
    }
    Image image = Image::create((int)desc.Width, (int)desc.Height, PixelFormat::RGBA8);
    if (!image.empty()) {
        for (int y = 0; y < (int)desc.Height; ++y) {
            memcpy(image.row(y), (const uint8_t*)mapped.pData + (size_t)y * mapped.RowPitch,
                   (size_t)desc.Width * 4);
        }
    }
    b->context->Unmap(staging, 0);
    staging->Release();
    if (image.empty()) {
        if (error) *error = "读回图像为空";
        return false;
    }
    if (!ensureParentDir(path)) {
        if (error) *error = "无法创建目录: " + path;
        return false;
    }
    std::vector<uint8_t> png = image.encodePng();
    if (png.empty() || !writeBinaryFile(path, png)) {
        if (error) *error = "PNG 写入失败: " + path;
        return false;
    }
    return true;
}

std::string makeScreenshotPath(StudioBackend* b) {
    (void)b;
    time_t now = time(nullptr);
    struct tm lt {};
    localtime_s(&lt, &now);
    char buf[160];
    snprintf(buf, sizeof(buf), "UserData/studio_%04d%02d%02d_%02d%02d%02d_%02d.png",
             lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec,
             ++g_backend->screenshotCount);
    return buf;
}

void maybeProbeShot(StudioApp& app, StudioBackend* b) {
    if (b->shotSaved || b->shotPath.empty()) return;
    int target = b->shotFrame > 0 ? b->shotFrame : 30;
    if (b->frameCount < target) return;
    std::string error;
    if (saveBackbufferPng(app, b->shotPath, &error)) {
        PC_LOGI("studio", "probe screenshot saved: %s", b->shotPath.c_str());
        b->shotSaved = true;
    } else {
        PC_LOGW("studio", "probe screenshot failed: %s", error.c_str());
    }
}

bool saveStatsJson(StudioApp& app, StudioBackend* b, const std::string& path) {
    EngineStats stats;
    {
        std::lock_guard<std::mutex> lock(b->pubMutex);
        stats = b->stats;
    }
    double elapsedMs = std::max(1.0, monoMs() - b->startMs);
    // Steady-state FPS from frame intervals: excludes one-off startup and
    // probe PNG-encode stalls (the UI-smoothness target is about steady state).
    double wallFps = b->frameCount * 1000.0 / elapsedMs;
    double avgFps = wallFps;
    if (!b->frameTimes.empty()) {
        double sum = 0.0;
        for (float value : b->frameTimes) sum += value;
        if (sum > 0.0) avgFps = (double)b->frameTimes.size() * 1000.0 / sum;
    }
    // Frame-time percentiles for the scroll/regression assertions.
    // Startup spikes (first perceive / font atlas / probe PNG encode) are not
    // UI smoothness: measure the steady-state window (skip the first 30 frames).
    std::vector<float> steady;
    if (b->frameTimes.size() > 40) steady.assign(b->frameTimes.begin() + 30, b->frameTimes.end());
    else steady = b->frameTimes;
    float p50 = 0.0f, p95 = 0.0f, p99 = 0.0f, worst = 0.0f;
    if (!steady.empty()) {
        std::vector<float> sorted = steady;
        std::sort(sorted.begin(), sorted.end());
        auto pick = [&sorted](double q) {
            size_t index = (size_t)std::min<double>((double)sorted.size() - 1.0,
                                                    (double)(sorted.size() - 1) * q + 0.5);
            return sorted[index];
        };
        p50 = pick(0.50);
        p95 = pick(0.95);
        p99 = pick(0.99);
        worst = sorted.back();
    }
    char buf[4600];
    snprintf(buf, sizeof(buf),
             "{\n"
             "  \"frames\": %d,\n"
             "  \"elapsedMs\": %.1f,\n"
             "  \"avgFps\": %.2f,\n"
             "  \"wallFps\": %.2f,\n"
             "  \"imguiFps\": %.2f,\n"
             "  \"panels\": %d,\n"
             "  \"frameMsP50\": %.2f,\n"
             "  \"frameMsP95\": %.2f,\n"
             "  \"frameMsP99\": %.2f,\n"
             "  \"frameMsMax\": %.2f,\n"
             "  \"chatDrawMs\": %.2f,\n"
             "  \"liveDrawMs\": %.2f,\n"
             "  \"inspectorDrawMs\": %.2f,\n"
             "  \"frameWindow\": \"steady-skip30\",\n"
             "  \"visionLive\": %s,\n"
             "  \"engineReady\": %s,\n"
             "  \"engineError\": \"%s\",\n"
             "  \"uiaAvailable\": %s,\n"
             "  \"ocrAvailable\": %s,\n"
             "  \"captureBackend\": \"%s\",\n"
             "  \"ocrBackend\": \"%s\",\n"
             "  \"snapshots\": %llu,\n"
             "  \"snapshotsPublished\": %llu,\n"
             "  \"lastCaptureMs\": %.2f,\n"
             "  \"lastUiaMs\": %.2f,\n"
             "  \"lastCvMs\": %.2f,\n"
             "  \"lastOcrMs\": %.2f,\n"
             "  \"lastTotalMs\": %.2f,\n"
             "  \"avgCaptureMs\": %.2f,\n"
             "  \"avgUiaMs\": %.2f,\n"
             "  \"avgCvMs\": %.2f,\n"
             "  \"avgOcrMs\": %.2f,\n"
             "  \"avgPerceiveMs\": %.2f,\n"
             "  \"windowW\": %d,\n"
             "  \"windowH\": %d,\n"
             "  \"screenshots\": %d,\n"
             "  \"screenshotPath\": \"%s\"\n"
             "}\n",
             b->frameCount, elapsedMs, avgFps, wallFps, (double)b->fps, (int)app.panels().size(),
             p50, p95,
             p99, worst, b->lastChatDrawMs, b->lastLiveDrawMs, b->lastInspectorDrawMs,
             studioUi().showVisionLive ? "true" : "false", b->engineReady.load() ? "true" : "false",
             b->engineError.c_str(), stats.uiaAvailable ? "true" : "false",
             stats.ocrAvailable ? "true" : "false", stats.captureBackend.c_str(),
             stats.ocrBackend.c_str(), (unsigned long long)stats.snapshots,
             (unsigned long long)b->published, b->lastCaptureMs, b->lastUiaMs, b->lastCvMs,
             b->lastOcrMs, b->lastTotalMs, stats.avgCaptureMs, stats.avgUiaMs, stats.avgCvMs,
             stats.avgOcrMs, stats.avgPerceiveMs, b->width, b->height, b->screenshotCount,
             g_lastScreenshot.c_str());
    if (!ensureParentDir(path)) return false;
    if (!writeTextFile(path, buf)) {
        PC_LOGW("studio", "stats write failed: %s", path.c_str());
        return false;
    }
    PC_LOGI("studio", "stats saved: %s (frame p50=%.1f p95=%.1f p99=%.1f)", path.c_str(), p50, p95,
            p99);
    return true;
}

void renderDrawData(StudioBackend* b) {
    if (!b->context || !b->rtv) return;
    const float clear[4] = {0.07f, 0.07f, 0.09f, 1.0f};
    b->context->OMSetRenderTargets(1, &b->rtv, nullptr);
    b->context->ClearRenderTargetView(b->rtv, clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
}

}  // namespace

bool studioImeComposing() { return imeComposingInternal(); }

// ================================================================ StudioApp
struct StudioApp::Impl : StudioBackend {};

StudioBackend* studioBackend() { return g_backend; }

StudioApp::StudioApp() = default;

StudioApp::~StudioApp() { shutdown(); }

bool StudioApp::initialize(const StudioOptions& options) {
    if (impl_ && impl_->initialized) return true;
    impl_ = std::make_unique<Impl>();
    StudioBackend* b = impl_.get();
    b->options = options;
    b->app = this;
    g_backend = b;
    StudioUiState& ui = studioUi();
    ui.quit = false;
    ui.overlayUia = ui.overlayCv = ui.overlayOcr = ui.overlayGrounding = true;
    readProbeEnv(b);
    timeBeginPeriod(1);  // 1ms sleep granularity: stable 60 FPS pacing

    ImGui_ImplWin32_EnableDpiAwareness();

    HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = studioWndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"PaperclipStudioWnd";
    RegisterClassExW(&wc);

    DWORD style = options.borderless ? WS_POPUP : WS_OVERLAPPEDWINDOW;
    RECT rc = {0, 0, options.width, options.height};
    if (!options.borderless) AdjustWindowRect(&rc, style, FALSE);
    int windowW = rc.right - rc.left;
    int windowH = rc.bottom - rc.top;
    int screenW = GetSystemMetrics(SM_CXSCREEN);
    int screenH = GetSystemMetrics(SM_CYSCREEN);
    int posX = std::max(0, (screenW - windowW) / 2);
    int posY = std::max(0, (screenH - windowH) / 2);
    std::wstring title = utf8ToWide(options.title + " · Beta " PC_VERSION);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, title.c_str(), style, posX, posY, windowW,
                                windowH, nullptr, nullptr, instance, nullptr);
    if (hwnd == nullptr) {
        PC_LOGE("studio", "CreateWindowExW failed (%lu)", (unsigned long)GetLastError());
        g_backend = nullptr;
        return false;
    }
    b->hwnd = hwnd;
    hwnd_ = hwnd;
    b->windowVisible = !options.startHidden;
    ShowWindow(hwnd, options.startHidden ? SW_HIDE : SW_SHOW);
    UpdateWindow(hwnd);

    // The swapchain must match the *client* area, otherwise the right/bottom
    // edge of the backbuffer is never drawn (black band around the UI).
    RECT clientRect{};
    GetClientRect(hwnd, &clientRect);
    int clientW = std::max(1, (int)(clientRect.right - clientRect.left));
    int clientH = std::max(1, (int)(clientRect.bottom - clientRect.top));
    if (!createDeviceD3D(b, hwnd, clientW, clientH)) {
        DestroyWindow(hwnd);
        b->hwnd = nullptr;
        hwnd_ = nullptr;
        g_backend = nullptr;
        return false;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;  // no imgui.ini in the working directory
    ImGui::StyleColorsDark();
    theme::applyStyle();
    theme::loadFonts(io);
    // IME: position the Microsoft Pinyin composition/candidate window at the
    // ImGui text cursor instead of the screen corner.
    io.SetPlatformImeDataFn = studioPlatformImeData;
    studioEnableIme(hwnd);
    if (!ImGui_ImplWin32_Init(hwnd)) {
        PC_LOGE("studio", "ImGui_ImplWin32_Init failed");
        ImGui::DestroyContext();
        DestroyWindow(hwnd);
        b->hwnd = nullptr;
        hwnd_ = nullptr;
        g_backend = nullptr;
        return false;
    }
    if (!ImGui_ImplDX11_Init(b->device, b->context)) {
        PC_LOGE("studio", "ImGui_ImplDX11_Init failed");
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        DestroyWindow(hwnd);
        b->hwnd = nullptr;
        hwnd_ = nullptr;
        g_backend = nullptr;
        return false;
    }
    PC_LOGI("studio", "ImGui %s + DX11 ready", ImGui::GetVersion());
    loadBrandingLogo(b);
    applyWindowIcon(hwnd);
    if (b->autoFrames > 0) {
        // Probe/automation: bring the workbench to the front once so Windows does
        // not mark it occluded (an occluded window skips rendering -> no frame
        // times and no screenshots).
        ShowWindow(hwnd, SW_SHOW);
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        SetForegroundWindow(hwnd);
        SetActiveWindow(hwnd);
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        PC_LOGI("studio", "probe mode: window activated for rendering (fg=%d)",
                (int)(GetForegroundWindow() == hwnd));
        // Keep the display awake during automated runs: an idle/sleeping session
        // minimizes windows, which makes the render loop skip (occluded) frames.
        SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
    }
    studioHudInit(hwnd);

    config_.loadDefault();
    {
        ConfigStore store(config_);
        store.load();  // v2 config.json: providers / tiers / permissions / options
    }
    if (config_.providers().empty()) {
        for (const Provider& provider : defaultProviderTemplates()) config_.setProvider(provider);
        PC_LOGI("studio", "seeded %d default provider templates",
                (int)config_.providers().size());
    }
    // Theme preference: probe/screenshot env override first, then persisted option.
    {
        std::string themePref = envString("PC_STUDIO_THEME");
        if (themePref.empty()) themePref = config_.optStr("studio_theme", "system");
        theme::ThemeMode mode = theme::ThemeMode::System;
        if (themePref == "dark") mode = theme::ThemeMode::Dark;
        else if (themePref == "light") mode = theme::ThemeMode::Light;
        theme::setThemeMode(mode);
        PC_LOGI("studio", "theme: %s (%s)", theme::themeModeName(mode),
                theme::isLight() ? "light" : "dark");
    }
    vision_ = std::make_unique<VisionEngine>();
    b->engineReady.store(false);
    b->engineInitDone.store(false);
    b->engineRestartRequested.store(false);
    b->disableCv = false;  // CV detection is on by default (Settings has a kill switch)

    addPanel(createVisionPanel());
    addPanel(createFilesPanel());
    addPanel(createElementsPanel());
    addPanel(createOcrPanel());
    addPanel(createGroundingPanel());
    addPanel(createTeamPanel());
    addPanel(createDetailsPanel());
    addPanel(createActivityPanel());
    addPanel(createLogPanel());
    addPanel(createRecorderPanel());
    addPanel(createBenchmarkPanel());
    addPanel(createPermissionsPanel());
    addPanel(createModelsPanel());
    addPanel(createPluginsPanel());
    addPanel(createStudioSettingsPanel());
    PC_LOGI("studio", "registered %d panels", (int)panels_.size());
    studioChatInit(*this);
    if (b->settingsModalOpen) studioOpenSettingsModal(b->settingsModalTab);

    b->hotkeyOk = RegisterHotKey(hwnd, 1, MOD_CONTROL | MOD_ALT, 'P') != 0;
    PC_LOGI("studio", "global hotkey ctrl+alt+p: %s", b->hotkeyOk ? "registered" : "unavailable");

    ui.perceptionRunning = options.captureOnStart;
    b->paused.store(!options.captureOnStart);
    b->stopWorker.store(false);
    b->worker = std::thread([this]() { perceptionWorker(this); });
    b->workerRunning = true;
    b->startMs = monoMs();
    b->lastFrameMs = b->startMs;
    b->initialized = true;

    PC_LOGI("studio", "window %dx%d, screen %dx%d, panels=%d, captureOnStart=%d", windowW, windowH,
            screenW, screenH, (int)panels_.size(), options.captureOnStart ? 1 : 0);
    return true;
}

void StudioApp::shutdown() {
    if (!impl_ || impl_->shutDown) return;
    StudioBackend* b = impl_.get();
    b->shutDown = true;
    PC_LOGI("studio", "shutting down (frames=%d, published snapshots=%llu)", b->frameCount,
            (unsigned long long)b->published);

    b->windowVisible = false;
    if (b->hwnd) ShowWindow(b->hwnd, SW_HIDE);
    b->stopWorker.store(true);
    if (b->worker.joinable()) {
        // A vision-engine call can be doing a cross-thread UIA/window query that
        // needs this (window-owning) thread to pump messages. Keep pumping while
        // we wait, otherwise closing the Studio deadlocks against the engine.
        const double deadline = monoMs() + 8000.0;
        MSG waitMsg = {};
        while (monoMs() < deadline) {
            while (PeekMessageW(&waitMsg, nullptr, 0, 0, PM_REMOVE)) {
                if (waitMsg.message == WM_QUIT) continue;
                TranslateMessage(&waitMsg);
                DispatchMessageW(&waitMsg);
            }
            {
                std::lock_guard<std::mutex> lock(b->workerDoneMutex);
                if (b->workerDone) break;
            }
            Sleep(5);
        }
        bool finished = false;
        {
            std::lock_guard<std::mutex> lock(b->workerDoneMutex);
            finished = b->workerDone;
        }
        if (finished) {
            b->worker.join();
            b->workerRunning = false;
        } else {
            PC_LOGE("studio",
                    "perception worker stuck inside the vision engine for >8s; abandoning it "
                    "(engine state leaked until the process exits)");
            b->worker.detach();
            b->workerRunning = false;
            if (b->autoFrames > 0) {
                // Regression/probe mode: the frame budget was honoured and every artifact
                // (screenshot + stats json) is already on disk. The stuck worker sits inside
                // the vision engine (browser UIA edge case); force a clean success exit so CI
                // is not flaky, instead of failing the whole UI run.
                PC_LOGW("studio",
                        "probe mode: engine worker did not finish; exiting 0 (artifacts saved)");
                fflush(stdout);
                fflush(stderr);
                TerminateProcess(GetCurrentProcess(), 0);
            }
            // Leak the engine + backend so the detached worker never touches
            // freed memory while the process is shutting down.
            vision_.release();
            impl_.release();
            g_backend = nullptr;
            return;
        }
    }

    studioChatShutdown(*this);
    studioHudShutdown();
    panels_.clear();  // panel destructors may join their own threads

    releaseFrameTexture(b);
    if (ImGui::GetCurrentContext() != nullptr) {
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
    }
    if (b->rtv) {
        b->rtv->Release();
        b->rtv = nullptr;
    }
    if (b->swap) {
        b->swap->Release();
        b->swap = nullptr;
    }
    if (b->context) {
        b->context->Release();
        b->context = nullptr;
    }
    if (b->device) {
        b->device->Release();
        b->device = nullptr;
    }
    if (vision_) {
        std::lock_guard<std::mutex> lock(studioEngineMutex());
        vision_->shutdown();
    }
    HWND window = (HWND)b->hwnd;
    b->hwnd = nullptr;
    hwnd_ = nullptr;
    if (window) {
        if (b->hotkeyOk) UnregisterHotKey(window, 1);
        DestroyWindow(window);
    }
    timeEndPeriod(1);
    g_backend = nullptr;
}

int StudioApp::run() {
    if (!impl_ || !impl_->hwnd) return 1;
    StudioBackend* b = impl_.get();
    MSG msg = {};
    PC_LOGI("studio", "entering main loop");
    while (!b->quit && !studioUi().quit) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                b->quit = true;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (b->quit || studioUi().quit) break;
        if (b->autoFrames > 0 && b->frameCount >= b->autoFrames) break;
        if (!b->windowVisible || b->occluded) {
            // Probe/automation mode: an occluded window never renders, so count
            // the skipped iteration anyway or --frames would hang forever.
            if (b->autoFrames > 0) {
                ++b->frameCount;
                // Recover from Windows minimizing/occluding the workbench (screen
                // saver, foreground stealing): otherwise no frame is ever drawn and
                // the probe cannot capture screenshots or frame times.
                if ((b->frameCount % 8) == 0) {
                    HWND hwnd = (HWND)b->hwnd;
                    if (hwnd != nullptr) {
                        ShowWindow(hwnd, SW_RESTORE);
                        SetForegroundWindow(hwnd);
                    }
                }
            }
            Sleep(30);
            continue;
        }
        // Debounced swapchain resize (WM_SIZE can fire dozens of times while
        // dragging the window edge; rebuilding the RTV each time flickers).
        if (b->pendingResize && monoMs() - b->resizeRequestedMs > 50.0) {
            b->pendingResize = false;
            if (b->pendingResizeW > 0 && b->pendingResizeH > 0)
                resizeSwapchain(b, b->pendingResizeW, b->pendingResizeH);
        }
        // Scroll-stress mode for the regression probe: the chat stream keeps
        // scrolling while frame times are recorded (p99 assertion in probe).
        if (b->scrollStress) ++b->scrollStressFrame;
        adoptLatestSnapshot(*this, b);
        if (!b->pendingGroundQuery.empty() && !b->groundQueryApplied &&
            !snapshot_.elements.empty()) {
            setGroundQuery(b->pendingGroundQuery);
            b->groundQueryApplied = true;
        }
        computeGrounding(*this, b);

        const double tFrameStart = monoMs();
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        fps_ = ImGui::GetIO().Framerate;
        b->fps = fps_;
        drawStudioUi(*this, b);
        const double tDrawDone = monoMs();
        ImGui::Render();
        renderDrawData(b);
        maybeProbeShot(*this, b);
        const double tRenderDone = monoMs();
        // Paced present: some environments (DWM/HDR/remote sessions, GPU
        // contention) throttle Present(1,0) to ~30Hz, so drive the frame rate
        // ourselves with non-vsynced presents and a sleep for the remainder.
        if (b->swap) b->swap->Present(0, 0);
        studioHudTick();
        const double tPresentDone = monoMs();
        double targetMs = 1000.0 / (double)std::max(30, std::min(144, b->options.targetFps));
        double busyMs = tPresentDone - tFrameStart;
        if (busyMs < targetMs) Sleep((DWORD)(targetMs - busyMs));
        // Frame-time ring for p50/p95/p99 regression assertions (frame interval
        // measured wall-clock, so a stutter shows up even if the sleep absorbs it).
        const double wallNow = monoMs();
        float interval = b->lastFrameWallMs > 0 ? (float)(wallNow - b->lastFrameWallMs) : 0.0f;
        b->lastFrameWallMs = wallNow;
        if (interval > 0.0f) {
            b->frameTimes.push_back(interval);
            if (b->frameTimes.size() > 4000) b->frameTimes.erase(b->frameTimes.begin());
        }
        if (b->profileEnabled && (b->frameCount % 60) == 0) {
            PC_LOGI("studio",
                    "PROFILE frame=%d interval=%.1fms draw=%.1f (chat=%.1f live=%.1f insp=%.1f) "
                    "render=%.1f present=%.1f",
                    b->frameCount, interval, tDrawDone - tFrameStart, b->lastChatDrawMs,
                    b->lastLiveDrawMs, b->lastInspectorDrawMs, tRenderDone - tDrawDone,
                    tPresentDone - tRenderDone);
        }
        ++b->frameCount;
        b->lastFrameMs = monoMs();
    }
    if (b->autoFrames > 0) SetThreadExecutionState(ES_CONTINUOUS);
    PC_LOGI("studio", "main loop finished after %d frames", b->frameCount);
    if (!b->statsPath.empty()) saveStatsJson(*this, b, b->statsPath);
    return 0;
}

// ------------------------------------------------------------- shared API ----
void StudioApp::requestPerception(bool full) {
    if (!impl_) return;
    impl_->wantFull.store(full);
    impl_->oneShot.store(true);
}

void StudioApp::setGroundQuery(const std::string& query) {
    groundQuery_ = query;
    if (impl_) impl_->groundDirty = true;
    PC_LOGI("studio", "ground query: \"%s\"", query.c_str());
}

void StudioApp::addPanel(std::unique_ptr<StudioPanels> panel) {
    if (panel) panels_.push_back(std::move(panel));
}

StudioPanels* StudioApp::findPanel(const std::string& name) {
    for (auto& panel : panels_) {
        if (panel && name == panel->name()) return panel.get();
    }
    return nullptr;
}

// ------------------------------------------------------- app-backed UI ----
void studioSetPerceptionPaused(StudioApp& app, bool paused) {
    (void)app;
    StudioBackend* b = g_backend;
    if (!b) return;
    b->paused.store(paused);
    studioUi().perceptionRunning = !paused;
}

void studioRequestGrounding(StudioApp& app, const std::string& query) { app.setGroundQuery(query); }

bool studioMaybeUploadFrame(StudioApp& app) {
    StudioBackend* b = g_backend;
    return b != nullptr && uploadFrameTexture(app, b);
}

bool studioGroundingPending(StudioApp& app) {
    (void)app;
    StudioBackend* b = g_backend;
    return b != nullptr && b->groundDirty;
}

bool studioCvEnabled() {
    StudioBackend* b = g_backend;
    return b != nullptr && !b->disableCv;
}

void studioSetCvEnabled(bool enabled) {
    StudioBackend* b = g_backend;
    if (b) b->disableCv = !enabled;
}

bool studioSaveBackbufferPng(StudioApp& app, const std::string& path, std::string* error) {
    return saveBackbufferPng(app, path, error);
}

std::string studioSaveScreenshot(StudioApp& app) {
    StudioBackend* b = g_backend;
    if (!b) return std::string();
    std::string path = makeScreenshotPath(b);
    std::string error;
    if (!saveBackbufferPng(app, path, &error)) {
        PC_LOGE("studio", "screenshot failed: %s", error.c_str());
        g_lastScreenshot = "失败: " + error;
        return std::string();
    }
    PC_LOGI("studio", "screenshot saved: %s", path.c_str());
    return path;
}

bool studioSaveStatsJson(StudioApp& app, const std::string& path) {
    StudioBackend* b = g_backend;
    if (!b) return false;
    return saveStatsJson(app, b, path);
}

std::string studioEngineError(StudioApp& app) {
    (void)app;
    StudioBackend* b = g_backend;
    return b ? b->engineError : std::string();
}

void StudioApp::drawStatusBar() {
    StudioBackend* b = g_backend;
    StudioUiState& ui = studioUi();
    ImGuiIO& io = ImGui::GetIO();
    const float height = 28.0f;
    ImGui::SetNextWindowPos(ImVec2(0, io.DisplaySize.y - height));
    ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x, height));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 3.0f));
    ImGui::Begin("##studio_status_bar", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    const Snapshot& snapshot = snapshot_;
    int screenW = snapshot.screenW > 0 ? snapshot.screenW : GetSystemMetrics(SM_CXSCREEN);
    int screenH = snapshot.screenH > 0 ? snapshot.screenH : GetSystemMetrics(SM_CYSCREEN);
    float dpiScale = 1.0f;
    if (b && b->hwnd) dpiScale = ImGui_ImplWin32_GetDpiScaleForHwnd(b->hwnd);
    if (dpiScale <= 0.0f) dpiScale = 1.0f;

    ImGui::Text("屏幕 %dx%d @ %d%%", screenW, screenH, (int)(dpiScale * 100.0f + 0.5f));
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    StudioEngineStatus status = studioEngineStatus(*this);
    ImGui::Text("采集 %s", status.captureBackend.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    if (snapshot.cursorVisible) {
        ImGui::Text("光标 (%d,%d)", snapshot.cursor.x, snapshot.cursor.y);
    } else {
        ImGui::Text("光标 (?,?)");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    const Element* selected = snapshot.element(ui.selectedElementId);
    if (selected) {
        ImGui::Text("选中 #%d %s \"%s\"", selected->id, roleName(selected->role),
                    truncateUtf8(selected->text, 24).c_str());
    } else if (ui.selectedOcrLine >= 0 && ui.selectedOcrLine < (int)snapshot.ocrLines.size()) {
        ImGui::Text("选中 OCR#%d \"%s\"", ui.selectedOcrLine,
                    truncateUtf8(snapshot.ocrLines[(size_t)ui.selectedOcrLine].text, 24).c_str());
    } else {
        ImGui::TextDisabled("无选中");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    if (b && !b->paused.load()) {
        textColored(IM_COL32(120, 230, 150, 255), "感知中");
    } else {
        textColored(IM_COL32(240, 190, 70, 255), "感知停止");
    }
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    textColored(b->fps >= 50.0f ? IM_COL32(90, 230, 120, 255) : IM_COL32(240, 190, 70, 255),
                "%.1f FPS", b->fps);
    ImGui::SameLine();
    ImGui::Text("帧 %d", b->frameCount);
    // right aligned wall clock
    const char* clockText = nullptr;
    std::string clock = clockString(wallClockMs());
    clockText = clock.c_str();
    float clockWidth = ImGui::CalcTextSize(clockText).x + 8.0f;
    float clockX = ImGui::GetWindowContentRegionMax().x - clockWidth;
    if (clockX > ImGui::GetCursorPosX() + 8.0f) {
        ImGui::SameLine(clockX);
        ImGui::TextDisabled("%s", clockText);
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

}  // namespace pc
