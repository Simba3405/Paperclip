// paperclip/src/studio/studio_hud.cpp
// Floating HUD: a second top-most semi-transparent Win32 window with its own
// ImGui context (so it stays visible while the agent drives other windows).
// Shows the current goal / step / last tool results and pause/stop/answer actions.
#include <windows.h>
#include <d3d11.h>
#include <dwmapi.h>

#include <cstdio>
#include <cstring>
#include <string>

#include "imgui.h"
#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/studio/app.h"

#include "studio_backend.h"
#include "studio_chat.h"
#include "studio_extras.h"
#include "studio_theme.h"
#include "studio_ui.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam,
                                                             LPARAM lParam);

namespace pc {
namespace {

constexpr int kHudWidth = 392;
constexpr int kHudHeight = 176;

struct HudState {
    HWND hwnd = nullptr;
    HWND owner = nullptr;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    IDXGISwapChain* swap = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ImGuiContext* context_ = nullptr;
    ImGuiContext* mainContext = nullptr;
    ImFont* font = nullptr;
    bool initialized = false;
    bool visible = false;
    bool forceVisible = false;
    StudioApp* app = nullptr;
    bool dragging = false;
    POINT dragCursorStart{0, 0};
    RECT dragWindowStart{0, 0, 0, 0};
    char askInput[1024] = "";
};
HudState g_hud;

std::string hudEnv(const char* name) {
    std::wstring wide = utf8ToWide(name);
    wchar_t buffer[128] = {0};
    DWORD len = GetEnvironmentVariableW(wide.c_str(), buffer, 128);
    if (len == 0 || len >= 128) return std::string();
    return wideToUtf8(std::wstring(buffer, len));
}

void hudCreateRtv() {
    if (!g_hud.swap || !g_hud.device) return;
    if (g_hud.rtv) {
        g_hud.rtv->Release();
        g_hud.rtv = nullptr;
    }
    ID3D11Texture2D* back = nullptr;
    if (SUCCEEDED(g_hud.swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back)) && back) {
        g_hud.device->CreateRenderTargetView(back, nullptr, &g_hud.rtv);
        back->Release();
    }
}

LRESULT CALLBACK hudWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    ImGuiContext* previous = ImGui::GetCurrentContext();
    if (g_hud.context_ != nullptr) ImGui::SetCurrentContext(g_hud.context_);
    const bool handled =
        g_hud.context_ != nullptr && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp);
    ImGui::SetCurrentContext(previous);
    if (handled) return true;
    switch (msg) {
        case WM_SIZE:
            if (wp != SIZE_MINIMIZED) {
                if (g_hud.swap) g_hud.swap->ResizeBuffers(0, (UINT)LOWORD(lp), (UINT)HIWORD(lp),
                                                         DXGI_FORMAT_UNKNOWN, 0);
                hudCreateRtv();
            }
            return 0;
        case WM_LBUTTONDOWN: {
            // drag by the whole window (it has no title bar)
            POINT pt = {(short)LOWORD(lp), (short)HIWORD(lp)};
            if (pt.y < 30) {
                g_hud.dragging = true;
                GetCursorPos(&g_hud.dragCursorStart);
                GetWindowRect(hwnd, &g_hud.dragWindowStart);
                SetCapture(hwnd);
            }
            return 0;
        }
        case WM_MOUSEMOVE:
            if (g_hud.dragging) {
                POINT now;
                GetCursorPos(&now);
                const int dx = now.x - g_hud.dragCursorStart.x;
                const int dy = now.y - g_hud.dragCursorStart.y;
                SetWindowPos(hwnd, HWND_TOPMOST, g_hud.dragWindowStart.left + dx,
                             g_hud.dragWindowStart.top + dy, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
            }
            return 0;
        case WM_LBUTTONUP:
            if (g_hud.dragging) {
                g_hud.dragging = false;
                ReleaseCapture();
            }
            return 0;
        case WM_CLOSE:
            studioHudSetVisible(false);
            return 0;
        case WM_DESTROY:
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool hudLoadFont(ImGuiIO& io) {
    // Same coverage as the main window: full CJK (plus the rare BMP/ExtB chars
    // the HUD may show in a goal/action line), so the floating window never
    // renders mojibake.
    static ImVector<ImWchar> ranges;
    ImFontGlyphRangesBuilder builder;
    builder.AddRanges(io.Fonts->GetGlyphRangesChineseFull());
    builder.AddText("任务目标步骤正在点击暂停继续停止回到主窗回答提交输入执行结果失败成功");
    builder.BuildRanges(&ranges);
    const char* candidates[] = {"C:\\Windows\\Fonts\\msyh.ttc",
                                "C:\\Windows\\Fonts\\simhei.ttf",
                                "C:\\Windows\\Fonts\\simsun.ttc"};
    ImFontConfig config;
    config.OversampleH = 2;
    config.OversampleV = 1;
    for (const char* path : candidates) {
        if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) continue;
        ImFont* font = io.Fonts->AddFontFromFileTTF(path, 15.0f, &config, ranges.Data);
        if (font != nullptr) {
            g_hud.font = font;
            break;
        }
    }
    if (g_hud.font == nullptr) g_hud.font = io.Fonts->AddFontDefault();
    // SimSun fallback for GB18030 rare BMP chars the main font may lack.
    const char* simsun = "C:\\Windows\\Fonts\\simsun.ttc";
    if (g_hud.font != nullptr && GetFileAttributesA(simsun) != INVALID_FILE_ATTRIBUTES) {
        ImFontConfig fallback;
        fallback.MergeMode = true;
        fallback.OversampleH = 1;
        fallback.OversampleV = 1;
        io.Fonts->AddFontFromFileTTF(simsun, 15.0f, &fallback, ranges.Data);
    }
#if defined(IMGUI_USE_WCHAR32)
    // CJK ExtB (e.g. 𠮷) for goal strings; only the needed chars keep the atlas small.
    const char* extPath = "C:\\Windows\\Fonts\\simsunb.ttf";
    if (g_hud.font != nullptr && GetFileAttributesA(extPath) != INVALID_FILE_ATTRIBUTES) {
        static ImVector<ImWchar> extRanges;
        if (extRanges.empty()) {
            ImFontGlyphRangesBuilder extBuilder;
            extBuilder.AddText("𠮷𪚥𠀀𠮬");
            extBuilder.BuildRanges(&extRanges);
        }
        ImFontConfig extConfig;
        extConfig.MergeMode = true;
        extConfig.OversampleH = 1;
        extConfig.OversampleV = 1;
        io.Fonts->AddFontFromFileTTF(extPath, 15.0f, &extConfig, extRanges.Data);
    }
#endif
    // The HUD has its own ImGui context/atlas: build it before the first frame.
    io.Fonts->TexDesiredWidth = 4096;
    io.Fonts->Build();
    return g_hud.font != nullptr;
}
void drawHudFrame() {
    StudioChat& chat = studioChat();
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleColor(ImGuiCol_WindowBg,
                          ImGui::ColorConvertU32ToFloat4(theme::hudSurface()));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f, 8.0f));
    ImGui::Begin("##hud", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
    if (g_hud.font) ImGui::PushFont(g_hud.font);
    // title row
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kAccent));
    ImGui::TextUnformatted("Paperclip Agent");
    ImGui::PopStyleColor();
    ImGui::SameLine();
    ImGui::TextDisabled("步 %d · 工具 %d", chat.steps, chat.toolCalls);
    ImGui::SameLine(io.DisplaySize.x - 168.0f);
    if (theme::ghostButton(chat.hudPaused ? "继续" : "暂停", ImVec2(56.0f, 22.0f))) {
        chat.hudPaused = !chat.hudPaused;
        if (g_hud.app) studioSetPerceptionPaused(*g_hud.app, chat.hudPaused);
    }
    ImGui::SameLine();
    if (chat.running.load()) {
        if (theme::ghostButton(chat.stopping ? "停止中" : "停止", ImVec2(48.0f, 22.0f),
                              !chat.stopping)) {
            if (g_hud.app) studioChatStop(*g_hud.app);
        }
    } else {
        theme::ghostButton("停止", ImVec2(48.0f, 22.0f), false);
    }
    ImGui::SameLine();
    if (theme::ghostButton("主窗", ImVec2(48.0f, 22.0f))) {
        if (g_hud.owner) {
            ShowWindow(g_hud.owner, SW_SHOW);
            SetForegroundWindow(g_hud.owner);
        }
        studioHudSetVisible(false);
    }
    // goal
    std::string goal;
    std::string action;
    std::string lastOne;
    std::string lastTwo;
    {
        std::lock_guard<std::mutex> lock(chat.mutex);
        action = chat.lastStatus;
        lastOne = chat.hudLastOne;
        lastTwo = chat.hudLastTwo;
    }
    goal = chat.hudGoal.empty() ? chat.sessionTitle : chat.hudGoal;
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kText));
    ImGui::PushTextWrapPos(io.DisplaySize.x - 12.0f);
    ImGui::Text("目标: %s", truncateUtf8(goal, 80).c_str());
    if (!action.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::Text("正在: %s", truncateUtf8(action, 90).c_str());
        ImGui::PopStyleColor();
    }
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    if (!lastTwo.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        ImGui::TextUnformatted(truncateUtf8(lastTwo, 110).c_str());
        ImGui::PopStyleColor();
    }
    if (!lastOne.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextFaint));
        ImGui::TextUnformatted(truncateUtf8(lastOne, 110).c_str());
        ImGui::PopStyleColor();
    }
    // <ask> dialog
    if (chat.permissionPending) {
        // The modal lives in the main window; the HUD only points at it so the
        // operator is not left staring at a paused agent.
        ImGui::Separator();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kWarn));
        ImGui::TextUnformatted(("需要授权: " + std::string(permissionKindName(chat.permissionRequest.kind)) +
                                " · " + chat.permissionRequest.tool)
                                   .c_str());
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kTextDim));
        ImGui::TextUnformatted("在主窗口点「允许一次 / 一直允许 / 拒绝」");
        ImGui::PopStyleColor();
    }
    if (chat.askPending) {
        ImGui::Separator();
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kWarn));
        ImGui::TextUnformatted(("Agent 提问: " + truncateUtf8(chat.askQuestion, 70)).c_str());
        ImGui::PopStyleColor();
        ImGui::SetNextItemWidth(io.DisplaySize.x - 108.0f);
        if (ImGui::InputTextWithHint("##ask", "输入回答后回车", g_hud.askInput, sizeof(g_hud.askInput),
                                     ImGuiInputTextFlags_EnterReturnsTrue)) {
            if (g_hud.askInput[0] != '\0') {
                studioChatSubmitAsk(g_hud.askInput);
                g_hud.askInput[0] = '\0';
            }
        }
        ImGui::SameLine();
        if (theme::primaryButton("提交", ImVec2(88.0f, 24.0f))) {
            studioChatSubmitAsk(g_hud.askInput);
            g_hud.askInput[0] = '\0';
        }
    }
    if (g_hud.font) ImGui::PopFont();
    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
}

void hudRenderFrame() {
    ImGuiContext* previous = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(g_hud.context_);
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    drawHudFrame();
    ImGui::Render();
    if (g_hud.rtv && g_hud.context) {
        const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g_hud.context->OMSetRenderTargets(1, &g_hud.rtv, nullptr);
        g_hud.context->ClearRenderTargetView(g_hud.rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    }
    if (g_hud.swap) g_hud.swap->Present(0, 0);
    ImGui::SetCurrentContext(previous);
}

}  // namespace

bool studioHudInit(void* ownerHwnd) {
    if (g_hud.initialized) return true;
    g_hud.owner = (HWND)ownerHwnd;
    HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = hudWndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"PaperclipStudioHudWnd";
    RegisterClassExW(&wc);
    RECT work{0, 0, kHudWidth, kHudHeight};
    int x = 24;
    int y = GetSystemMetrics(SM_CYSCREEN) - kHudHeight - 64;
    g_hud.hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName,
                                 L"Paperclip HUD", WS_POPUP, x, y, kHudWidth, kHudHeight, nullptr,
                                 nullptr, instance, nullptr);
    if (!g_hud.hwnd) {
        PC_LOGE("studio", "HUD window creation failed");
        return false;
    }
    SetLayeredWindowAttributes(g_hud.hwnd, 0, 238, LWA_ALPHA);
    {
        HICON icon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1),
                                       IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                       GetSystemMetrics(SM_CYSMICON), 0);
        if (icon != nullptr) {
            SendMessageW(g_hud.hwnd, WM_SETICON, ICON_SMALL, (LPARAM)icon);
            SendMessageW(g_hud.hwnd, WM_SETICON, ICON_BIG, (LPARAM)icon);
        }
    }
    // Remove the black DWM frame/shadow and clip the popup to rounded corners so the
    // floating HUD has no dark border against the desktop.
    {
        DWORD policy = DWMNCRP_DISABLED;
        DwmSetWindowAttribute(g_hud.hwnd, DWMWA_NCRENDERING_POLICY, &policy, sizeof(policy));
        HRGN region = CreateRoundRectRgn(0, 0, kHudWidth + 1, kHudHeight + 1, 20, 20);
        if (region != nullptr) SetWindowRgn(g_hud.hwnd, region, TRUE);
    }
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Width = kHudWidth;
    sd.BufferDesc.Height = kHudHeight;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 30;
    sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = g_hud.hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                  D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL got{};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                               levels, 3, D3D11_SDK_VERSION, &sd, &g_hud.swap,
                                               &g_hud.device, &got, &g_hud.context);
    if (FAILED(hr)) {
        PC_LOGE("studio", "HUD D3D11 init failed hr=0x%08lx", (unsigned long)hr);
        DestroyWindow(g_hud.hwnd);
        g_hud.hwnd = nullptr;
        return false;
    }
    hudCreateRtv();
    g_hud.mainContext = ImGui::GetCurrentContext();
    g_hud.context_ = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_hud.context_);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2((float)kHudWidth, (float)kHudHeight);
    theme::applyStyle();
    hudLoadFont(io);
    if (!ImGui_ImplWin32_Init(g_hud.hwnd) || !ImGui_ImplDX11_Init(g_hud.device, g_hud.context)) {
        PC_LOGE("studio", "HUD ImGui backend init failed");
        ImGui::DestroyContext(g_hud.context_);
        g_hud.context_ = nullptr;
        DestroyWindow(g_hud.hwnd);
        g_hud.hwnd = nullptr;
        return false;
    }
    ImGui::SetCurrentContext(g_hud.mainContext);
    ShowWindow(g_hud.hwnd, SW_HIDE);
    g_hud.initialized = true;
    g_hud.forceVisible = hudEnv("PC_STUDIO_HUD") == "1";
    PC_LOGI("studio", "floating HUD ready (force=%d)", g_hud.forceVisible ? 1 : 0);
    return true;
}

void studioHudShutdown() {
    if (!g_hud.initialized) return;
    g_hud.initialized = false;
    if (g_hud.context_ != nullptr) {
        ImGui::SetCurrentContext(g_hud.context_);
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext(g_hud.context_);
        g_hud.context_ = nullptr;
    }
    ImGui::SetCurrentContext(g_hud.mainContext);
    if (g_hud.rtv) g_hud.rtv->Release();
    if (g_hud.swap) g_hud.swap->Release();
    if (g_hud.context) g_hud.context->Release();
    if (g_hud.device) g_hud.device->Release();
    g_hud.rtv = nullptr;
    g_hud.swap = nullptr;
    g_hud.context = nullptr;
    g_hud.device = nullptr;
    if (g_hud.hwnd) DestroyWindow(g_hud.hwnd);
    g_hud.hwnd = nullptr;
}

void studioHudSetVisible(bool visible) {
    if (!g_hud.initialized) return;
    g_hud.visible = visible;
    ShowWindow(g_hud.hwnd, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
    if (visible) {
        const int x = 24;
        const int y = GetSystemMetrics(SM_CYSCREEN) - kHudHeight - 72;
        SetWindowPos(g_hud.hwnd, HWND_TOPMOST, x, y, kHudWidth, kHudHeight,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
}

bool studioHudIsOpen() { return g_hud.initialized && g_hud.visible; }

void studioHudTick() {
    if (!g_hud.initialized) return;
    StudioChat& chat = studioChat();
    if (g_hud.app == nullptr) {
        StudioBackend* backend = studioBackend();
        g_hud.app = backend ? backend->app : nullptr;
    }
    if (studioSettingsModalOpen()) {
        if (g_hud.visible) studioHudSetVisible(false);
        return;
    }
    const bool foregroundOurs = g_hud.owner && GetForegroundWindow() == g_hud.owner;
    const bool want = chat.hudEnabled &&
                      (g_hud.forceVisible || !foregroundOurs || chat.running.load());
    if (want != g_hud.visible) studioHudSetVisible(want);
    if (!g_hud.visible) return;
    hudRenderFrame();
    // recent tool results for the last two lines
    std::lock_guard<std::mutex> lock(chat.mutex);
    int listed = 0;
    for (int i = (int)chat.entries.size() - 1; i >= 0 && listed < 2; --i) {
        const ChatEntry& entry = chat.entries[(size_t)i];
        if (entry.role != ChatRole::Tool && entry.role != ChatRole::Command) continue;
        char line[256];
        snprintf(line, sizeof(line), "%s %s  %s", entry.toolName.c_str(),
                 entry.ok ? "ok" : "fail",
                 truncateUtf8(entry.observation.empty() ? entry.argsSummary : entry.observation,
                              90)
                     .c_str());
        if (listed == 0) chat.hudLastOne = line;
        else chat.hudLastTwo = line;
        ++listed;
    }
}

}  // namespace pc
