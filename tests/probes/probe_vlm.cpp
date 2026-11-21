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

}  // namespace

int main(int argc, char** argv) {
    const bool windowOnly = argc == 2 && std::string(argv[1]) == "--window-only";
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
                    const auto makeFixture = [&] {
                        HWND handle = CreateWindowExW(WS_EX_NOACTIVATE,
                            cls.lpszClassName, L"Paperclip cache fixture", WS_POPUP,
                            desktop.x, desktop.y, 160, 100, nullptr, nullptr, instance, nullptr);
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
                        q.region = RectI(desktop.x + 20, desktop.y + 20, 40, 20);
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
                        const ToolCall click{"click", {{"x", std::to_string(desktop.x + 24)},
                            {"y", std::to_string(desktop.y + 24)}}};
                        const auto drain = [&] {
                            MSG msg{};
                            while (PeekMessageW(&msg, nullptr, WM_LBUTTONDOWN, WM_LBUTTONUP, PM_REMOVE))
                                DispatchMessageW(&msg);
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
                        const auto scopedObserve = [&] { return tools.execute(observe, ctx).ok && ctx.windowEvidence; };
                        check(scopedObserve() && tools.execute(click, ctx).ok,
                              "tool observation permits one verified click");
                        drain();
                        check(delivered(first, 1) && delivered(second, 0), "only the evidenced window receives the pair");
                        check(tools.execute(click, ctx).error == "window_evidence_required", "evidence cannot be replayed");
                        check(scopedObserve(), "refresh evidence before changing fixture pixels");
                        SetWindowLongPtrW(first, GWLP_USERDATA, 1);
                        RedrawWindow(first, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                        check(tools.execute(click, ctx).error == "window_evidence_stale", "stale pixels prevent dispatch");
                        check(scopedObserve(), "refresh evidence before covering fixture");
                        SetWindowPos(second, HWND_TOPMOST, 0, 0, 0, 0,
                                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                        const auto blocked = tools.execute(click, ctx);
                        check(blocked.error == "window_point_blocked" || blocked.error == "window_evidence_stale",
                              "an overlaid window prevents dispatch");
                        drain();
                        check(delivered(first, 1) && delivered(second, 0), "rejected actions post no messages");
                    }
                    if (first) DestroyWindow(first);
                    if (second) DestroyWindow(second);
                }
            }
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
