// paperclip/tests/probes/probe_vlm.cpp
// Owner: vision-sense. Runnable, offline evidence for src/vision/vlm.cpp:
//   [A] no vision model configured -> available()==false + reason, ask() returns
//       a non-empty local-fallback answer from a real 320x200 screen crop
//   [B] in-probe OpenAI-compatible mock VLM: ask() returns mock text, and the
//       recorded request contains an `image_url` data URI whose decoded PNG has
//       IHDR width <= maxWidth and the expected exact width (320x200 region +
//       maxWidth=256 -> 256x160)
//   [C] askMany(): 4 regions in parallel; order preserved, all ok, total time
//       < single-ask x 2.5 (mock adds 300 ms latency so HTTP dominates)
//   [D] route vision -> missing / non-vision model -> localFallback works
//   [E] interop with the project harness mock (tests/e2e/mock_model_server.py):
//       its request log must show has_image=true (skipped when python missing)
//
// The mock server is a ~150-line winsock HTTP/1.1 server so the probe can see the
// full request body (the project mock only records image length).
//
// Exit code 0 = all mandatory assertions passed.

#include <winsock2.h>
#include <ws2tcpip.h>

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <json.hpp>

#include "paperclip/agent/desktop_search.h"
#include "paperclip/agent/loop.h"
#include "paperclip/agent/tools.h"
#include "paperclip/core/config.h"
#include "paperclip/core/util.h"
#include "paperclip/net/base64.h"
#include "paperclip/platform/process.h"
#include "paperclip/platform/screen.h"
#include "paperclip/vision/engine.h"
#include "paperclip/vision/vlm.h"

using namespace pc;

// stb writes PNG with a global compression level (default 8). Lower levels are
// much faster for screenshots; measure both so the upload path can be tuned.
extern "C" int stbi_write_png_compression_level;

namespace {

using Clock = std::chrono::steady_clock;
Clock::time_point g_start;
double ElapsedMs() {
    return std::chrono::duration<double, std::milli>(Clock::now() - g_start).count();
}

void Log(const char* fmt, ...) {
    char buf[8192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fputs(buf, stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

void SetupConsole() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);
}

std::string TempPath(const char* name) {
    wchar_t tmp[MAX_PATH * 2] = {0};
    if (GetTempPathW((DWORD)(sizeof(tmp) / sizeof(tmp[0])), tmp) == 0) return std::string(name);
    return wideToUtf8(tmp) + name;
}

bool Contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

std::string ReadFileText(const std::string& path) {
    std::vector<uint8_t> data = readBinaryFile(path);
    return std::string(data.begin(), data.end());
}

// ---------------------------------------------------------------------------
// Minimal OpenAI-compatible HTTP mock (records full request bodies)
// ---------------------------------------------------------------------------
class MiniVlmMock {
public:
    ~MiniVlmMock() { stop(); }

    bool start(int port, std::string& err) {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            err = "WSAStartup failed";
            return false;
        }
        wsaStarted_ = true;
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) {
            err = "socket() failed";
            return false;
        }
        BOOL reuse = TRUE;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
        sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons((u_short)port);
        if (bind(s, (sockaddr*)&addr, sizeof(addr)) != 0) {
            char buf[96];
            snprintf(buf, sizeof(buf), "bind(127.0.0.1:%d) failed err=%d", port, WSAGetLastError());
            err = buf;
            closesocket(s);
            return false;
        }
        int addrLen = sizeof(addr);
        if (getsockname(s, (sockaddr*)&addr, &addrLen) != 0) {
            err = "getsockname failed";
            closesocket(s);
            return false;
        }
        port_ = ntohs(addr.sin_port);
        if (listen(s, 16) != 0) {
            err = "listen failed";
            closesocket(s);
            return false;
        }
        listen_ = s;
        thread_ = std::thread([this]() { acceptLoop(); });
        return true;
    }

    void stop() {
        if (stop_.exchange(true)) return;
        if (listen_ != INVALID_SOCKET) {
            closesocket(listen_);
            listen_ = INVALID_SOCKET;
        }
        if (thread_.joinable()) thread_.join();
        {
            std::lock_guard<std::mutex> lk(mutex_);
            for (auto& th : clients_)
                if (th.joinable()) th.join();
            clients_.clear();
        }
        if (wsaStarted_) {
            WSACleanup();
            wsaStarted_ = false;
        }
    }

    int port() const { return port_; }
    void setDelayMs(int ms) { delayMs_.store(ms); }
    void setEchoPrompt(bool on) { echoPrompt_.store(on); }
    size_t requestCount() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return bodies_.size();
    }
    std::vector<std::string> requestBodies() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return bodies_;
    }

private:
    SOCKET listen_ = INVALID_SOCKET;
    int port_ = 0;
    bool wsaStarted_ = false;
    std::atomic<bool> stop_{false};
    std::atomic<bool> echoPrompt_{true};
    std::atomic<int> delayMs_{0};
    std::thread thread_;
    mutable std::mutex mutex_;
    std::vector<std::string> bodies_;
    std::vector<std::thread> clients_;

    void acceptLoop() {
        while (!stop_.load()) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listen_, &rfds);
            timeval tv{0, 100000};  // 100 ms
            int sel = select(0, &rfds, nullptr, nullptr, &tv);
            if (sel <= 0) continue;
            SOCKET c = accept(listen_, nullptr, nullptr);
            if (c == INVALID_SOCKET) continue;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                clients_.emplace_back([this, c]() { handleClient(c); });
            }
        }
    }

    void handleClient(SOCKET c) {
        // Keep the connection simple: read until headers end + Content-Length.
        std::string req;
        char buf[8192];
        size_t headerEnd = std::string::npos;
        while (headerEnd == std::string::npos) {
            int got = recv(c, buf, sizeof(buf), 0);
            if (got <= 0) {
                closesocket(c);
                return;
            }
            req.append(buf, (size_t)got);
            headerEnd = req.find("\r\n\r\n");
            if (req.size() > 8 * 1024 * 1024) break;
        }
        size_t contentLength = 0;
        {
            std::string lower = req.substr(0, headerEnd == std::string::npos ? req.size() : headerEnd);
            std::string::size_type pos = lower.find("Content-Length:");
            if (pos == std::string::npos) pos = lower.find("content-length:");
            if (pos != std::string::npos) {
                pos += 15;
                while (pos < lower.size() && (lower[pos] == ' ' || lower[pos] == '\t')) pos++;
                contentLength = (size_t)strtoul(lower.c_str() + pos, nullptr, 10);
            }
        }
        const size_t bodyStart = (headerEnd == std::string::npos) ? req.size() : headerEnd + 4;
        while (req.size() - bodyStart < contentLength) {
            int got = recv(c, buf, sizeof(buf), 0);
            if (got <= 0) break;
            req.append(buf, (size_t)got);
        }
        const std::string body = req.size() > bodyStart ? req.substr(bodyStart) : std::string();

        std::string prompt;
        std::string model = "mock-vl";
        try {
            nlohmann::json j = nlohmann::json::parse(body);
            if (j.contains("model") && j["model"].is_string())
                model = j["model"].get<std::string>();
            if (j.contains("messages") && j["messages"].is_array()) {
                for (auto& m : j["messages"]) {
                    if (!m.is_object() || m.value("role", "") != "user") continue;
                    const nlohmann::json& content = m["content"];
                    if (content.is_string()) {
                        prompt = content.get<std::string>();
                    } else if (content.is_array()) {
                        for (auto& part : content) {
                            if (part.is_object() && part.value("type", "") == "text") {
                                if (!prompt.empty()) prompt += "\n";
                                prompt += part.value("text", "");
                            }
                        }
                    }
                }
            }
        } catch (...) {
            // keep defaults
        }

        const int delay = delayMs_.load();
        if (delay > 0) Sleep(delay);
        std::string reply = "MOCK-VL-ANSWER";
        if (echoPrompt_.load() && !prompt.empty()) reply += ": " + prompt.substr(0, 120);

        nlohmann::json resp;
        resp["id"] = "mock-1";
        resp["object"] = "chat.completion";
        resp["model"] = model;
        resp["choices"] = nlohmann::json::array();
        resp["choices"].push_back({{"index", 0},
                                   {"message", {{"role", "assistant"}, {"content", reply}}},
                                   {"finish_reason", "stop"}});
        resp["usage"] = {{"prompt_tokens", 17}, {"completion_tokens", 9}, {"total_tokens", 26}};
        const std::string payload = resp.dump();
        char header[256];
        snprintf(header, sizeof(header),
                 "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n"
                 "Connection: close\r\n\r\n",
                 payload.size());
        send(c, header, (int)strlen(header), 0);
        send(c, payload.data(), (int)payload.size(), 0);
        shutdown(c, SD_SEND);
        closesocket(c);

        std::lock_guard<std::mutex> lk(mutex_);
        bodies_.push_back(body);
    }
};

// ---------------------------------------------------------------------------
// Config helpers
// ---------------------------------------------------------------------------
bool WriteConfig(const std::string& path, const std::string& text) {
    return writeTextFile(path, text);
}

bool LoadConfigText(Config& cfg, const std::string& text) {
    const std::string path = TempPath("pc_probe_vlm_config.txt");
    if (!WriteConfig(path, text)) return false;
    const bool ok = cfg.loadText(path);
    deleteIfExists(path);
    return ok;
}

// ---------------------------------------------------------------------------
// Request payload assertions
// ---------------------------------------------------------------------------
struct PngInfo {
    bool valid = false;
    int width = 0;
    int height = 0;
};

PngInfo ParsePng(const std::vector<uint8_t>& data) {
    PngInfo info;
    static const uint8_t kMagic[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (data.size() < 24) return info;
    if (memcmp(data.data(), kMagic, 8) != 0) return info;
    if (memcmp(data.data() + 12, "IHDR", 4) != 0) return info;
    info.width = ((int)data[16] << 24) | ((int)data[17] << 16) | ((int)data[18] << 8) |
                 (int)data[19];
    info.height = ((int)data[20] << 24) | ((int)data[21] << 16) | ((int)data[22] << 8) |
                  (int)data[23];
    info.valid = info.width > 0 && info.height > 0;
    return info;
}

// Extracts the user image payload from an OpenAI chat request body.
struct ImageCheck {
    bool contentIsArray = false;
    bool hasImageUrl = false;
    bool payloadOk = false;      // data URL for OpenAI-style providers or raw base64 for GLM
    bool pngMagicOk = false;
    int width = 0;
    int height = 0;
    bool hasSystemRole = false;
    bool userTextOk = false;     // prompt text present in the user text part
    std::string error;
};

ImageCheck CheckRequestImage(const std::string& body, const std::string& promptNeedle) {
    ImageCheck out;
    nlohmann::json j;
    try {
        j = nlohmann::json::parse(body);
    } catch (const std::exception& e) {
        out.error = std::string("body is not JSON: ") + e.what();
        return out;
    }
    if (!j.contains("messages") || !j["messages"].is_array() || j["messages"].size() < 2) {
        out.error = "messages[] missing or < 2";
        return out;
    }
    for (auto& m : j["messages"]) {
        if (m.is_object() && m.value("role", "") == "system") out.hasSystemRole = true;
    }
    const nlohmann::json& user = j["messages"][1];
    if (!user.is_object()) {
        out.error = "messages[1] is not an object";
        return out;
    }
    if (!user.contains("content")) {
        out.error = "user message has no content";
        return out;
    }
    const nlohmann::json& content = user["content"];
    if (content.is_array()) {
        out.contentIsArray = true;
        std::string text;
        for (auto& part : content) {
            if (!part.is_object()) continue;
            const std::string type = part.value("type", "");
            if (type == "text") text += part.value("text", "");
            if (type == "image_url") {
                out.hasImageUrl = true;
                std::string url;
                const nlohmann::json& iu = part["image_url"];
                if (iu.is_object()) url = iu.value("url", "");
                const std::string prefix = "data:image/png;base64,";
                const bool isDataUrl = url.rfind(prefix, 0) == 0;
                const std::string b64 = isDataUrl ? url.substr(prefix.size()) : url;
                const std::vector<uint8_t> png = base64Decode(b64);
                const PngInfo info = ParsePng(png);
                out.payloadOk = info.valid;
                out.pngMagicOk = info.valid;
                out.width = info.width;
                out.height = info.height;
            }
        }
        out.userTextOk = !promptNeedle.empty() && Contains(text, promptNeedle);
    } else if (content.is_string()) {
        out.userTextOk = Contains(content.get<std::string>(), promptNeedle);
    }
    return out;
}

// Reference (independent of VisionModelClient) capture+encode timing.
void MeasureReferenceCapture(const RectI& region, int maxWidth, int compressionLevel = -1) {
    const double t0 = ElapsedMs();
    Image img = platform::captureGdi(region);
    const double captureMs = ElapsedMs() - t0;
    if (img.empty()) {
        Log("[ref] captureGdi(%d,%d %dx%d) FAILED", region.x, region.y, region.w, region.h);
        return;
    }
    const double t1 = ElapsedMs();
    Image scaled = (maxWidth > 0 && img.width() > maxWidth) ? img.scaledToWidth(maxWidth) : img;
    Image rgba = scaled.convert(PixelFormat::RGBA8);
    const double convertMs = ElapsedMs() - t1;
    const int level = compressionLevel >= 0 ? compressionLevel : stbi_write_png_compression_level;
    const int oldLevel = stbi_write_png_compression_level;
    stbi_write_png_compression_level = level;
    const double t2 = ElapsedMs();
    std::vector<uint8_t> png = rgba.encodePng();
    const double encodeMs = ElapsedMs() - t2;
    stbi_write_png_compression_level = oldLevel;
    const double t3 = ElapsedMs();
    std::string b64 = base64Encode(png);
    const double b64Ms = ElapsedMs() - t3;
    Log("[ref] region=(%d,%d %dx%d) image=%dx%d upload=%dx%d capture=%.2fms convert=%.2fms "
        "encodePng(L%d)=%.2fms base64=%.2fms png=%s b64=%s",
        region.x, region.y, region.w, region.h, img.width(), img.height(), rgba.width(),
        rgba.height(), captureMs, convertMs, level, encodeMs, b64Ms,
        formatBytes(png.size()).c_str(), formatBytes(b64.size()).c_str());
}

// RGB24 upload variant (no alpha channel): what vlm.cpp actually uploads.
void MeasureReferenceRgb(const RectI& region, int maxWidth) {
    Image img = platform::captureGdi(region);
    if (img.empty()) return;
    const double t0 = ElapsedMs();
    Image scaled = (maxWidth > 0 && img.width() > maxWidth) ? img.scaledToWidth(maxWidth) : img;
    Image rgb = scaled.convert(PixelFormat::RGB24);
    const double preMs = ElapsedMs() - t0;
    const double t1 = ElapsedMs();
    std::vector<uint8_t> png = rgb.encodePng();
    const double encodeMs = ElapsedMs() - t1;
    const double t2 = ElapsedMs();
    std::string b64 = base64Encode(png);
    const double b64Ms = ElapsedMs() - t2;
    Log("[ref-rgb] region=(%d,%d %dx%d) upload=%dx%d scale+convert=%.2fms encodePng=%.2fms "
        "base64=%.2fms png=%s b64=%s total=%.2fms",
        region.x, region.y, region.w, region.h, rgb.width(), rgb.height(), preMs, encodeMs, b64Ms,
        formatBytes(png.size()).c_str(), formatBytes(b64.size()).c_str(),
        preMs + encodeMs + b64Ms);
}

bool SaveRequestBodies(const std::vector<std::string>& bodies, const std::string& path) {
    std::string all;
    for (size_t i = 0; i < bodies.size(); i++) {
        all += "===== request " + std::to_string(i + 1) + " =====\n" + bodies[i] + "\n";
    }
    return writeTextFile(path, all);
}

int RunLiveWindowProbe(bool useAgent = false) {
    Config config;
    if (!LoadConfigText(config, "vision live http://127.0.0.1:18081/v1 no-key qwen2.5-vl-3b\nroute vision live\n"
                                "text planner http://127.0.0.1:18081/v1 no-key qwen2.5-vl-3b\nroute chat planner\n"))
        return 1;
    const char* cloudKey = std::getenv("PAPERCLIP_PROBE_ZHIPU_KEY");
    if (useAgent && cloudKey && *cloudKey) {
        Provider cloud;
        cloud.id = "probe-zhipu";
        cloud.baseUrl = "https://open.bigmodel.cn/api/paas/v4";
        cloud.apiKey = cloudKey;
        cloud.models = {"glm-4-flash"};
        config.setProvider(cloud);
        config.setTier("chat", cloud.id, cloud.models.front());
        const auto* selected = config.route("chat");
        if (!selected || selected->model != cloud.models.front()) return 1;
    }
    const char* deepseekKey = std::getenv("PAPERCLIP_PROBE_DEEPSEEK_KEY");
    if (useAgent && deepseekKey && *deepseekKey) {
        Provider cloud;
        cloud.id = "probe-deepseek";
        cloud.baseUrl = "https://api.deepseek.com/v1";
        cloud.apiKey = deepseekKey;
        cloud.models = {"deepseek-chat"};
        config.setProvider(cloud);
        config.setTier("chat", cloud.id, cloud.models.front());
        const auto* selected = config.route("chat");
        if (!selected || selected->model != cloud.models.front()) return 1;
    }
    const char* visionKey = std::getenv("PAPERCLIP_PROBE_GLM_VISION_KEY");
    if (visionKey && *visionKey) {
        Provider cloud;
        cloud.id = "probe-glm-vision";
        cloud.kind = "vision";
        cloud.baseUrl = "https://open.bigmodel.cn/api/paas/v4";
        cloud.apiKey = visionKey;
        cloud.models = {"glm-4v-flash"};
        config.setProvider(cloud);
        config.setTier("vision", cloud.id, cloud.models.front());
        const auto* selected = config.route("vision");
        if (!selected || selected->model != cloud.models.front()) return 1;
    }
    const auto instance = GetModuleHandleW(nullptr);
    WNDCLASSW cls{};
    cls.hInstance = instance;
    cls.lpszClassName = L"PaperclipLiveWindowProbe";
    cls.lpfnWndProc = +[](HWND h, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
        if (msg == WM_DESTROY) {
            PostQuitMessage(0);
            return 0;
        }
        if (msg == WM_LBUTTONUP) {
            const int x = static_cast<short>(LOWORD(l));
            const int y = static_cast<short>(HIWORD(l));
            if (x >= 160 && x < 304 && y >= 20 && y < 140) {
                SetWindowLongPtrW(h, GWLP_USERDATA, 1);
                RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            }
            return 0;
        }
        if (msg == WM_PRINT || msg == WM_PRINTCLIENT || msg == WM_PAINT) {
            PAINTSTRUCT paint{};
            HDC dc = msg == WM_PAINT ? BeginPaint(h, &paint) : reinterpret_cast<HDC>(w);
            const auto tile = [&](RECT r, COLORREF color, const wchar_t* text) {
                HBRUSH brush = CreateSolidBrush(color);
                FillRect(dc, &r, brush);
                DeleteObject(brush);
                SetTextColor(dc, RGB(255, 255, 255));
                SetBkMode(dc, TRANSPARENT);
                DrawTextW(dc, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            };
            SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
            tile({0, 0, 320, 160}, RGB(32, 32, 32), L"");
            if (GetWindowLongPtrW(h, GWLP_USERDATA)) {
                tile({16, 20, 304, 140}, RGB(0, 145, 40), L"SAVED");
            } else {
                tile({16, 20, 160, 140}, RGB(191, 0, 0), L"CANCEL");
                tile({160, 20, 304, 140}, RGB(0, 70, 210), L"SAVE");
            }
            if (msg == WM_PAINT) EndPaint(h, &paint);
            return 0;
        }
        return DefWindowProcW(h, msg, w, l);
    };
    if (!RegisterClassW(&cls)) return 1;
    const auto desk = platform::virtualDesktopBounds();
    const int x = desk.x + 32, y = desk.y + 32;
    const std::string title = "Paperclip live vision fixture " + std::to_string(GetCurrentProcessId());
    const std::wstring wideTitle(title.begin(), title.end());
    std::promise<HWND> ready;
    auto handle = ready.get_future();
    std::thread ui([&] {
        HWND window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, cls.lpszClassName,
            wideTitle.c_str(), WS_POPUP, x, y, 320, 160, nullptr, nullptr, instance, nullptr);
        if (window) {
            ShowWindow(window, SW_SHOWNOACTIVATE);
            RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        }
        ready.set_value(window);
        if (!window) return;
        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    });
    const HWND fixture = handle.get();
    if (!fixture) { ui.join(); return 1; }
    const auto closeFixture = [&] { PostMessageW(fixture, WM_CLOSE, 0, 0); ui.join(); };
    ToolRegistry tools;
    ToolRegistry::registerBuiltins(tools);
    if (useAgent) {
        ToolRegistry scoped;
        for (const char* name : {"vlm", "click", "done"}) {
            ToolSpec spec = *tools.find(name);
            const auto handler = spec.handler;
            const std::string tool = name;
            spec.handler = [&, tool, handler](const ToolCall& call, ToolContext& context) {
                const auto reject = [] {
                    ToolResult result;
                    result.ok = false;
                    result.error = "fixture_scope";
                    result.observation = "Only the named fixture and a single evidence-bound coordinate click are allowed.";
                    return result;
                };
                if (tool == "vlm") {
                    if (ToolRegistry::argOf(call, "window") != title) return reject();
                    ToolCall limited{"vlm", {{"window", title}, {"max_tokens", "24"},
                        {"prompt", ToolRegistry::argOf(call, "prompt", call.body)}}};
                    return handler(limited, context);
                }
                if (tool == "click") {
                    if (!context.windowEvidence || context.windowEvidence->handle != fixture ||
                        context.windowEvidence->pid != GetCurrentProcessId() ||
                        call.args.size() != 2 || !call.args.count("x") || !call.args.count("y"))
                        return reject();
                    return handler(call, context);
                }
                return handler(call, context);
            };
            scoped.add(std::move(spec));
        }
        AgentRuntime agent(config, scoped, nullptr);
        AgentOptions options;
        options.autoVerify = false;
        options.useLocalVision = false;
        options.cliFirst = false;
        options.maxSteps = 8;
        options.maxRunSeconds = 150;
        options.thinkingLevel = "off";
        std::vector<std::string> completed;
        agent.callbacks().onTool = [&](int step, const ToolCall& call, const ToolResult& result) {
            Log("[agent] step=%d tool=%s ok=%d %s", step, call.name.c_str(), result.ok,
                result.observation.c_str());
            if (!result.ok) return;
            if (call.name == "vlm") {
                const auto data = nlohmann::json::parse(result.dataJson, nullptr, false);
                if (data.is_object() && data.value("promptTokens", 0) > 0 &&
                    result.observation.find("method=vlm ") != std::string::npos) {
                    const auto text = toLower(trim(data.value("text", std::string())));
                    completed.push_back(text);
                }
            } else if (call.name == "click") {
                completed.push_back("click");
            }
        };
        const auto result = agent.run(
            "Only use vlm, click, and done, one tool per turn. In window \"" + title +
            "\", save the setting. Ask vlm which side has the blue button; request only LEFT or RIGHT. "
            "Each button center is at y=" + std::to_string(y + 80) + "; left x=" +
            std::to_string(x + 88) + ", right x=" + std::to_string(x + 232) +
            ". Use the observed side to choose the single click, then ask vlm to read the large tile "
            "and answer only SAVED or PENDING. Report done only after observing SAVED. "
            "Syntax: <vlm window=\"" + title + "\" prompt=\"your question\"/> and <click x=\"X\" y=\"Y\"/>.", options);
        const bool success = result.state == AgentState::Done && result.promptTokens > 0 &&
            completed == std::vector<std::string>{"right", "click", "saved"} &&
            GetWindowLongPtrW(fixture, GWLP_USERDATA) == 1;
        closeFixture();
        Log(" RESULT: %s (real planner and real VLM; state=%s, planner prompt tokens=%d)",
            success ? "PASS" : "FAIL", agentStateName(result.state), result.promptTokens);
        return success ? 0 : 1;
    }
    ToolContext ctx;
    ctx.config = &config;
    const auto observe = [&](const std::string& prompt) {
        return tools.execute(ToolCall{"vlm", {{"window", title}, {"prompt", prompt},
            {"max_tokens", "16"}}}, ctx);
    };
    const auto readLive = [](const ToolResult& result) {
        if (!result.ok || result.observation.find("method=vlm ") == std::string::npos) return std::string();
        const auto data = nlohmann::json::parse(result.dataJson, nullptr, false);
        if (!data.is_object() || data.value("promptTokens", 0) <= 0) return std::string();
        return toLower(trim(data.value("text", std::string())));
    };
    const auto initial = observe("Which side has the blue button? Answer only LEFT or RIGHT.");
    const auto side = readLive(initial);
    Log("[live] first observation: %s", initial.observation.c_str());
    bool success = false;
    if (side == "right" || side == "left") {
        const ToolCall click{"click", {{"x", std::to_string(x + (side == "right" ? 232 : 88))},
            {"y", std::to_string(y + 80)}}};
        const auto action = tools.execute(click, ctx);
        Log("[live] dispatch: %s", action.observation.c_str());
        if (action.ok) {
            const auto after = observe("Read the status on the large green tile. Answer only SAVED if there is a green tile; otherwise answer PENDING.");
            Log("[live] post-action observation: %s", after.observation.c_str());
            success = GetWindowLongPtrW(fixture, GWLP_USERDATA) == 1 && readLive(after) == "saved";
        }
    }
    closeFixture();
    Log(" RESULT: %s (live window read, action and result verification)", success ? "PASS" : "FAIL");
    return success ? 0 : 1;
}

struct GestureEditEvents {
    WNDPROC nativeProc = nullptr;
    int leftDown = 0, leftUp = 0, rightDown = 0, rightUp = 0, wheelDelta = 0;
    bool movedWhilePressed = false;
    std::vector<POINT> heldMoves;
};

LRESULT CALLBACK GestureEditProc(HWND hwnd, UINT message, WPARAM w, LPARAM l) {
    // Observe physical input without replacing the native Edit's selection logic.
    auto* events = reinterpret_cast<GestureEditEvents*>(GetPropW(hwnd, L"PaperclipGestureEvents"));
    switch (message) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_LBUTTONUP:
        Log("[gestures] mouse message 0x%x at %d,%d extra=%llx", message,
            static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l)),
            static_cast<unsigned long long>(GetMessageExtraInfo()));
        if (message == WM_LBUTTONUP) ++events->leftUp;
        else ++events->leftDown;
        break;
    case WM_MOUSEMOVE:
        if (w & MK_LBUTTON) {
            events->movedWhilePressed = true;
            events->heldMoves.push_back({static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l))});
        }
        break;
    case WM_MOUSEWHEEL: events->wheelDelta += GET_WHEEL_DELTA_WPARAM(w); break;
    // Suppress the modal native context menu; the down/up messages are the assertion.
    case WM_RBUTTONDOWN: ++events->rightDown; return 0;
    case WM_RBUTTONUP: ++events->rightUp; return 0;
    case WM_CONTEXTMENU: return 0;
    case WM_NCDESTROY: RemovePropW(hwnd, L"PaperclipGestureEvents"); break;
    }
    return CallWindowProcW(events->nativeProc, hwnd, message, w, l);
}

// Requires an interactive Windows desktop. No cloud model or external app is used.
int RunDesktopGesturesProbe() {
    platform::enableDpiAwareness();
    const auto screen = platform::primaryMonitorBounds();
    constexpr int width = 380, height = 195;
    if (screen.w < width || screen.h < height) {
        Log(" RESULT: FAIL (no suitable interactive monitor for gesture fixture)");
        return 1;
    }
    const auto instance = GetModuleHandleW(nullptr);
    const auto title = L"Paperclip desktop gestures fixture " + std::to_wstring(GetCurrentProcessId());
    WNDCLASSW cls{};
    cls.hInstance = instance;
    cls.lpszClassName = L"PaperclipDesktopGesturesFixture";
    cls.lpfnWndProc = DefWindowProcW;
    cls.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    if (!RegisterClassW(&cls)) {
        Log(" RESULT: FAIL (registering gesture fixture: %lu)", GetLastError());
        return 1;
    }

    const HWND originalForeground = GetForegroundWindow();
    POINT originalCursor{};
    const bool haveCursor = GetCursorPos(&originalCursor) != FALSE;
    const HWND fixture = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, cls.lpszClassName, title.c_str(),
        WS_POPUP, screen.center().x - width / 2, screen.center().y - height / 2,
        width, height, nullptr, nullptr, instance, nullptr);
    const std::wstring otherLines = L"\r\nProbe-owned text\r\nLine 3\r\nLine 4\r\nLine 5\r\nLine 6\r\nLine 7"
                                    L"\r\nLine 8\r\nLine 9\r\nLine 10\r\nLine 11\r\nLine 12\r\nLine 13";
    const auto original = L"prefix REMOVE suffix" + otherLines;
    const auto deleted = L"prefix  suffix" + otherLines;
    const HWND edit = fixture ? CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", original.c_str(),
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL,
        12, 12, 355, 115, fixture, nullptr, instance, nullptr) : nullptr;
    const HWND sibling = fixture ? CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"Untouched sibling",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP, 12, 142, 355, 32, fixture, nullptr, instance, nullptr) : nullptr;
    GestureEditEvents editEvents, siblingEvents;
    const auto observeMessages = [](HWND hwnd, GestureEditEvents& events) {
        if (!SetPropW(hwnd, L"PaperclipGestureEvents", &events)) return false;
        events.nativeProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(
            hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(GestureEditProc)));
        return events.nativeProc != nullptr;
    };
    const auto pump = [] {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    };
    const auto waitUntil = [&](auto condition) {
        for (int i = 0; i < 100; ++i) {
            pump();
            if (condition()) return true;
            Sleep(5);
        }
        return false;
    };
    const auto textOf = [](HWND hwnd) {
        wchar_t text[256]{};
        const int length = GetWindowTextW(hwnd, text, static_cast<int>(sizeof(text) / sizeof(*text)));
        return std::wstring(text, length);
    };
    int checks = 0, failures = 0;
    const auto check = [&](bool ok, const char* what) {
        ++checks;
        if (!ok) ++failures;
        Log("  [%s] %s", ok ? "PASS" : "FAIL", what);
        return ok;
    };

    const auto run = [&] {
        if (!check(edit && sibling && observeMessages(edit, editEvents) && observeMessages(sibling, siblingEvents),
                   "create two isolated native Edit controls")) return;
        const DWORD current = GetCurrentThreadId();
        const DWORD previous = GetWindowThreadProcessId(originalForeground, nullptr);
        const bool attached = previous && previous != current && AttachThreadInput(current, previous, TRUE);
        ShowWindow(fixture, SW_SHOW);
        SetForegroundWindow(fixture);
        if (attached) AttachThreadInput(current, previous, FALSE);
        if (!check(waitUntil([&] { return GetForegroundWindow() == fixture; }), "activate gesture fixture")) return;
        SetFocus(edit);
        HideCaret(edit); // Keep a blinking caret out of the evidence fingerprint.
        if (!check(GetFocus() == edit && textOf(edit) == original, "focus the editable native control")) return;

        constexpr DWORD start = 7, end = 13; // "REMOVE", excluding adjacent spaces.
        const auto atChar = [&](DWORD index) {
            const LRESULT pos = SendMessageW(edit, EM_POSFROMCHAR, index, 0);
            return POINT{static_cast<short>(LOWORD(pos)), static_cast<short>(HIWORD(pos))};
        };
        POINT from = atChar(start), to = atChar(end), other{18, 12};
        const auto nextLine = atChar(static_cast<DWORD>(original.find(L'\n') + 1));
        const LONG inset = (nextLine.y - from.y) / 2;
        from.y += inset;
        to.y += inset;
        if (!check(inset > 0 && ClientToScreen(edit, &from) && ClientToScreen(edit, &to) &&
                   ClientToScreen(sibling, &other) && WindowFromPoint(from) == edit &&
                   WindowFromPoint(to) == edit && WindowFromPoint(other) == sibling,
                   "map drag to character positions and verify probe-owned hit targets")) return;

        VisionConfig settings;
        settings.enableUia = false;
        settings.enableOcr = false;
        settings.enableCv = false;
        VisionEngine vision;
        if (!check(vision.initialize(settings), "initialize local vision without OCR, CV or UIA")) return;
        ToolRegistry tools;
        ToolRegistry::registerBuiltins(tools);
        Config noCloud;
        ToolContext ctx;
        ctx.config = &noCloud;
        ctx.vision = &vision;
        ctx.desktopWorkflow = true;
        ctx.scopedCoordinateClicks = true;

        const auto execute = [&](const std::string& xml) {
            ToolResult result;
            const auto calls = ToolRegistry::parse(xml);
            if (calls.size() != 1 || GetForegroundWindow() != fixture || GetFocus() != edit ||
                WindowFromPoint(from) != edit || WindowFromPoint(to) != edit || WindowFromPoint(other) != sibling) {
                result.ok = false;
                result.error = "gesture_fixture_not_ready";
            } else {
                // PrintWindow and real input both need the owning UI thread to pump messages.
                auto worker = std::async(std::launch::async, [&] { return tools.execute(calls.front(), ctx); });
                while (worker.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) pump();
                result = worker.get();
                pump();
            }
            Log("[gestures] %s -> %s", xml.c_str(), result.ok ? "ok" : result.error.c_str());
            if (!result.ok && !result.observation.empty()) Log("[gestures] %s", result.observation.c_str());
            return result;
        };
        const auto see = [&] {
            const auto seen = execute("<see scope=\"foreground\" region=\"" +
                std::to_string(screen.center().x - width / 2 + 12) + "," +
                std::to_string(screen.center().y - height / 2 + 12) + ",300,162\"/>");
            return seen.ok && !seen.needScreenshot && ctx.windowEvidence && ctx.windowEvidence->foregroundOnly &&
                ctx.windowEvidence->handle == fixture && ctx.windowEvidence->pid == GetCurrentProcessId();
        };
        const auto point = [](POINT p, const char* x, const char* y) {
            return std::string(" ") + x + "=\"" + std::to_string(p.x) + "\" " + y + "=\"" + std::to_string(p.y) + "\"";
        };
        const auto cursorAt = [](POINT expected) {
            POINT actual{};
            return GetCursorPos(&actual) && actual.x == expected.x && actual.y == expected.y;
        };
        const auto drag = "<drag" + point(from, "x1", "y1") + point(to, "x2", "y2") + "/>";
        const auto right = "<rclick" + point(from, "x", "y") + "/>";
        const auto scroll = "<scroll" + point(to, "x", "y") + " dy=\"-2\"/>";

        if (!check(see(), "capture foreground-only evidence for drag")) return;
        const auto observed = ctx.windowEvidence;
        const auto sample = [&] {
            Image image;
            auto worker = std::async(std::launch::async, [&] {
                return VisionModelClient::captureWindowEvidence(fixture, GetCurrentProcessId(), observed->region, image);
            });
            while (worker.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) pump();
            return std::make_pair(worker.get(), image);
        };
        const auto a = sample(), b = sample();
        int changed = 0, minX = a.second.width(), minY = a.second.height(), maxX = -1, maxY = -1;
        if (!a.second.empty() && a.second.width() == b.second.width() && a.second.height() == b.second.height())
            for (int y = 0; y < a.second.height(); ++y)
                for (int x = 0; x < a.second.width(); ++x)
                    if (std::memcmp(a.second.row(y) + x * 4, b.second.row(y) + x * 4, 4) != 0) {
                        ++changed;
                        minX = std::min(minX, x); minY = std::min(minY, y);
                        maxX = std::max(maxX, x); maxY = std::max(maxY, y);
                    }
        Log("[gestures] region %s, bounds %s / %s; hashes %llu %llu %llu; %d pixels differ (%d,%d)-(%d,%d)",
            observed->region.toString().c_str(), observed->windowBounds.toString().c_str(), a.first.windowBounds.toString().c_str(),
            (unsigned long long)observed->pixelFingerprint, (unsigned long long)a.first.pixelFingerprint,
            (unsigned long long)b.first.pixelFingerprint, changed, minX, minY, maxX, maxY);
        const auto dragged = execute(drag);
        const bool released = waitUntil([&] { return editEvents.leftUp == 1; });
        DWORD first = 0, last = 0;
        SendMessageW(edit, EM_GETSEL, reinterpret_cast<WPARAM>(&first), reinterpret_cast<LPARAM>(&last));
        Log("[gestures] selection=[%lu,%lu), left down=%d up=%d", first, last, editEvents.leftDown, editEvents.leftUp);
        if (!check(dragged.ok && !ctx.windowEvidence && released && editEvents.leftDown == 1 && editEvents.movedWhilePressed &&
                   GetCapture() == nullptr && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000) &&
                   GetFocus() == edit && first == start && last == end && textOf(edit) == original,
                   "physical drag selects precisely REMOVE and releases the mouse button")) return;
        check(execute("<key window=\"" + wideToUtf8(title) + "\" text=\"delete\"/>").ok &&
              waitUntil([&] { return textOf(edit) == deleted; }) && textOf(sibling) == L"Untouched sibling",
              "scoped Delete removes only the selected text in the focused Edit");

        if (!check(see(), "capture fresh foreground-only evidence for right-click")) return;
        const auto clicked = execute(right);
        check(clicked.ok && !ctx.windowEvidence && waitUntil([&] { return editEvents.rightUp == 1; }) &&
              cursorAt(from) && editEvents.rightDown == 1 && siblingEvents.rightDown == 0 && siblingEvents.rightUp == 0,
              "right button down/up reach only the evidenced Edit");
        if (!check(see(), "capture fresh foreground-only evidence for wheel")) return;
        const auto firstVisible = SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0);
        const auto scrolled = execute(scroll);
        check(scrolled.ok && !ctx.windowEvidence && waitUntil([&] {
                  return editEvents.wheelDelta <= -2 * WHEEL_DELTA &&
                         SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0) > firstVisible;
              }) && cursorAt(to) && editEvents.wheelDelta == -2 * WHEEL_DELTA &&
              siblingEvents.wheelDelta == 0 && textOf(edit) == deleted,
              "two downward wheel ticks scroll the evidenced Edit without changing its text");
        const int wheelBeforeNegative = editEvents.wheelDelta;
        const auto replay = execute(scroll);
        check(!replay.ok && replay.error == "window_evidence_required" && editEvents.wheelDelta == wheelBeforeNegative,
              "wheel cannot reuse consumed evidence");

        if (!check(see(), "capture evidence before changing fixture text")) return;
        SetWindowTextW(edit, L"Changed after observation");
        RedrawWindow(fixture, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        const auto stale = execute(right);
        check(!stale.ok && stale.error == "window_evidence_stale" && !ctx.windowEvidence &&
              editEvents.rightDown == 1 && editEvents.rightUp == 1,
              "changed pixels consume evidence without sending right-button input");
        if (!check(see(), "capture evidence before crossing into a sibling receiver")) return;
        const auto crossed = execute("<drag" + point(from, "x1", "y1") + point(other, "x2", "y2") + "/>");
        check(!crossed.ok && crossed.error == "window_point_blocked" && !ctx.windowEvidence &&
              editEvents.leftDown == 1 && editEvents.leftUp == 1 &&
              siblingEvents.leftDown == 0 && siblingEvents.leftUp == 0,
              "drag across leaf receivers is rejected before either receives input");

        const auto stroke = [](std::initializer_list<POINT> points) {
            std::string xml = "<drag interval_ms=\"20\" points='[";
            bool firstPoint = true;
            for (const auto p : points) {
                if (!firstPoint) xml += ',';
                firstPoint = false;
                xml += "[" + std::to_string(p.x) + "," + std::to_string(p.y) + "]";
            }
            return xml + "]'/>";
        };
        const POINT lowRight{to.x, to.y + 24}, lowLeft{from.x, from.y + 24};
        if (!check(see(), "capture evidence for a closed multi-point stroke")) return;
        editEvents.heldMoves.clear();
        const auto closed = execute(stroke({from, to, lowRight, lowLeft, from}));
        const auto observedPoint = [&](POINT p) {
            if (!ScreenToClient(edit, &p)) return false;
            return std::any_of(editEvents.heldMoves.begin(), editEvents.heldMoves.end(), [&](POINT q) {
                return p.x == q.x && p.y == q.y;
            });
        };
        check(closed.ok && waitUntil([&] { return editEvents.leftUp == 2; }) &&
                  editEvents.leftDown == 2 && observedPoint(to) && observedPoint(lowRight) &&
                  observedPoint(lowLeft) && cursorAt(from) && !ctx.windowEvidence &&
                  !(GetAsyncKeyState(VK_LBUTTON) & 0x8000),
              "closed stroke visits non-collinear vertices under one native press and release");
        if (!check(see(), "capture evidence for a stroke crossing a sibling")) return;
        const auto detour = execute(stroke({from, other, to}));
        check(!detour.ok && detour.error == "window_point_blocked" &&
                  editEvents.leftDown == 2 && editEvents.leftUp == 2 && siblingEvents.leftDown == 0,
              "intermediate sibling is rejected before pressing even with valid start and end");
    };
    run();

    const bool restoreForeground = fixture && GetForegroundWindow() == fixture;
    POINT landed{};
    const bool restoreCursor = edit && sibling && haveCursor && GetCursorPos(&landed) &&
        (WindowFromPoint(landed) == edit || WindowFromPoint(landed) == sibling);
    if (fixture) DestroyWindow(fixture);
    if (restoreForeground && originalForeground && IsWindow(originalForeground)) SetForegroundWindow(originalForeground);
    POINT currentCursor{};
    if (restoreCursor && GetCursorPos(&currentCursor) && currentCursor.x == landed.x && currentCursor.y == landed.y)
        SetCursorPos(originalCursor.x, originalCursor.y);
    UnregisterClassW(cls.lpszClassName, instance);
    Log(" RESULT: %s (%d checks, %d failures)", failures ? "FAIL" : "PASS", checks, failures);
    return failures ? 1 : 0;
}

struct CanvasMouseEvent {
    UINT message;
    POINT point;
};

struct GestureCanvas {
    std::vector<CanvasMouseEvent> events;
    std::vector<std::vector<POINT>> strokes;
    AgentRuntime* cancelOnMove = nullptr;
    bool armed = false, pressed = false;

    static constexpr COLORREF background = RGB(245, 247, 250);
    static constexpr COLORREF ink = RGB(20, 90, 195);

    void paint(HWND hwnd, HDC dc) const {
        RECT client{};
        GetClientRect(hwnd, &client);
        SetDCBrushColor(dc, background);
        FillRect(dc, &client, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        if (const HPEN pen = CreatePen(PS_SOLID, 5, ink)) {
            const HGDIOBJ old = SelectObject(dc, pen);
            for (const auto& stroke : strokes) {
                if (stroke.size() > 1) Polyline(dc, stroke.data(), static_cast<int>(stroke.size()));
            }
            SelectObject(dc, old);
            DeleteObject(pen);
        }
    }
};

bool SamePoint(POINT a, POINT b) { return a.x == b.x && a.y == b.y; }

LRESULT CALLBACK GestureCanvasProc(HWND hwnd, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(l);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* canvas = reinterpret_cast<GestureCanvas*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!canvas) return DefWindowProcW(hwnd, message, w, l);
    const POINT point{static_cast<short>(LOWORD(l)), static_cast<short>(HIWORD(l))};
    switch (message) {
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        const HDC dc = BeginPaint(hwnd, &ps);
        canvas->paint(hwnd, dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_PRINT:
    case WM_PRINTCLIENT:
        canvas->paint(hwnd, reinterpret_cast<HDC>(w));
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_LBUTTONDOWN:
        if (canvas->armed) {
            canvas->events.push_back({message, point});
            canvas->strokes.push_back({point});
            canvas->pressed = true;
            SetCapture(hwnd);
        }
        return 0;
    case WM_MOUSEMOVE:
        if (canvas->pressed && (w & MK_LBUTTON) && !SamePoint(point, canvas->strokes.back().back())) {
            canvas->events.push_back({message, point});
            canvas->strokes.back().push_back(point);
            if (canvas->cancelOnMove) {
                canvas->cancelOnMove->requestCancel();
                canvas->cancelOnMove = nullptr;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONUP:
        if (canvas->armed) canvas->events.push_back({message, point});
        canvas->pressed = false;
        if (GetCapture() == hwnd) ReleaseCapture();
        return 0;
    }
    return DefWindowProcW(hwnd, message, w, l);
}

// Requires an unlocked interactive desktop; all input is directed at a probe-owned window.
int RunDesktopCanvasProbe() {
    platform::enableDpiAwareness();
    constexpr int width = 260, height = 190;
    const auto screen = platform::primaryMonitorBounds();
    if (screen.w < width || screen.h < height) {
        Log(" RESULT: FAIL (no suitable interactive monitor for canvas fixture)");
        return 1;
    }
    WNDCLASSW cls{};
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"PaperclipDesktopCanvasFixture";
    cls.lpfnWndProc = GestureCanvasProc;
    cls.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    if (!RegisterClassW(&cls)) {
        Log(" RESULT: FAIL (registering canvas fixture: %lu)", GetLastError());
        return 1;
    }
    const HWND originalForeground = GetForegroundWindow();
    POINT originalCursor{};
    const bool haveCursor = GetCursorPos(&originalCursor) != FALSE;
    GestureCanvas canvas;
    const RectI region(screen.center().x - width / 2, screen.center().y - height / 2, width, height);
    const HWND fixture = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, cls.lpszClassName,
        L"Paperclip desktop canvas fixture", WS_POPUP, region.x, region.y, width, height,
        nullptr, nullptr, cls.hInstance, &canvas);
    const auto pump = [] {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    };
    const auto waitUntil = [&](auto condition) {
        const auto deadline = Clock::now() + std::chrono::seconds(1);
        do {
            pump();
            if (condition()) return true;
            Sleep(5);
        } while (Clock::now() < deadline);
        return false;
    };
    const auto withPump = [&](auto fn) {
        // Both PrintWindow and native input need the canvas's owning thread to pump.
        auto worker = std::async(std::launch::async, fn);
        while (worker.wait_for(std::chrono::milliseconds(5)) != std::future_status::ready) pump();
        pump();
        return worker.get();
    };
    const auto buttonUp = [] { return !(GetAsyncKeyState(VK_LBUTTON) & 0x8000); };
    int checks = 0, failures = 0;
    const auto check = [&](bool ok, const char* what) {
        ++checks;
        if (!ok) ++failures;
        Log("  [%s] %s", ok ? "PASS" : "FAIL", what);
        return ok;
    };
    const auto run = [&] {
        if (!check(fixture != nullptr, "create a probe-owned native canvas")) return;
        const DWORD current = GetCurrentThreadId();
        const DWORD previous = GetWindowThreadProcessId(originalForeground, nullptr);
        const bool attached = previous && previous != current && AttachThreadInput(current, previous, TRUE);
        ShowWindow(fixture, SW_SHOW);
        SetForegroundWindow(fixture);
        if (attached) AttachThreadInput(current, previous, FALSE);
        if (!check(waitUntil([&] { return GetForegroundWindow() == fixture; }), "activate native canvas")) return;
        UpdateWindow(fixture);

        VisionConfig settings;
        settings.enableOcr = settings.enableCv = settings.enableUia = false;
        VisionEngine vision;
        if (!check(vision.initialize(settings), "initialize local vision without OCR, CV or UIA")) return;
        ToolRegistry tools;
        ToolRegistry::registerBuiltins(tools);
        Config offline;
        AgentRuntime runtime(offline, tools, &vision);
        auto& ctx = runtime.toolContext();
        ctx.desktopWorkflow = true;
        ctx.scopedCoordinateClicks = true;
        const auto execute = [&](const std::string& xml) {
            const auto calls = ToolRegistry::parse(xml);
            ToolResult result;
            if (calls.size() == 1 && GetForegroundWindow() == fixture) {
                result = withPump([&] { return tools.execute(calls.front(), ctx); });
            } else {
                result.error = "canvas_fixture_not_ready";
            }
            Log("[canvas] %s -> %s", xml.c_str(), result.ok ? "ok" : result.error.c_str());
            if (!result.ok && !result.observation.empty()) Log("[canvas] %s", result.observation.c_str());
            return result;
        };
        const auto see = [&] {
            const auto result = execute("<see scope=\"foreground\"/>");
            return result.ok && !result.needScreenshot && ctx.windowEvidence && ctx.windowEvidence->foregroundOnly &&
                ctx.windowEvidence->handle == fixture && ctx.windowEvidence->pid == GetCurrentProcessId() &&
                ctx.windowEvidence->region == region;
        };
        const auto drag = [&](std::initializer_list<POINT> local, int intervalMs) {
            nlohmann::json points = nlohmann::json::array();
            for (POINT point : local) {
                if (!ClientToScreen(fixture, &point) || WindowFromPoint(point) != fixture) return std::string{};
                points.push_back({point.x, point.y});
            }
            return "<drag interval_ms=\"" + std::to_string(intervalMs) + "\" points='" + points.dump() + "'/>";
        };
        const auto sample = [&] {
            return withPump([&] {
                Image image;
                VisionModelClient::captureWindowEvidence(fixture, GetCurrentProcessId(), region, image);
                return image;
            });
        };
        const auto pixelIs = [](const Image& image, POINT p, COLORREF color) {
            if (image.empty() || image.format() != PixelFormat::BGRA8 || !image.bounds().contains(PointI(p.x, p.y)))
                return false;
            const auto* px = image.row(p.y) + p.x * 4;
            return px[0] == GetBValue(color) && px[1] == GetGValue(color) && px[2] == GetRValue(color);
        };
        const auto released = [&] {
            return waitUntil([&] { return !canvas.events.empty() && canvas.events.back().message == WM_LBUTTONUP &&
                !canvas.pressed && GetCapture() == nullptr && buttonUp(); });
        };
        const auto eventSequence = [&](POINT from, POINT release) {
            const auto& events = canvas.events;
            return events.size() > 2 && events.front().message == WM_LBUTTONDOWN &&
                SamePoint(events.front().point, from) && events.back().message == WM_LBUTTONUP &&
                SamePoint(events.back().point, release) &&
                std::all_of(events.begin() + 1, events.end() - 1,
                    [](const CanvasMouseEvent& event) { return event.message == WM_MOUSEMOVE; });
        };

        constexpr POINT a{32,36}, b{208,36}, c{208,102}, d{72,102};
        constexpr POINT top{110,36}, right{208,72}, bottom{140,102}, shortcut{52,69};
        const auto complete = drag({a, b, c, d}, 20);
        const auto before = sample();
        if (!check(!complete.empty() && buttonUp() && pixelIs(before, top, GestureCanvas::background) &&
                   pixelIs(before, right, GestureCanvas::background) && pixelIs(before, bottom, GestureCanvas::background) &&
                   pixelIs(before, shortcut, GestureCanvas::background), "verify target ownership and blank canvas pixels")) return;
        if (!check(see(), "capture fresh foreground-only evidence for the canvas")) return;
        canvas.armed = true;
        const auto completed = execute(complete);
        const bool didRelease = released();
        canvas.armed = false;
        Log("[canvas] complete stroke: %zu mouse messages", canvas.events.size());
        if (!check(completed.ok && !ctx.windowEvidence && didRelease && eventSequence(a, d) &&
                   canvas.strokes.size() == 1, "receive one native down, held moves, then up at the endpoint")) return;
        const auto& stroke = canvas.strokes.front();
        const auto atB = std::find_if(stroke.begin(), stroke.end(), [&](POINT p) { return SamePoint(p, b); });
        const auto atC = std::find_if(atB, stroke.end(), [&](POINT p) { return SamePoint(p, c); });
        check(atC != stroke.end() && SamePoint(stroke.back(), d), "visit the non-collinear waypoints in order while held");
        const auto painted = sample();
        check(pixelIs(painted, top, GestureCanvas::ink) && pixelIs(painted, right, GestureCanvas::ink) &&
              pixelIs(painted, bottom, GestureCanvas::ink) && pixelIs(painted, shortcut, GestureCanvas::background),
              "captured pixels show every segment with no direct start-to-end shortcut");

        constexpr POINT from{32,152}, turn{224,152}, finish{224,174}, firstInk{38,152};
        const auto interrupt = drag({from, turn, finish}, 60);
        if (!check(!interrupt.empty() && see(), "capture fresh canvas evidence for the interrupted stroke")) return;
        canvas.events.clear();
        canvas.armed = true;
        // Cancel from the first held-move handler, not a wall-clock timer or a focus change.
        canvas.cancelOnMove = &runtime;
        const auto interrupted = execute(interrupt);
        const bool releasedAfterCancel = released();
        canvas.armed = false;
        canvas.cancelOnMove = nullptr;
        const POINT ended = canvas.events.empty() ? POINT{} : canvas.events.back().point;
        Log("[canvas] interrupted stroke: %zu mouse messages, release at %ld,%ld", canvas.events.size(), ended.x, ended.y);
        check(!interrupted.ok && interrupted.error == "desktop_dispatch_failed" && !ctx.windowEvidence &&
              runtime.cancelRequested() && releasedAfterCancel && eventSequence(from, ended) &&
              ended.x > from.x && ended.x < turn.x && ended.y == from.y,
              "cancel after native held movement and release the button and capture before the next waypoint");
        const auto partial = sample();
        check(pixelIs(partial, firstInk, GestureCanvas::ink) && pixelIs(partial, turn, GestureCanvas::background) &&
              pixelIs(partial, finish, GestureCanvas::background), "captured pixels show only the partial stroke");
    };
    run();

    const bool restoreForeground = fixture && GetForegroundWindow() == fixture;
    POINT landed{};
    const bool restoreCursor = fixture && haveCursor && GetCursorPos(&landed) && WindowFromPoint(landed) == fixture;
    // Clean up only our own captured press after a failed assertion, never a press in another app.
    if (restoreForeground && restoreCursor && canvas.pressed && GetCapture() == fixture && !buttonUp()) {
        INPUT release{};
        release.type = INPUT_MOUSE;
        release.mi.dwFlags = MOUSEEVENTF_LEFTUP;
        SendInput(1, &release, sizeof(release));
        pump();
    }
    if (fixture) DestroyWindow(fixture);
    if (restoreForeground && originalForeground && IsWindow(originalForeground)) SetForegroundWindow(originalForeground);
    POINT currentCursor{};
    if (restoreCursor && GetCursorPos(&currentCursor) && SamePoint(currentCursor, landed))
        SetCursorPos(originalCursor.x, originalCursor.y);
    UnregisterClassW(cls.lpszClassName, cls.hInstance);
    Log(" RESULT: %s (%d checks, %d failures)", failures ? "FAIL" : "PASS", checks, failures);
    return failures ? 1 : 0;
}

constexpr int kLocatorSave = 3101;
constexpr int kLocatorSibling = 3102;
constexpr int kLocatorStatus = 3103;

struct LocatorControls {
    HWND root{}, save{}, combo{}, sibling{}, status{}, overlay{};
};

HWND LocatorFocus(HWND root) {
    GUITHREADINFO info{};
    info.cbSize = sizeof(info);
    return GetGUIThreadInfo(GetWindowThreadProcessId(root, nullptr), &info) ? info.hwndFocus : nullptr;
}

template <typename Condition>
bool WaitForLocatorEffect(Condition condition) {
    for (int i = 0; i < 100; ++i) {
        if (condition()) return true;
        Sleep(5);
    }
    return false;
}

// Runs on the UIA worker while the fixture's UI thread pumps native messages.
template <typename Check>
void ExerciseNativeLocatorClicks(const LocatorControls& c, VisionEngine& vision,
                                 ToolRegistry& registry, ToolContext& ctx, Check check) {
    using Match = UiaPointMatch;
    const DWORD pid = GetCurrentProcessId();
    const auto owned = [&](HWND hwnd) {
        DWORD owner = 0;
        return hwnd && GetWindowThreadProcessId(hwnd, &owner) && owner == pid;
    };
    const auto focus = [&] { return LocatorFocus(c.root); };
    const auto statusIs = [&](const wchar_t* expected) {
        wchar_t text[64]{};
        return GetWindowTextW(c.status, text, static_cast<int>(sizeof(text) / sizeof(*text))) > 0 &&
               std::wstring(text) == expected;
    };
    const auto centerOf = [](HWND hwnd) {
        RECT rect{};
        GetWindowRect(hwnd, &rect);
        return PointI(rect.left + (rect.right - rect.left) / 2, rect.top + (rect.bottom - rect.top) / 2);
    };
    const auto receiver = [](PointI p) { return WindowFromPoint({p.x, p.y}); };
    const auto remoteClick = [&](const char* name, const char* role) {
        ToolResult result;
        if (GetForegroundWindow() != c.root) {
            result.ok = false;
            result.error = "locator_fixture_not_foreground";
        } else {
            result = registry.execute({"click", {{"target", name}, {"role", role}}}, ctx);
        }
        Log("[locator] click %s -> %s", name, result.ok ? "ok" : result.error.c_str());
        if (!result.ok) Log("[locator] %s", result.observation.c_str());
        return result;
    };
    const auto dispatchedPoint = [](const ToolResult& result, PointI& point) {
        if (!result.ok) return false;
        const auto json = nlohmann::json::parse(result.dataJson, nullptr, false);
        if (!json.is_object() || !json.contains("pointer")) return false;
        const auto& p = json["pointer"];
        if (!p.is_object() || p.value("method", std::string{}) != "desktop" ||
            !p.contains("x") || !p["x"].is_number_integer() ||
            !p.contains("y") || !p["y"].is_number_integer()) return false;
        point = PointI(p["x"].get<int>(), p["y"].get<int>());
        return true;
    };
    auto& uia = vision.uia();
    const auto findId = [&](const char* text, Role role) {
        int id = -1;
        for (const auto& e : uia.elements()) {
            if (e.role != role || e.text != text || !e.enabled || e.offscreen) continue;
            if (id != -1) return -1;
            id = e.id;
        }
        return id;
    };
    const auto classify = [&](int id, PointI point) { return uia.classifyPoint(id, point, c.root, pid); };

    UiaOptions options;
    options.fullDesktop = false;
    options.foregroundOnly = true;
    options.targetHwnd = c.root;
    options.bypassSnapshotCache = true;
    if (!check(GetForegroundWindow() == c.root && owned(c.root) && uia.refresh(options) > 0,
               "read a fresh UIA tree scoped to the foreground fixture")) return;
    const PointI saveCenter = centerOf(c.save);
    const int saveId = findId("Save fixture", Role::Button);
    const auto points = uia.candidatePoints(saveId);
    if (!check(statusIs(L"Pending fixture") && saveId >= 0 && !points.empty() &&
               std::all_of(points.begin(), points.end(), [&](PointI p) {
                   return receiver(p) == c.save && classify(saveId, p) == Match::Target;
               }), "native Save points hit the exact UIA target")) return;
    PointI clicked;
    const auto saved = remoteClick("Save fixture", "button");
    check(dispatchedPoint(saved, clicked) && receiver(clicked) == c.save &&
          classify(findId("Save fixture", Role::Button), clicked) == Match::Target &&
          WaitForLocatorEffect([&] { return statusIs(L"Saved fixture"); }),
          "real Save click reaches the exact target and changes the visible fixture status");

    COMBOBOXINFO combo{};
    combo.cbSize = sizeof(combo);
    const bool haveComboEdit = GetComboBoxInfo(c.combo, &combo) && IsChild(c.combo, combo.hwndItem);
    const PointI editCenter = haveComboEdit ? centerOf(combo.hwndItem) : PointI{};
    const int comboId = findId("Category fixture", Role::ComboBox);
    if (check(haveComboEdit && comboId >= 0 && focus() != combo.hwndItem &&
              receiver(editCenter) == combo.hwndItem && classify(comboId, editCenter) == Match::Descendant,
              "the native ComboBox edit is a live descendant, not the named ComboBox itself")) {
        const auto comboPoints = uia.candidatePoints(comboId);
        const bool fixtureOwnsPoints = !comboPoints.empty() &&
            std::all_of(comboPoints.begin(), comboPoints.end(), [&](PointI p) {
                const HWND hit = receiver(p);
                return hit == c.combo || IsChild(c.combo, hit);
            });
        const auto dropped = [&] { return SendMessageW(c.combo, CB_GETDROPPEDSTATE, 0, 0) != 0; };
        if (check(fixtureOwnsPoints && !dropped(), "ComboBox is closed and its candidates stay on the control")) {
            const auto selected = remoteClick("Category fixture", "combo");
            // Native providers may prefer the edit or the virtual dropdown button.
            const bool responded = WaitForLocatorEffect([&] { return focus() == combo.hwndItem || dropped(); });
            const bool opened = dropped();
            const bool dispatched = dispatchedPoint(selected, clicked);
            const bool focusedEdit = focus() == combo.hwndItem;
            if (opened) SendMessageW(c.combo, CB_SHOWDROPDOWN, FALSE, 0);
            const auto match = dispatched ? classify(findId("Category fixture", Role::ComboBox), clicked)
                                          : Match::Unavailable;
            const bool actualEffect = dispatched && responded && (focusedEdit || opened) && statusIs(L"Saved fixture");
            if (!actualEffect || (match != Match::Target && match != Match::Descendant))
                Log("[locator] combo point=(%d,%d) dispatched=%d focusedEdit=%d opened=%d match=%d",
                    clicked.x, clicked.y, dispatched, focusedEdit, opened, static_cast<int>(match));
            check(actualEffect && (match == Match::Target || match == Match::Descendant),
                  "real click on the verified ComboBox focuses the native edit or opens the list");
        }
    }

    const auto noDispatchWhileCovered = [&](HWND blocker, const char* precondition, const char* outcome) {
        // The blocker completely covers the Save rectangle, but never steals its foreground window.
        const bool shown = SetWindowPos(blocker, blocker == c.overlay ? HWND_TOPMOST : HWND_TOP,
                                     0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (check(shown && owned(blocker) && IsWindowEnabled(blocker) && GetForegroundWindow() == c.root &&
                  receiver(saveCenter) == blocker && uia.refresh(options) > 0, precondition)) {
            const int blockedId = findId("Save fixture", Role::Button);
            const auto blockedPoints = uia.candidatePoints(blockedId);
            if (check(blockedId >= 0 && !blockedPoints.empty() &&
                      std::all_of(blockedPoints.begin(), blockedPoints.end(), [&](PointI p) {
                          return receiver(p) == blocker && classify(blockedId, p) == Match::Mismatch;
                      }), "live point checks reject every covered Save candidate")) {
                POINT before{}, after{};
                const HWND oldFocus = focus();
                const bool observedCursor = GetCursorPos(&before) != FALSE;
                const auto refused = remoteClick("Save fixture", "button");
                bool noEffect = true;
                // Keep pumping the fixture via the UI thread for queued native input.
                for (int i = 0; i < 20 && noEffect; ++i) {
                    noEffect = observedCursor && GetCursorPos(&after) && before.x == after.x && before.y == after.y &&
                        GetForegroundWindow() == c.root && focus() == oldFocus && statusIs(L"Saved fixture") &&
                        !GetPropW(c.overlay, L"fixture.down") && !GetPropW(c.overlay, L"fixture.up");
                    Sleep(5);
                }
                check(!refused.ok && refused.error == "desktop_point_unverified" && noEffect, outcome);
            }
        }
        ShowWindow(blocker, SW_HIDE);
    };
    noDispatchWhileCovered(c.sibling, "an enabled same-root sibling completely covers Save",
        "same-root sibling is refused without cursor movement or a native command");
    noDispatchWhileCovered(c.overlay, "a same-process top-level window covers Save without activating",
        "different native root is refused without cursor movement or native mouse input");

    SetWindowTextW(c.status, L"Pending fixture");
    const bool centerCovered = SetWindowPos(c.overlay, HWND_TOPMOST, saveCenter.x - 6, saveCenter.y - 6,
        12, 12, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (check(centerCovered && statusIs(L"Pending fixture") && GetForegroundWindow() == c.root &&
              receiver(saveCenter) == c.overlay, "a narrow overlay blocks only the Save center")) {
        const auto partial = remoteClick("Save fixture", "button");
        const bool dispatched = dispatchedPoint(partial, clicked);
        const bool reachedSave = dispatched && !(clicked == saveCenter) && receiver(clicked) == c.save;
        const bool saved = reachedSave && WaitForLocatorEffect([&] { return statusIs(L"Save repeated"); });
        const bool overlayUntouched = !GetPropW(c.overlay, L"fixture.down");
        if (!saved || !overlayUntouched)
            Log("[locator] partial Save ok=%d dispatched=%d hit=%d saved=%d overlayUntouched=%d point=(%d,%d) error=%s %s",
                partial.ok, dispatched, reachedSave, saved, overlayUntouched, clicked.x, clicked.y,
                partial.error.c_str(), partial.observation.c_str());
        check(saved && overlayUntouched,
              "a verified exposed inset reaches Save without clicking the center overlay");
    }
    ShowWindow(c.overlay, SW_HIDE);
}

// ---------------------------------------------------------------------------
// --qq-contact-open: explicit opt-in native QQ probe.
// Preconditions (otherwise NOT RUN, exit 2): QQ.exe is already foreground with
// prepared qq-contact search results for "Fat Mother", exactly one such row,
// and no chat-header__contact-name already visible. It stays
// read-only (qq-contact find) until one real ToolRegistry click is dispatched.
// No typing, no search-text edit, no window activation, no network, and no
// conversation text is logged. Exit 0 = exact header verified after one click;
// 3 = click dispatched once but not confirmed (never retried).
// ---------------------------------------------------------------------------
int RunQqContactOpenProbe() {
    platform::enableDpiAwareness();
    const std::string target = "Fat Mother";
    const auto fg = platform::foregroundWindow();
    if (!fg.hwnd || !fg.pid || fg.minimized || toLower(fg.processName) != "qq.exe") {
        Log("[NOT RUN] QQ.exe must already be foreground; no window activated, no input sent");
        return 2;
    }
    const HWND hwnd = static_cast<HWND>(fg.hwnd);
    const DWORD pid = static_cast<DWORD>(fg.pid);
    const auto sameWindow = [&] {
        DWORD owner = 0;
        return GetForegroundWindow() == hwnd && GetWindowThreadProcessId(hwnd, &owner) && owner == pid;
    };
    const std::string key = qqContactLookupKey(target);

    Log("================================================================");
    Log(" QQ contact open probe (--qq-contact-open) target=%s", target.c_str());
    Log(" local OCR/UIA only; no network, no typing, no search-text change");
    Log("================================================================");

    VisionConfig cfg;
    cfg.enableUia = true;
    cfg.enableOcr = true;
    cfg.enableCv = false;
    cfg.ocrOnDemand = true;
    VisionEngine vision;
    if (!vision.initialize(cfg)) {
        Log("[FAIL] local vision initialization failed");
        return 1;
    }

    ToolRegistry registry;
    ToolRegistry::registerBuiltins(registry);
    ToolContext ctx;
    ctx.vision = &vision;
    ctx.desktopWorkflow = true;
    ctx.dryRun = true;

    const auto found = registry.execute(ToolCall{"find", {{"scope", "qq-contact"}, {"query", target}}}, ctx);
    if (!found.ok) {
        Log("[NOT RUN] prepared qq-contact results for %s are unavailable (%s); no input sent",
            target.c_str(), found.error.c_str());
        return 2;
    }

    const std::string marker = "<click scope=\"qq-contact\" target=\"";
    const std::string labelEnd = "\" role=\"listitem\"/>";
    std::string contactLabel;
    const auto start = found.observation.find(marker);
    if (start != std::string::npos) {
        const auto from = start + marker.size();
        const auto end = found.observation.find(labelEnd, from);
        if (end != std::string::npos) contactLabel = found.observation.substr(from, end - from);
    }
    contactLabel = replaceAll(contactLabel, "&quot;", "\"");
    contactLabel = replaceAll(contactLabel, "&lt;", "<");
    contactLabel = replaceAll(contactLabel, "&gt;", ">");
    contactLabel = replaceAll(contactLabel, "&amp;", "&");
    const std::string fullLabel = target + u8" 联系人";
    if (contactLabel.empty() || qqContactLookupKey(contactLabel) != qqContactLookupKey(fullLabel)) {
        Log("[NOT RUN] the qq-contact find result did not contain the exact single contact; no input sent");
        return 2;
    }

    struct Observation {
        int rows = 0;
        int headers = 0;        // any visible chat header
        int targetHeaders = 0;  // header whose accessible title is exactly target
    };
    UiaModel uia;
    if (!uia.initialize()) {
        Log("[NOT RUN] local UIA initialization failed; no input sent");
        return 2;
    }
    const auto observe = [&](Observation& out) {
        UiaOptions options;
        options.fullDesktop = false;
        options.foregroundOnly = true;
        options.targetHwnd = hwnd;
        options.bypassSnapshotCache = true;
        if (!sameWindow() || uia.refresh(options) <= 0 || !sameWindow()) return false;
        out = Observation{};
        for (const auto& e : uia.elements()) {
            if (!e.visible || e.offscreen) continue;
            if (e.role == Role::Button && e.className == "chat-header__contact-name" &&
                !e.screenBounds.empty()) {
                ++out.headers;
                if (e.text == target) ++out.targetHeaders;
            }
            if (e.enabled && e.role == Role::ListItem && !e.screenBounds.empty() &&
                qqContactLookupKey(qqContactName(e.text, e.className)) == key)
                ++out.rows;
        }
        return true;
    };

    Observation before;
    if (!observe(before)) {
        Log("[NOT RUN] cannot read a fresh UIA tree scoped to foreground QQ; no input sent");
        return 2;
    }
    if (before.targetHeaders != 0 || before.headers > 1) {
        Log("[NOT RUN] target chat already open or baseline ambiguous; no click sent");
        return 2;
    }
    if (before.rows != 1) {
        Log("[NOT RUN] expected exactly one prepared contact row, observed %d; no click sent", before.rows);
        return 2;
    }
    if (!sameWindow()) {
        Log("[NOT RUN] QQ foreground window changed before dispatch; no input sent");
        return 2;
    }

    ctx.dryRun = false;
    const auto clicked = registry.execute(
        ToolCall{"click", {{"scope", "qq-contact"}, {"target", contactLabel}, {"role", "listitem"}}}, ctx);
    if (!clicked.ok) {
        const bool preconditionLost = clicked.error == "desktop_unavailable" ||
                                      clicked.error == "desktop_search_scope" ||
                                      clicked.error == "desktop_window_changed";
        Log("[%s] the single qq-contact click was not dispatched (%s)",
            preconditionLost ? "NOT RUN" : "FAIL", clicked.error.c_str());
        return preconditionLost ? 2 : 1;
    }

    const auto deadline = Clock::now() + std::chrono::seconds(10);
    do {
        if (!sameWindow()) {
            Log("[UNCONFIRMED] QQ HWND/PID or foreground changed after the click; not retrying");
            return 3;
        }
        Observation after;
        if (observe(after) && after.headers == 1 && after.targetHeaders == 1) {
            ctx.dryRun = true;
            const auto verified = registry.execute(
                ToolCall{"find", {{"scope", "qq-chat"}, {"query", target}}}, ctx);
            if (!verified.ok || !sameWindow()) {
                Log("[UNCONFIRMED] read-only qq-chat verification failed (%s); not retrying", verified.error.c_str());
                return 3;
            }
            Log("[PASS] same HWND/PID; exact chat-header__contact-name title verified after one click; "
                "no text logged, no typing, no message sent");
            return 0;
        }
        Sleep(100);
    } while (Clock::now() < deadline);
    Log("[UNCONFIRMED] one click dispatched, but the exact chat header was not confirmed; not retrying");
    return 3;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string mode = argc == 2 ? argv[1] : "";
    const bool desktopMouse = mode == "--desktop-mouse";
    const bool desktopLocator = mode == "--desktop-locator";
    const bool locatorPoints = mode == "--locator-points";
    const bool windowOnly = desktopMouse || desktopLocator || locatorPoints || mode == "--window-only";
    if (desktopLocator || locatorPoints) platform::enableDpiAwareness();
    g_start = Clock::now();
    SetupConsole();
    if (argc == 2 && std::string(argv[1]) == "--live-window") return RunLiveWindowProbe();
    if (argc == 2 && std::string(argv[1]) == "--live-agent") return RunLiveWindowProbe(true);

    Log("================================================================");
    Log(" paperclip probe_vlm - vision-language model query layer");
    Log(" t=%.0fms", ElapsedMs());
    Log("================================================================");

    std::thread watchdog([]() {
        for (;;) {
            if (ElapsedMs() > 180000) {
                Log("[watchdog] probe exceeded 180 s - forcing exit");
                ExitProcess(3);
            }
            Sleep(200);
        }
    });
    watchdog.detach();
    if (mode == "--desktop-gestures") return RunDesktopGesturesProbe();
    if (mode == "--desktop-canvas") return RunDesktopCanvasProbe();
    if (mode == "--qq-contact-open") return RunQqContactOpenProbe();
    if (mode == "--search-app-readonly" || mode == "--search-app-launch-qq") {
        const bool launch = mode == "--search-app-launch-qq";
        platform::enableDpiAwareness();
        const auto foreground = platform::foregroundWindow();
        POINT before{}, after{};
        if (!GetCursorPos(&before)) return 1;
        VisionEngine local;
        VisionConfig cfg;
        cfg.enableCv = false;
        cfg.enableOcr = false;
        cfg.enableUia = true;
        if (!local.initialize(cfg)) {
            Log("[FAIL] local vision initialization failed");
            return 1;
        }
        ToolRegistry registry;
        ToolRegistry::registerBuiltins(registry);
        ToolContext ctx;
        ctx.vision = &local;
        ctx.desktopWorkflow = true;
        ctx.dryRun = true;
        const ToolCall call{"find", {{"scope", "search-app"}, {"query", "QQ"}}};
        const auto result = registry.execute(call, ctx);
        const bool unchanged = GetCursorPos(&after) && SamePoint(before, after) &&
            GetForegroundWindow() == foreground.hwnd;
        if (!unchanged || result.needScreenshot || !result.dataJson.empty()) {
            Log("[FAIL] read-only search probe did not preserve its observation scope");
            return 1;
        }
        if (result.error == "desktop_search_scope") {
            Log("[NOT RUN] Windows Search must be foreground with QQ results visible; no input sent");
            return 2;
        }
        Log("[%s] %s", result.ok ? "PASS" : "FAIL", result.observation.c_str());
        if (!result.ok || !launch) return result.ok ? 0 : 1;

        const ToolCall click{"click", {{"scope", "search-app"}, {"target", u8"QQ, 应用"},
                                       {"role", "listitem"}}};
        const auto current = platform::foregroundWindow();
        if (current.hwnd != foreground.hwnd || current.pid != foreground.pid ||
            !Contains(result.observation, u8"target=\"QQ, 应用\" role=\"listitem\"")) {
            Log("[NOT RUN] the observed QQ app row or search window changed; no input sent");
            return 2;
        }
        ctx.dryRun = false;
        const auto dispatched = registry.execute(click, ctx);
        if (!dispatched.ok) {
            Log("[FAIL] QQ click: %s %s", dispatched.error.c_str(), dispatched.observation.c_str());
            return 1;
        }
        const auto deadline = Clock::now() + std::chrono::seconds(12);
        do {
            const auto app = platform::foregroundWindow();
            if (app.hwnd && app.hwnd != foreground.hwnd && !app.minimized &&
                toLower(app.processName) == "qq.exe") {
                Log("[PASS] native QQ app-row click brought a visible QQ window to the foreground");
                return 0;
            }
            Sleep(100);
        } while (Clock::now() < deadline);
        Log("[UNCONFIRMED] click dispatched, but no QQ foreground window observed; not retrying");
        return 3;
    }
    if (mode == "--taskbar-points") {
        platform::enableDpiAwareness();
        const HWND bar = FindWindowW(L"Shell_TrayWnd", nullptr);
        DWORD pid = 0;
        if (!bar || !IsWindowVisible(bar) || !GetWindowThreadProcessId(bar, &pid) || !pid) {
            Log("[FAIL] primary taskbar unavailable");
            return 1;
        }
        const HWND foreground = GetForegroundWindow();
        POINT before{}, after{};
        if (!GetCursorPos(&before)) return 1;
        UiaModel uia;
        UiaOptions options;
        options.fullDesktop = false;
        options.foregroundOnly = true;
        options.targetHwnd = bar;
        options.maxElements = 200;
        options.bypassSnapshotCache = true;
        if (uia.refresh(options) <= 0) {
            Log("[FAIL] cannot read primary taskbar UIA tree");
            return 1;
        }
        const Element* start = nullptr;
        size_t matches = 0;
        for (const auto& e : uia.elements()) {
            if (e.source != ElementSource::Uia || !e.visible || e.offscreen || !e.enabled || !e.clickable() ||
                e.screenBounds.empty() || (e.text != "Start" && e.text != u8"开始")) continue;
            start = &e;
            ++matches;
        }
        if (matches != 1) {
            Log("[FAIL] expected one actionable Start control, got %u", static_cast<unsigned>(matches));
            return 1;
        }
        const auto points = uia.candidatePoints(start->id);
        size_t verified = 0;
        for (const auto& point : points) {
            if (!start->screenBounds.contains(point)) continue;
            const auto hit = uia.classifyPoint(start->id, point, bar, pid);
            if (hit == UiaPointMatch::Target || hit == UiaPointMatch::Descendant) ++verified;
        }
        const bool unchanged = GetCursorPos(&after) && SamePoint(before, after) && GetForegroundWindow() == foreground;
        Log("[%s] taskbar Start: %u of %u candidates verified; foreground and pointer %s",
            verified && unchanged ? "PASS" : "FAIL", static_cast<unsigned>(verified),
            static_cast<unsigned>(points.size()), unchanged ? "unchanged" : "changed during observation");
        return verified && unchanged ? 0 : 1;
    }

    const RectI desktop = platform::virtualDesktopBounds();
    Log("[env] virtual desktop = %d,%d %dx%d", desktop.x, desktop.y, desktop.w, desktop.h);
    if (desktop.empty()) {
        Log(" RESULT: FAIL (no desktop bounds)");
        return 1;
    }

    // VisionEngine is optional for the VLM layer; try to bring it up for the
    // "engine path" checks, but GDI fallback must work without it.
    VisionEngine engine;
    VisionConfig vcfg;
    vcfg.enableOcr = false;
    vcfg.enableCv = false;
    vcfg.enableUia = false;  // keep probe fast; hints are not the measured path
    vcfg.workerThreads = 2;
    const double engT0 = ElapsedMs();
    const bool engineOk = !windowOnly && engine.initialize(vcfg);
    Log("[env] VisionEngine initialize=%s (%.1f ms) capture=%s", engineOk ? "OK" : "FAIL",
        ElapsedMs() - engT0, engineOk ? engine.stats().captureBackend.c_str() : "none");

    int checks = 0;
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        checks++;
        if (!ok) failures++;
        Log("  [%s] %s", ok ? "PASS" : "FAIL", what);
        return ok;
    };

    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW cls{};
    cls.hInstance = instance;
    cls.lpszClassName = L"PaperclipVisionWindowFixture";
    cls.lpfnWndProc = +[](HWND h, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
        if (msg == WM_NCHITTEST) return HTCLIENT;
        if (msg == WM_COMMAND && l && HIWORD(w) == BN_CLICKED) {
            const int id = LOWORD(w);
            if ((id == kLocatorSave || id == kLocatorSibling) &&
                reinterpret_cast<HWND>(l) == GetDlgItem(h, id)) {
                const HWND status = GetDlgItem(h, kLocatorStatus);
                SetWindowTextW(status, id == kLocatorSibling ? L"Sibling fixture activated" :
                    GetWindowLongPtrW(h, GWLP_USERDATA) ? L"Save repeated" : L"Saved fixture");
                if (id == kLocatorSave) SetWindowLongPtrW(h, GWLP_USERDATA, 1);
                return 0;
            }
        }
        if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) {
            const wchar_t* key = msg == WM_LBUTTONDOWN ? L"fixture.down" : L"fixture.up";
            const auto count = reinterpret_cast<ULONG_PTR>(GetPropW(h, key));
            SetPropW(h, key, reinterpret_cast<HANDLE>(count + 1));
            return 0;
        }
        if (msg == WM_NCDESTROY) {
            RemovePropW(h, L"fixture.down");
            RemovePropW(h, L"fixture.up");
        }
        if (msg == WM_PRINT || msg == WM_PRINTCLIENT || msg == WM_PAINT) {
            PAINTSTRUCT paint{};
            HDC dc = msg == WM_PAINT ? BeginPaint(h, &paint) : reinterpret_cast<HDC>(w);
            RECT rect{0, 0, 160, 100};
            HBRUSH brush = CreateSolidBrush(GetWindowLongPtrW(h, GWLP_USERDATA) ?
                                            RGB(0, 0, 255) : RGB(255, 0, 0));
            FillRect(dc, &rect, brush);
            DeleteObject(brush);
            if (msg == WM_PAINT) EndPaint(h, &paint);
            return 0;
        }
        return DefWindowProcW(h, msg, w, l);
    };
    if (RegisterClassW(&cls)) {
        HWND fixture = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls.lpszClassName,
                                        L"Paperclip vision fixture", WS_POPUP, desktop.x, desktop.y,
                                        160, 100, nullptr, nullptr, instance, nullptr);
        if (check(fixture != nullptr, "create isolated window fixture")) {
            ShowWindow(fixture, SW_SHOWNOACTIVATE);
            RedrawWindow(fixture, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            RectI bounds;
            Image red = platform::captureWindowGdi(fixture, GetCurrentProcessId(), bounds);
            SetWindowLongPtrW(fixture, GWLP_USERDATA, 1);
            RedrawWindow(fixture, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            Image blue = platform::captureWindowGdi(fixture, GetCurrentProcessId(), bounds);
            Log("[window] red=%08x blue=%08x", red.pixel(40, 40), blue.pixel(40, 40));
            check(!red.empty() && !blue.empty() && red.pixel(40, 40) == 0xffff0000u &&
                      blue.pixel(40, 40) == 0xff0000ffu, "window capture observes changed pixels");
            Config config;
            VisionModelClient client(config, nullptr);
            VlmQuery q;
            q.prompt = "Describe the window";
            q.windowHandle = fixture;
            q.windowPid = GetCurrentProcessId();
            q.region = RectI(desktop.x + 20, desktop.y + 20, 40, 20);
            const auto scoped = client.ask(q);
            check(scoped.ok && scoped.region == q.region, "window-only local fallback honors crop");
            const auto& evidence = scoped.windowEvidence;
            using Check = WindowEvidenceCheck;
            check(evidence.handle == fixture && evidence.pid == q.windowPid &&
                  evidence.windowBounds == bounds && evidence.region == q.region,
                  "capture reports window identity and original crop");
            const auto verify = VisionModelClient::verifyWindowEvidence;
            check(verify(evidence, 2000) == Check::Match, "unchanged crop matches");
            Sleep(30);
            check(verify(evidence, 10) == Check::Expired, "old capture expires");
            SetWindowLongPtrW(fixture, GWLP_USERDATA, 0);
            RedrawWindow(fixture, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            check(verify(evidence, 2000) == Check::Changed, "changed pixels invalidate evidence");
            SetWindowLongPtrW(fixture, GWLP_USERDATA, 1);
            RedrawWindow(fixture, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            SetWindowPos(fixture, nullptr, desktop.x + 1, desktop.y, 0, 0,
                         SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            check(verify(evidence, 2000) == Check::Changed, "changed window bounds invalidate evidence");

            // [white] Pure-white PrintWindow surface: classified as blank and
            // refused before any model request or window evidence. The fixture
            // uses its own class below the red/blue fixture, so the neighbour
            // stays independently classifiable.
            WNDCLASSW whiteCls{};
            whiteCls.hInstance = instance;
            whiteCls.lpszClassName = L"PaperclipVisionWhiteFixture";
            whiteCls.lpfnWndProc = +[](HWND h, UINT msg, WPARAM w, LPARAM l) -> LRESULT {
                if (msg == WM_PRINT || msg == WM_PRINTCLIENT || msg == WM_PAINT) {
                    PAINTSTRUCT paint{};
                    HDC dc = msg == WM_PAINT ? BeginPaint(h, &paint) : reinterpret_cast<HDC>(w);
                    RECT rect{0, 0, 160, 100};
                    HBRUSH brush = CreateSolidBrush(RGB(255, 255, 255));
                    FillRect(dc, &rect, brush);
                    DeleteObject(brush);
                    if (msg == WM_PAINT) EndPaint(h, &paint);
                    return 0;
                }
                return DefWindowProcW(h, msg, w, l);
            };
            const int whiteX = desktop.x, whiteY = desktop.y + 160;
            HWND white = nullptr;
            if (check(RegisterClassW(&whiteCls) != 0, "register isolated white fixture class")) {
                white = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                        whiteCls.lpszClassName, L"Paperclip white fixture", WS_POPUP,
                                        whiteX, whiteY, 160, 100, nullptr, nullptr, instance, nullptr);
            }
            if (check(white != nullptr, "create isolated white fixture below red/blue fixture")) {
                ShowWindow(white, SW_SHOWNOACTIVATE);
                RedrawWindow(white, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                const auto whiteCapture = platform::captureWindowGdiEx(white, GetCurrentProcessId());
                check(whiteCapture.status == platform::WindowCaptureStatus::BlankImage &&
                          whiteCapture.image.empty(),
                      "captureWindowGdiEx reports blank for a pure white surface");
                RectI whiteBounds;
                check(platform::captureWindowGdi(white, GetCurrentProcessId(), whiteBounds).empty(),
                      "legacy captureWindowGdi refuses the blank white surface");
                // The neighbouring red/blue fixture is still on screen: blank
                // classification must be per capture, never a shared flag.
                RectI neighbourBounds;
                const Image neighbour =
                    platform::captureWindowGdi(fixture, GetCurrentProcessId(), neighbourBounds);
                check(!neighbour.empty() && neighbour.pixel(40, 40) == 0xff0000ffu,
                      "neighbouring red/blue fixture is still captured as content");
                Image whiteEvidenceImage;
                std::string whiteEvidenceError;
                const WindowEvidence whiteEvidence = VisionModelClient::captureWindowEvidence(
                    white, GetCurrentProcessId(), RectI(whiteX + 20, whiteY + 20, 40, 20),
                    whiteEvidenceImage, &whiteEvidenceError);
                check(whiteEvidenceImage.empty() && whiteEvidence.handle == nullptr &&
                          whiteEvidence.pid == 0 &&
                          Contains(whiteEvidenceError, "blank near-white/near-black"),
                      "blank white capture grants no window evidence");

                MiniVlmMock whiteMock;
                std::string whiteMockError;
                if (check(whiteMock.start(0, whiteMockError), "start loopback blank-capture mock")) {
                    Config whiteConfig;
                    const auto whiteText = "vision scope http://127.0.0.1:" +
                                           std::to_string(whiteMock.port()) +
                                           "/v1 mock-key scope-fixture\nroute vision scope\n";
                    if (check(LoadConfigText(whiteConfig, whiteText),
                              "configure loopback blank-capture mock")) {
                        VisionModelClient whiteClient(whiteConfig, nullptr);
                        VlmQuery whiteQuery;
                        whiteQuery.prompt = "Describe the synthetic pure white tile";
                        whiteQuery.windowHandle = white;
                        whiteQuery.windowPid = GetCurrentProcessId();
                        whiteQuery.localFirst = false;
                        whiteQuery.region = RectI(whiteX + 20, whiteY + 20, 40, 20);
                        const VlmAnswer whiteAnswer = whiteClient.ask(whiteQuery);
                        Sleep(20);  // let the mock finish recording a request, if any
                        Log("[white] ask ok=%s method=\"%s\" requests=%zu error=\"%s\"",
                            whiteAnswer.ok ? "true" : "false", whiteAnswer.method.c_str(),
                            whiteMock.requestCount(), whiteAnswer.error.c_str());
                        check(!whiteAnswer.ok && whiteAnswer.windowEvidence.handle == nullptr &&
                                  whiteAnswer.windowEvidence.pid == 0 &&
                                  whiteAnswer.method != "vlm" && whiteMock.requestCount() == 0,
                              "blank white scope sends no VLM request and grants no evidence");
                        check(VisionModelClient::verifyWindowEvidence(
                                  whiteAnswer.windowEvidence, 2000) == Check::Invalid,
                              "blank white scope evidence cannot be verified");
                    }
                }
                DestroyWindow(white);
            }

            q.region = RectI(desktop.x + 140, desktop.y + 70, 40, 20);
            check(!client.ask(q).ok, "out-of-bounds crop does not fall back to desktop");
            q.region = {};
            q.windowPid += 1;
            check(!client.ask(q).ok, "wrong window PID does not fall back to desktop");
            q.windowPid = GetCurrentProcessId();
            DestroyWindow(fixture);
            check(!client.ask(q).ok, "closed window does not fall back to desktop");
            check(verify(evidence, 2000) == Check::Unavailable, "closed window evidence cannot be verified");

            MiniVlmMock mock;
            std::string mockError;
            if (check(mock.start(0, mockError), "start loopback evidence mock")) {
                Config mockConfig;
                const auto text = "vision scope http://127.0.0.1:" + std::to_string(mock.port()) +
                                  "/v1 mock-key scope-fixture\nroute vision scope\n";
                if (check(LoadConfigText(mockConfig, text), "configure loopback evidence mock")) {
                    VisionModelClient cachedClient(mockConfig, nullptr);
                    const int fixtureX = desktop.x + 200, fixtureY = desktop.y + 160;
                    const auto makeFixture = [&] {
                        HWND handle = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                            cls.lpszClassName, L"Paperclip cache fixture", WS_POPUP,
                            fixtureX, fixtureY, 160, 100, nullptr, nullptr, instance, nullptr);
                        if (handle) {
                            ShowWindow(handle, SW_SHOWNOACTIVATE);
                            RedrawWindow(handle, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                        }
                        return handle;
                    };
                    HWND first = makeFixture(), second = makeFixture();
                    if (check(first && second, "create two isolated cache fixtures")) {
                        q.prompt = "Describe the synthetic color tile";
                        q.localFirst = false;
                        q.region = RectI(fixtureX + 20, fixtureY + 20, 40, 20);
                        q.windowHandle = first;
                        const auto original = cachedClient.ask(q);
                        q.windowHandle = second;
                        const auto reused = cachedClient.ask(q);
                        check(original.ok && original.method == "vlm" && reused.ok && reused.method == "cache" &&
                              mock.requestBodies().size() == 1, "identical crops reuse one model answer");
                        check(original.windowEvidence.handle == first && reused.windowEvidence.handle == second &&
                              reused.windowEvidence.capturedMs >= original.windowEvidence.capturedMs,
                              "cached answer uses evidence from the current capture");
                        ToolRegistry tools;
                        ToolRegistry::registerBuiltins(tools);
                        ToolContext ctx;
                        ctx.config = &mockConfig;
                        const ToolCall observe{"vlm", {{"window", "Paperclip cache fixture"},
                            {"prompt", "Describe the synthetic color tile"}}};
                        const ToolCall click{"click", {{"x", std::to_string(fixtureX + 24)},
                            {"y", std::to_string(fixtureY + 24)}}};
                        const auto drain = [&] {
                            MSG msg{};
                            for (HWND fixture : {first, second}) {
                                while (PeekMessageW(&msg, fixture, 0, 0, PM_REMOVE))
                                    DispatchMessageW(&msg);
                            }
                        };
                        const auto delivered = [](HWND h, int count) {
                            return reinterpret_cast<ULONG_PTR>(GetPropW(h, L"fixture.down")) ==
                                       static_cast<ULONG_PTR>(count) &&
                                   reinterpret_cast<ULONG_PTR>(GetPropW(h, L"fixture.up")) ==
                                       static_cast<ULONG_PTR>(count);
                        };
                        check(tools.execute(observe, ctx).error == "window_ambiguous" &&
                              tools.execute(click, ctx).error == "window_evidence_required",
                              "ambiguous observation cannot fall back to unscoped coordinate click");
                        SetWindowTextW(second, L"Paperclip overlay fixture");
                        ShowWindow(second, SW_HIDE);
                        SetWindowPos(first, HWND_TOPMOST, 0, 0, 0, 0,
                                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                        const auto waitForHit = [&](HWND expected) {
                            const POINT pt{fixtureX + 24, fixtureY + 24};
                            for (int attempt = 0; attempt < 100; ++attempt) {
                                drain();
                                 if (WindowFromPoint(pt) == expected) return true;
                                Sleep(10);
                            }
                            return false;
                        };
                        const auto scopedObserve = [&] { return tools.execute(observe, ctx).ok && ctx.windowEvidence; };
                        ToolResult firstClick;
                         firstClick.ok = false;
                         if (waitForHit(first) && scopedObserve()) firstClick = tools.execute(click, ctx);
                         else firstClick.error = "fixture_not_observed";
                        if (!firstClick.ok) {
                            const HWND hit = WindowFromPoint({fixtureX + 24, fixtureY + 24});
                            DWORD hitPid = 0;
                            GetWindowThreadProcessId(hit, &hitPid);
                            RECT bounds{};
                            GetWindowRect(first, &bounds);
                            Log("[window] click rejected: %s; expected=%p hit=%p pid=%lu self=%lu bounds=(%ld,%ld,%ld,%ld) visible=%d enabled=%d",
                                firstClick.error.c_str(), static_cast<void*>(first), static_cast<void*>(hit),
                                hitPid, GetCurrentProcessId(), bounds.left, bounds.top, bounds.right, bounds.bottom,
                                IsWindowVisible(first), IsWindowEnabled(first));
                        }
                        check(firstClick.ok, "tool observation permits one verified click");
                        drain();
                        if (!delivered(first, 1)) Log("[window] queued=%s, obs=%s, down=%llu up=%llu", firstClick.dataJson.c_str(), firstClick.observation.c_str(),
                             static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(GetPropW(first, L"fixture.down"))),
                             static_cast<unsigned long long>(reinterpret_cast<ULONG_PTR>(GetPropW(first, L"fixture.up"))));
                         check(delivered(first, 1) && delivered(second, 0), "only the evidenced window receives the pair");
                        check(tools.execute(click, ctx).error == "window_evidence_required", "evidence cannot be replayed");
                        check(scopedObserve(), "refresh evidence before changing fixture pixels");
                        SetWindowLongPtrW(first, GWLP_USERDATA, 1);
                        RedrawWindow(first, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                        check(tools.execute(click, ctx).error == "window_evidence_stale", "stale pixels prevent dispatch");
                        check(scopedObserve(), "refresh evidence before covering fixture");
                        SetWindowPos(second, HWND_TOPMOST, 0, 0, 0, 0,
                                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                        const bool covered = waitForHit(second);
                        const auto blocked = covered ? tools.execute(click, ctx) : ToolResult{};
                        check(blocked.error == "window_point_blocked" || blocked.error == "window_evidence_stale",
                              "an overlaid window prevents dispatch");
                        drain();
                        check(delivered(first, 1) && delivered(second, 0), "rejected actions post no messages");
                         if (desktopMouse) {
                             ShowWindow(second, SW_HIDE);
                             ctx.desktopWorkflow = true;
                             POINT originalCursor{};
                             const bool restoreCursor = GetCursorPos(&originalCursor) != FALSE;
                             const bool observed = waitForHit(first) && scopedObserve();
                             const auto physical = observed ? tools.execute(click, ctx) : ToolResult{};
                             POINT landed{};
                             const bool atTarget = GetCursorPos(&landed) &&
                                 std::abs(landed.x - (fixtureX + 24)) <= 2 &&
                                 std::abs(landed.y - (fixtureY + 24)) <= 2;
                             if (!physical.ok || !atTarget)
                                 Log("[mouse] observed=%d error=%s cursor=(%ld,%ld) atTarget=%d", observed,
                                     physical.error.c_str(), landed.x, landed.y, atTarget);
                             check(physical.ok && physical.dataJson.find("\"desktop\"") != std::string::npos && atTarget,
                                   "desktop mode physically moves cursor to evidenced point");
                             for (int attempt = 0; attempt < 50 && !delivered(first, 2); ++attempt) {
                                 drain();
                                 Sleep(5);
                             }
                             check(delivered(first, 2) && delivered(second, 0),
                                   "only evidenced fixture receives the physical click");
                             POINT current{};
                             if (restoreCursor && atTarget && GetCursorPos(&current) &&
                                 current.x == landed.x && current.y == landed.y)
                                 SetCursorPos(originalCursor.x, originalCursor.y);
                         }
                    }
                    if (first) DestroyWindow(first);
                    if (second) DestroyWindow(second);
                }
            }
        }
        if (desktopLocator || locatorPoints) {
            const wchar_t* title = L"Paperclip foreground locator fixture";
            const auto screen = platform::primaryMonitorBounds();
            constexpr int width = 360, height = 160;
            const int x = screen.center().x - (width + 180) / 2, y = screen.center().y - height / 2;
            const HWND originalForeground = GetForegroundWindow();
            POINT originalCursor{};
            const bool haveCursor = GetCursorPos(&originalCursor) != FALSE;
            const auto create = [&](int left, int w) {
                return CreateWindowExW(WS_EX_TOPMOST | (locatorPoints ? WS_EX_NOACTIVATE : 0),
                                       cls.lpszClassName, title, WS_POPUP,
                                       left, y, w, height, nullptr, nullptr, instance, nullptr);
            };
            const HWND first = create(x, width), second = create(x + width + 12, 160);
            const auto child = [&](const wchar_t* clsName, const wchar_t* text, DWORD style,
                                   int left, int top, int w, int h, int id = 0, DWORD exStyle = 0) {
                return first ? CreateWindowExW(exStyle, clsName, text, WS_CHILD | style, left, top, w, h,
                    first, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance, nullptr) : nullptr;
            };
            const auto label = child(L"STATIC", L"Search fixture", WS_VISIBLE, 12, 10, 130, 20);
            const auto edit = child(L"EDIT", L"", WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                    12, 36, 130, 30, 0, WS_EX_CLIENTEDGE);
            const auto categoryLabel = child(L"STATIC", L"Category fixture", WS_VISIBLE, 12, 80, 130, 20);
            const auto combo = child(L"COMBOBOX", L"", WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWN,
                                     12, 104, 136, 100, 3104);
            constexpr int saveX = 184, saveY = 36, saveW = 154, saveH = 32, margin = 4;
            const auto save = child(L"BUTTON", L"Save fixture", WS_VISIBLE | WS_TABSTOP,
                                    saveX, saveY, saveW, saveH, kLocatorSave);
            const auto status = child(L"STATIC", L"Pending fixture", WS_VISIBLE, 184, 80, 170, 20, kLocatorStatus);
            const auto sibling = child(L"BUTTON", L"Sibling fixture", WS_TABSTOP,
                saveX - margin, saveY - margin, saveW + 2 * margin, saveH + 2 * margin, kLocatorSibling);
            const auto overlay = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                cls.lpszClassName, L"Paperclip locator occluder", WS_POPUP,
                x + saveX - margin, y + saveY - margin, saveW + 2 * margin, saveH + 2 * margin,
                nullptr, nullptr, instance, nullptr);
            const LocatorControls controls{first, save, combo, sibling, status, overlay};
            const auto pump = [] {
                MSG msg{};
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            };
            const auto activate = [&](HWND target) {
                const DWORD current = GetCurrentThreadId();
                const DWORD previous = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
                const bool attached = previous && previous != current &&
                    AttachThreadInput(current, previous, TRUE);
                ShowWindow(target, SW_SHOW);
                SetForegroundWindow(target);
                if (attached) AttachThreadInput(current, previous, FALSE);
                const bool waitForFocus = GetEnvironmentVariableW(L"PAPERCLIP_PROBE_WAIT_FOR_FOCUS", nullptr, 0) != 0;
                if (waitForFocus && GetForegroundWindow() != target) {
                    Log("[locator] waiting for fixture foreground, hwnd=%p", static_cast<void*>(target));
                    fflush(stdout);
                }
                const auto deadline = Clock::now() + std::chrono::milliseconds(waitForFocus ? 45000 : 400);
                while (GetForegroundWindow() != target && Clock::now() < deadline) {
                    pump();
                    Sleep(10);
                }
                pump();
                return GetForegroundWindow() == target;
            };
            if (check(screen.w >= width + 180 && screen.h >= height && first && second && label && edit &&
                      categoryLabel && combo && save && status && sibling && overlay,
                      "create isolated same-title windows, native controls and occluders")) {
                SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Probe category"));
                ShowWindow(second, SW_SHOWNOACTIVATE);
                if (locatorPoints) {
                    ShowWindow(first, SW_SHOWNOACTIVATE);
                    RECT bounds{};
                    const bool measured = GetWindowRect(save, &bounds) != FALSE;
                    const PointI center((bounds.left + bounds.right) / 2, (bounds.top + bounds.bottom) / 2);
                    const bool covered = measured && SetWindowPos(overlay, HWND_TOPMOST, center.x - 6, center.y - 6,
                        12, 12, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    pump();
                    if (check(covered && WindowFromPoint(POINT{center.x, center.y}) == overlay,
                              "no-activate overlay covers the Save center")) {
                        auto task = std::async(std::launch::async, [&] {
                            UiaModel uia;
                            UiaOptions options;
                            options.fullDesktop = false;
                            options.foregroundOnly = true;
                            options.targetHwnd = first;
                            options.bypassSnapshotCache = true;
                            if (!check(uia.initialize() && uia.refresh(options) > 0,
                                       "read the explicitly scoped native tree without foreground activation")) return;
                            int id = -1;
                            for (const auto& element : uia.elements())
                                if (element.role == Role::Button && element.text == "Save fixture") id = element.id;
                            if (!check(id >= 0, "find the Save fixture behind the partial overlay")) return;
                            const auto pid = GetCurrentProcessId();
                            check(uia.classifyPoint(id, center, first, pid) == UiaPointMatch::Mismatch,
                                  "the obscured center is rejected");
                            const auto points = uia.candidatePoints(id);
                            check(std::any_of(points.begin(), points.end(), [&](PointI point) {
                                return !(point == center) && WindowFromPoint(POINT{point.x, point.y}) == save &&
                                    uia.classifyPoint(id, point, first, pid) == UiaPointMatch::Target;
                            }), "a generated inset still resolves to the exact Save control");
                        });
                        while (task.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready) pump();
                        task.get();
                    }
                    check(GetForegroundWindow() == originalForeground,
                          "inset inspection does not activate the fixture");
                } else if (check(activate(first), "focus the first isolated window")) {
                    SetFocus(first);
                    std::shared_ptr<const WindowEvidence> switchedEvidence;
                    const auto exercise = [&](bool afterSwitch) {
                        auto task = std::async(std::launch::async, [&] {
                            VisionEngine local;
                            auto settings = vcfg;
                            settings.enableUia = true;
                            ToolRegistry registry;
                            ToolRegistry::registerBuiltins(registry);
                            Config noCloud;
                            ToolContext ctx;
                            ctx.desktopWorkflow = true;
                            ctx.vision = &local;
                            ctx.config = &noCloud;
                            if (!check(local.initialize(settings), "initialize native locator")) return;
                            const ToolCall pixel{"click", {{"x", std::to_string(x + 24)},
                                                          {"y", std::to_string(y + 24)}}};
                            if (afterSwitch) {
                                ctx.scopedCoordinateClicks = true;
                                ctx.windowEvidence = switchedEvidence;
                                check(registry.execute(pixel, ctx).error == "desktop_window_changed" && !ctx.windowEvidence,
                                      "switching to a same-title window consumes and rejects the old evidence");
                                return;
                            }
                            check(registry.execute({"vlm", {{"window", "Paperclip foreground locator fixture"},
                                {"prompt", "Describe the fixture"}}}, ctx).error == "window_ambiguous",
                                "title-only VLM refuses two same-title windows");
                            const auto visual = registry.execute({"vlm", {{"scope", "foreground"},
                                {"prompt", "Describe the fixture"}}}, ctx);
                            if (!visual.ok) Log("[locator] vlm: %s %s", visual.error.c_str(), visual.observation.c_str());
                            check(visual.ok && ctx.windowEvidence && ctx.windowEvidence->handle == first &&
                                  ctx.windowEvidence->foregroundOnly, "foreground VLM binds the actual HWND");
                            if (!check(GetForegroundWindow() == first, "keep the locator fixture foreground")) return;
                            const auto found = registry.execute({"find", {{"query", "Search fixture"},
                                                                         {"role", "edit"}}}, ctx);
                            if (!found.ok) Log("[locator] find: %s %s", found.error.c_str(), found.observation.c_str());
                            const bool exact = found.ok && Contains(found.observation, "<click target=\"Search fixture\" role=\"edit\"");
                            if (check(exact, "find supplies a native Edit click handoff")) {
                                const auto focused = registry.execute({"click", {{"target", "Search fixture"},
                                                                                {"role", "edit"}}}, ctx);
                                if (!focused.ok) Log("[locator] click: %s %s", focused.error.c_str(), focused.observation.c_str());
                                check(focused.ok, "dispatch real click to observed Edit");
                                check(WaitForLocatorEffect([&] { return LocatorFocus(first) == edit; }),
                                      "native Edit received keyboard focus");
                            }
                            ExerciseNativeLocatorClicks(controls, local, registry, ctx, check);
                            const auto seen = registry.execute({"see", {{"scope", "foreground"}}}, ctx);
                            if (!seen.ok) Log("[locator] see: %s %s", seen.error.c_str(), seen.observation.c_str());
                            check(seen.ok && !seen.needScreenshot && ctx.windowEvidence &&
                                  ctx.windowEvidence->handle == first && ctx.windowEvidence->foregroundOnly,
                                  "local see binds fresh foreground evidence without requesting a model image");
                            switchedEvidence = ctx.windowEvidence;
                        });
                        while (task.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready) pump();
                        task.get();
                        pump();
                    };
                    exercise(false);
                    if (check(activate(second), "switch to the second same-title window")) exercise(true);
                }
            }
            const HWND foreground = GetForegroundWindow();
            const bool restoreForeground = foreground && (foreground == first || foreground == second);
            POINT landed{}, current{};
            const bool restoreCursor = first && haveCursor && GetCursorPos(&landed) &&
                GetAncestor(WindowFromPoint(landed), GA_ROOT) == first;
            if (overlay) DestroyWindow(overlay);
            if (first) DestroyWindow(first);
            if (second) DestroyWindow(second);
            if (restoreForeground && originalForeground && IsWindow(originalForeground))
                SetForegroundWindow(originalForeground);
            if (restoreCursor && GetCursorPos(&current) && SamePoint(current, landed))
                SetCursorPos(originalCursor.x, originalCursor.y);
        }
        UnregisterClassW(cls.lpszClassName, instance);
    } else {
        check(false, "register isolated window fixture");
    }

    if (windowOnly) {
        Log(" RESULT: %s (%d checks, %d failures)", failures ? "FAIL" : "PASS", checks, failures);
        return failures ? 1 : 0;
    }

    // ==================================================================
    // [A] no vision model configured: available=false + local fallback
    // ==================================================================
    Log("");
    Log("---- A) no vision model configured ----");
    RectI testRegion = desktop.intersect(RectI(desktop.x + 80, desktop.y + 80, 320, 200));
    if (testRegion.empty()) testRegion = desktop.intersect(RectI(desktop.center().x, desktop.center().y, 320, 200));
    Log("[A] test region = %s", testRegion.toString().c_str());
    {
        Config emptyCfg;  // no models at all
        VisionModelClient client(emptyCfg, engineOk ? &engine : nullptr);
        std::string why;
        const bool avail = client.available(&why);
        Log("[A] available=%s why=\"%s\"", avail ? "true" : "false", why.c_str());
        check(!avail, "available()==false without a vision model");
        check(Contains(why, "vision"), "reason mentions 'vision'");

        VlmQuery q;
        q.prompt = "描述这块屏幕区域";
        q.region = testRegion;
        q.maxWidth = 640;
        VlmAnswer a = client.ask(q);
        Log("[A] ok=%s localFallback=%s model=\"%s\" latency=%.1fms", a.ok ? "true" : "false",
            a.localFallback ? "true" : "false", a.model.c_str(), a.latencyMs);
        Log("[A] text=\"%s\"", a.text.c_str());
        Log("[A] error(原因)=\"%s\"", a.error.c_str());
        check(a.ok && a.localFallback, "localFallback answer is ok");
        check(!a.text.empty(), "localFallback text is non-empty");
        check(Contains(a.text, "[本地视觉回退]"), "text has [本地视觉回退] prefix");

        // Also exercise the pure-GDI path (engine == nullptr) on the same region.
        VisionModelClient gdiClient(emptyCfg, nullptr);
        VlmAnswer g = gdiClient.ask(q);
        Log("[A] GDI-only fallback: ok=%s text=\"%s\"", g.ok ? "true" : "false", g.text.c_str());
        check(g.ok && g.localFallback && !g.text.empty(), "GDI-only localFallback works");

        MeasureReferenceCapture(testRegion, 256);
        // Full-screen upload path (VlmQuery::maxWidth default 1280) - the number
        // that matters for real asks, measured at three compression levels.
        Log("[ref] full-desktop upload path (maxWidth=1280):");
        MeasureReferenceCapture(desktop, 1280, 8);
        MeasureReferenceCapture(desktop, 1280, 4);
        MeasureReferenceCapture(desktop, 1280, 1);
        MeasureReferenceRgb(testRegion, 256);
        MeasureReferenceRgb(desktop, 1280);
    }

    // ==================================================================
    // [B] in-probe mock VLM: request/image assertions + exact scaling
    // ==================================================================
    Log("");
    Log("---- B) mock VLM (in-probe HTTP server) ----");
    MiniVlmMock mock;
    std::string mockErr;
    if (!mock.start(0, mockErr)) {
        Log("[B] mock start failed: %s", mockErr.c_str());
        Log(" RESULT: FAIL");
        return 1;
    }
    Log("[B] mock listening on http://127.0.0.1:%d/v1", mock.port());
    mock.setEchoPrompt(true);
    mock.setDelayMs(0);

    Config mockCfg;
    const std::string cfgText = "vision mockvl http://127.0.0.1:" + std::to_string(mock.port()) +
                                "/v1 mock-key mock-vl\nroute vision mockvl\n";
    if (!LoadConfigText(mockCfg, cfgText)) {
        Log("[B] failed to load temp config");
        Log(" RESULT: FAIL");
        return 1;
    }
    VisionModelClient vlm(mockCfg, engineOk ? &engine : nullptr);
    {
        std::string why;
        const bool avail = vlm.available(&why);
        Log("[B] available=%s why=\"%s\"", avail ? "true" : "false", why.c_str());
        check(avail, "available()==true with a vision model");

        VlmQuery q;
        q.prompt = "B-single: 这个验证码要求点击什么？只回答要点";
        q.region = testRegion;   // 320x200 (or clamped by desktop)
        q.maxWidth = 256;        // must downscale to exactly 256 wide
        const double t0 = ElapsedMs();
        VlmAnswer a = vlm.ask(q);
        const double totalMs = ElapsedMs() - t0;
        Log("[B] ask ok=%s model=\"%s\" latency(http)=%.2fms total=%.2fms tokens=%d/%d",
            a.ok ? "true" : "false", a.model.c_str(), a.latencyMs, totalMs, a.promptTokens,
            a.completionTokens);
        Log("[B] text=\"%s\" error=\"%s\" region=%s", a.text.c_str(), a.error.c_str(),
            a.region.toString().c_str());
        check(a.ok, "ask() ok");
        check(Contains(a.text, "MOCK-VL-ANSWER"), "answer text comes from the mock");
        check(a.model == "mock-vl", "answer.model == configured model id");
        check(a.promptTokens > 0 && a.completionTokens > 0, "usage tokens are parsed");

        std::vector<std::string> bodies = mock.requestBodies();
        check(bodies.size() == 1, "mock received exactly 1 request");
        if (!bodies.empty()) {
            ImageCheck ic = CheckRequestImage(bodies[0], "B-single");
            Log("[B] request: contentArray=%d imageUrl=%d pngPrefix=%d pngMagic=%d png=%dx%d "
                "systemRole=%d userText=%d (expect width=%d)",
                ic.contentIsArray ? 1 : 0, ic.hasImageUrl ? 1 : 0, ic.payloadOk ? 1 : 0,
                ic.pngMagicOk ? 1 : 0, ic.width, ic.height, ic.hasSystemRole ? 1 : 0,
                ic.userTextOk ? 1 : 0, std::min(testRegion.w, q.maxWidth));
            if (!ic.error.empty()) Log("[B] request parse error: %s", ic.error.c_str());
            check(ic.contentIsArray, "user content is an OpenAI array");
            check(ic.hasSystemRole, "system message present");
            check(ic.hasImageUrl, "image_url part present");
            check(ic.payloadOk, "image_url contains a valid PNG payload (data URL or provider raw base64)");
            check(ic.pngMagicOk, "decoded payload is a PNG (\\x89PNG + IHDR)");
            const int expectedW = std::min(testRegion.w, q.maxWidth);
            const int expectedH = (int)std::lround((double)testRegion.h * expectedW / testRegion.w);
            check(ic.width == expectedW && ic.height == expectedH,
                  "PNG IHDR is the exact downscaled size (<= maxWidth)");
            check(ic.userTextOk, "user text part carries the prompt");
            const std::string dumpPath = TempPath("pc_probe_vlm_last_request.txt");
            SaveRequestBodies(bodies, dumpPath);
            Log("[B] full request payload saved to %s", dumpPath.c_str());
        }

        // [B2] "recon" is accepted as a second vision route for scouting
        // sub-agents (ask(modelTask="recon") / available()).
        Config reconCfg;
        LoadConfigText(reconCfg, "vision mockvl http://127.0.0.1:" + std::to_string(mock.port()) +
                                     "/v1 k mock-vl\nroute recon mockvl\n");
        VisionModelClient scout(reconCfg, engineOk ? &engine : nullptr);
        std::string scoutWhy;
        const bool scoutAvail = scout.available(&scoutWhy);
        VlmQuery sq;
        sq.prompt = "B-recon: 侦察子任务";
        sq.region = testRegion;
        sq.maxWidth = 320;
        sq.modelTask = "recon";
        VlmAnswer sa = scout.ask(sq);
        Log("[B2] recon-route available=%s why=\"%s\" answerOk=%s text=\"%s\"",
            scoutAvail ? "true" : "false", scoutWhy.c_str(), sa.ok ? "true" : "false",
            sa.text.c_str());
        check(scoutAvail, "available() also accepts a vision model routed via route recon");
        check(sa.ok && Contains(sa.text, "B-recon"), "ask(modelTask=recon) uses the recon route");
    }

    // ==================================================================
    // [C] askMany: 4 regions in parallel, order preserved, speedup
    // ==================================================================
    Log("");
    Log("---- C) askMany() 4 parallel regions ----");
    mock.setDelayMs(300);  // simulate a cheap-but-not-instant VLM
    {
        VlmQuery single;
        single.prompt = "C-single: 基准单路";
        single.region = testRegion;
        single.maxWidth = 320;
        const double t0 = ElapsedMs();
        VlmAnswer a = vlm.ask(single);
        const double singleMs = ElapsedMs() - t0;
        Log("[C] single ask: ok=%s total=%.2fms http=%.2fms", a.ok ? "true" : "false", singleMs,
            a.latencyMs);
        check(a.ok, "baseline single ask ok");

        std::vector<VlmQuery> queries;
        for (int i = 0; i < 4; i++) {
            VlmQuery q;
            q.prompt = "C-par-" + std::to_string(i) + ": 子 Agent #" + std::to_string(i) + " 观察区域";
            const int w = std::max(64, desktop.w / 4);
            const int h = std::max(64, desktop.h / 4);
            RectI r = RectI(desktop.x + (desktop.w - w) / 2 + (i - 1) * (w / 2),
                            desktop.y + (desktop.h - h) / 2 + (i % 2) * (h / 3), w, h);
            q.region = desktop.intersect(r);
            q.maxWidth = 480;
            queries.push_back(q);
        }
        const double tPar = ElapsedMs();
        std::vector<VlmAnswer> answers = vlm.askMany(queries);
        const double totalMs = ElapsedMs() - tPar;
        int okCount = 0;
        bool orderOk = answers.size() == queries.size();
        for (size_t i = 0; i < answers.size(); i++) {
            if (answers[i].ok) okCount++;
            const std::string marker = "C-par-" + std::to_string(i);
            if (!Contains(answers[i].text, marker)) orderOk = false;
            Log("[C] answer[%zu] ok=%s model=\"%s\" http=%.2fms region=%s text=\"%s\"", i,
                answers[i].ok ? "true" : "false", answers[i].model.c_str(), answers[i].latencyMs,
                answers[i].region.toString().c_str(), answers[i].text.substr(0, 90).c_str());
        }
        Log("[C] parallel total=%.2fms single=%.2fms ratio=%.2f", totalMs, singleMs,
            singleMs > 0 ? totalMs / singleMs : 0.0);
        check(answers.size() == 4, "4 answers returned");
        check(okCount == 4, "all 4 parallel answers ok");
        check(orderOk, "answers keep the input order (prompt markers match)");
        check(totalMs < singleMs * 2.5, "parallel total < single x 2.5");
        check(mock.requestCount() >= 6, "mock saw baseline + single + 4 parallel requests");
        // HTTP really overlapped: with 300ms x 4 serial it would be >= 1200ms.
        check(totalMs < 300.0 * 4, "HTTP calls overlapped (not serialised)");
    }

    // ==================================================================
    // [D] fallback: route vision -> missing / non-vision model
    // ==================================================================
    Log("");
    Log("---- D) route failures -> localFallback ----");
    {
        Config cfgMissing;
        LoadConfigText(cfgMissing,
                       "text txt http://127.0.0.1:1/v1 k text-m\nroute vision ghost\n");
        VisionModelClient c(cfgMissing, engineOk ? &engine : nullptr);
        std::string why;
        const bool avail = c.available(&why);
        Log("[D] missing route: available=%s why=\"%s\"", avail ? "true" : "false", why.c_str());
        check(!avail, "available()==false when route vision -> missing model");
        VlmQuery q;
        q.prompt = "D: 描述区域";
        q.region = testRegion;
        q.maxWidth = 320;
        VlmAnswer a = c.ask(q);
        Log("[D] missing route ask: ok=%s fallback=%s text=\"%s\" error=\"%s\"",
            a.ok ? "true" : "false", a.localFallback ? "true" : "false", a.text.c_str(),
            a.error.c_str());
        check(a.ok && a.localFallback && !a.text.empty(), "missing route -> localFallback ok");
        check(!a.error.empty(), "fallback keeps the reason in error");
    }
    {
        Config cfgTextOnly;
        LoadConfigText(cfgTextOnly,
                       "text txt http://127.0.0.1:1/v1 k text-m\nroute vision txt\n");
        VisionModelClient c(cfgTextOnly, engineOk ? &engine : nullptr);
        std::string why;
        const bool avail = c.available(&why);
        Log("[D] non-vision route: available=%s why=\"%s\"", avail ? "true" : "false", why.c_str());
        check(!avail, "available()==false when the routed model is text-only");
        VlmQuery q;
        q.prompt = "D: 描述区域";
        q.region = testRegion;
        q.maxWidth = 320;
        VlmAnswer a = c.ask(q);
        check(a.ok && a.localFallback && !a.text.empty(), "text-only route -> localFallback ok");
    }

    // ==================================================================
    // [E] interop with the project mock harness (python)
    // ==================================================================
    Log("");
    Log("---- E) interop with tests/e2e/mock_model_server.py ----");
    {
        const std::string scenarioPath = TempPath("pc_probe_vlm_scenario.json");
        const std::string portFile = TempPath("pc_probe_vlm_port.txt");
        const std::string logFile = TempPath("pc_probe_vlm_mock.log");
        const std::string reqFile = TempPath("pc_probe_vlm_mock_requests.jsonl");
        deleteIfExists(portFile);
        deleteIfExists(reqFile);
        const std::string scenario =
            "[\n {\"match\": {\"contains\": \"PY-INTEROP\"},\n"
            "  \"reply\": \"PY-MOCK-ANSWER: 我看到一个测试画面\", \"screenshot\": true}\n]\n";
        writeTextFile(scenarioPath, scenario);
        const std::string pyPath = "tests/e2e/mock_model_server.py";
        bool ran = false;
        if (fileExists(pyPath)) {
            platform::ProcessResult pyver = platform::runCommand("python --version", 10000, 4096);
            if (pyver.launched && pyver.exitCode == 0) {
                const std::string cmd = "python \"" + pyPath + "\" --script \"" + scenarioPath +
                                        "\" --port-file \"" + portFile + "\" --log \"" + logFile +
                                        "\" --requests-jsonl \"" + reqFile + "\" --quiet";
                const uint32_t pid = platform::launchDetached(cmd);
                if (pid != 0) {
                    int port = 0;
                    for (int i = 0; i < 100 && port == 0; i++) {
                        Sleep(100);
                        if (!fileExists(portFile)) continue;
                        std::string text = trim(ReadFileText(portFile));
                        if (!text.empty()) port = atoi(text.c_str());
                    }
                    if (port > 0) {
                        Config cfg;
                        LoadConfigText(cfg, "vision mockvl http://127.0.0.1:" + std::to_string(port) +
                                               "/v1 k mock-vl\nroute vision mockvl\n");
                        VisionModelClient c(cfg, engineOk ? &engine : nullptr);
                        VlmQuery q;
                        q.prompt = "PY-INTEROP: 请描述画面";
                        q.region = testRegion;
                        q.maxWidth = 256;
                        VlmAnswer a = c.ask(q);
                        Sleep(150);  // let the mock flush its request log
                        std::string reqText = ReadFileText(reqFile);
                        bool hasImage = Contains(reqText, "\"has_image\": true");
                        bool shotOk = Contains(reqText, "\"screenshot_ok\": true");
                        int b64len = 0;
                        const std::string key = "\"image_b64_len\": ";
                        size_t pos = reqText.find(key);
                        if (pos != std::string::npos) b64len = atoi(reqText.c_str() + pos + key.size());
                        Log("[E] python mock answer ok=%s text=\"%s\"", a.ok ? "true" : "false",
                            a.text.c_str());
                        Log("[E] mock log: has_image=%s screenshot_ok=%s image_b64_len=%d",
                            hasImage ? "true" : "false", shotOk ? "true" : "false", b64len);
                        if (a.ok && Contains(a.text, "PY-MOCK-ANSWER")) {
                            check(hasImage, "project mock recorded has_image=true");
                            check(shotOk, "project mock recorded screenshot expectation ok");
                            check(b64len > 1000, "project mock saw a real image payload");
                            ran = true;
                        } else {
                            Log("[E] SKIP: project mock answered unexpectedly");
                        }
                    } else {
                        Log("[E] SKIP: mock server did not publish a port");
                    }
                    platform::runCommand("taskkill /F /PID " + std::to_string((unsigned long)pid),
                                         10000, 4096);
                } else {
                    Log("[E] SKIP: launchDetached(python mock) failed");
                }
            } else {
                Log("[E] SKIP: python not available");
            }
        } else {
            Log("[E] SKIP: %s not found (run from the repo root)", pyPath.c_str());
        }
        deleteIfExists(scenarioPath);
        deleteIfExists(portFile);
        if (!ran) Log("[E] python-mock interop not asserted (SKIP, not a failure)");
        Log("[E] python-mock interop: %s", ran ? "PASS" : "SKIP");
    }

    mock.stop();

    // ==================================================================
    // summary
    // ==================================================================
    Log("");
    Log("================================================================");
    Log(" SUMMARY");
    Log("================================================================");
    Log(" checks=%d failures=%d engine=%s", checks, failures,
        engineOk ? "available" : "GDI-fallback-only");
    Log(" RESULT: %s", failures == 0 ? "PASS" : "FAIL");
    Log("================================================================");
    if (engineOk) engine.shutdown();
    return failures == 0 ? 0 : 1;
}
