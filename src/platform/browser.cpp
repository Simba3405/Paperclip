// paperclip/src/platform/browser.cpp
// Controlled browser automation over CDP (loopback WebSocket), implemented with
// WinSock so there is no Node/Playwright dependency. See docs/BROWSER.md.
#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "json.hpp"
#include "paperclip/core/util.h"
#include "paperclip/platform/browser.h"

using nlohmann::json;
using namespace std::chrono;

namespace pc {
namespace browser {
namespace {

// ---------------------------------------------------------------- utilities
bool wsaInit() {
    static bool ok = []() {
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    return ok;
}

int64_t nowMs() {
    return (int64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

std::string trimStr(const std::string& s) { return trim(s); }

std::string quoteArg(const std::string& arg) {
    if (!arg.empty() && arg.find_first_of(" \t\"") == std::string::npos) return arg;
    std::string out = "\"";
    size_t backslashes = 0;
    for (char c : arg) {
        if (c == '\\') {
            backslashes++;
            continue;
        }
        if (c == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
            backslashes = 0;
            continue;
        }
        out.append(backslashes, '\\');
        backslashes = 0;
        out.push_back(c);
    }
    out.append(backslashes * 2, '\\');
    out.push_back('"');
    return out;
}

std::string base64(const std::string& in) {
    static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    int val = 0, valb = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            out.push_back(tbl[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) out.push_back(tbl[((val << 8) >> (valb + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}

std::string randomNonce(size_t n) {
    static bool seeded = false;
    if (!seeded) {
        srand((unsigned)GetTickCount64());
        seeded = true;
    }
    std::string s;
    for (size_t i = 0; i < n; i++) s.push_back((char)(rand() & 0xFF));
    return s;
}

std::string tempBaseDir() {
    char buf[MAX_PATH * 2] = {0};
    DWORD n = GetTempPathA((DWORD)sizeof(buf), buf);
    std::string dir = (n > 0 && n < sizeof(buf)) ? std::string(buf) : std::string(".");
    if (!dir.empty() && dir.back() != '\\') dir += '\\';
    return dir;
}

void removeTree(const std::string& path) {
    if (path.empty()) return;
    const std::wstring wide = utf8ToWide(path);
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((wide + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L"..") continue;
            const std::wstring child = wide + L"\\" + name;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                removeTree(wideToUtf8(child));
            } else {
                SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(child.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(wide.c_str());
}

int freeLoopbackPort() {
    if (!wsaInit()) return 0;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    int port = 0;
    if (bind(s, (sockaddr*)&addr, sizeof(addr)) == 0) {
        sockaddr_in bound{};
        int len = sizeof(bound);
        if (getsockname(s, (sockaddr*)&bound, &len) == 0) port = ntohs(bound.sin_port);
    }
    closesocket(s);
    return port;
}

SOCKET connectLoopback(int port, int timeoutMs) {
    if (!wsaInit()) return INVALID_SOCKET;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;
    DWORD tmo = (DWORD)timeoutMs;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tmo, sizeof(tmo));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tmo, sizeof(tmo));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((u_short)port);
    if (connect(s, (sockaddr*)&addr, sizeof(addr)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

bool sendAll(SOCKET s, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        int n = send(s, data.data() + sent, (int)(data.size() - sent), 0);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

// Minimal HTTP/1.1 GET for Chrome's /json/* endpoints (loopback only).
bool httpGet(int port, const std::string& path, std::string& body, std::string& err, int timeoutMs) {
    SOCKET s = connectLoopback(port, timeoutMs);
    if (s == INVALID_SOCKET) {
        err = "connect 127.0.0.1:" + std::to_string(port) + " failed";
        return false;
    }
    const std::string req = "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                            "\r\nConnection: close\r\nAccept: application/json\r\n\r\n";
    if (!sendAll(s, req)) {
        closesocket(s);
        err = "send HTTP request failed";
        return false;
    }
    std::string raw;
    const int64_t deadline = nowMs() + timeoutMs;
    char buf[8192];
    while (nowMs() < deadline) {
        int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, (size_t)n);
        if (raw.size() > (1u << 20)) break;
    }
    closesocket(s);
    const size_t headEnd = raw.find("\r\n\r\n");
    if (headEnd == std::string::npos) {
        err = "invalid HTTP response";
        return false;
    }
    const std::string head = raw.substr(0, headEnd);
    body = raw.substr(headEnd + 4);
    const size_t sp = head.find(' ');
    if (sp == std::string::npos || head.find(" 200", sp) == std::string::npos) {
        err = "HTTP status not 200";
        return false;
    }
    if (lower(head).find("transfer-encoding: chunked") != std::string::npos) {
        // De-chunk.
        std::string out;
        size_t pos = 0;
        while (pos < body.size()) {
            const size_t eol = body.find("\r\n", pos);
            if (eol == std::string::npos) break;
            long long len = strtoll(body.substr(pos, eol - pos).c_str(), nullptr, 16);
            if (len <= 0) break;
            const size_t start = eol + 2;
            if (start + (size_t)len > body.size()) break;
            out.append(body, start, (size_t)len);
            pos = start + (size_t)len + 2;
        }
        body = out;
    }
    return true;
}

// ---------------------------------------------------------------- websocket
struct WsClient {
    SOCKET sock = INVALID_SOCKET;
    std::string inbox;
    int timeoutMs = 15000;

    bool connected() const { return sock != INVALID_SOCKET; }

    void close() {
        if (sock != INVALID_SOCKET) {
            closesocket(sock);
            sock = INVALID_SOCKET;
        }
    }

    bool ensureBytes(std::string& err, size_t need, int64_t deadline) {
        char buf[16384];
        while (inbox.size() < need) {
            const int64_t left = deadline - nowMs();
            if (left <= 0) {
                err = "websocket read timeout";
                return false;
            }
            fd_set set;
            FD_ZERO(&set);
            FD_SET(sock, &set);
            timeval tv{};
            tv.tv_sec = (long)(left / 1000);
            tv.tv_usec = (long)((left % 1000) * 1000);
            const int rc = select(0, &set, nullptr, nullptr, &tv);
            if (rc <= 0) {
                err = "websocket read timeout";
                return false;
            }
            int n = recv(sock, buf, sizeof(buf), 0);
            if (n <= 0) {
                err = "websocket closed by peer";
                return false;
            }
            inbox.append(buf, (size_t)n);
        }
        return true;
    }

    bool connectTo(int port, const std::string& wsPath, std::string& err) {
        sock = connectLoopback(port, timeoutMs);
        if (sock == INVALID_SOCKET) {
            err = "websocket connect failed";
            return false;
        }
        const std::string key = base64(randomNonce(16));
        const std::string req = "GET " + wsPath + " HTTP/1.1\r\nHost: 127.0.0.1:" +
                                std::to_string(port) +
                                "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " +
                                key + "\r\nSec-WebSocket-Version: 13\r\n\r\n";
        if (!sendAll(sock, req)) {
            err = "websocket handshake send failed";
            return false;
        }
        // Read handshake response headers.
        size_t headEnd = std::string::npos;
        const int64_t deadline = nowMs() + timeoutMs;
        char buf[4096];
        while (nowMs() < deadline) {
            int n = recv(sock, buf, sizeof(buf), 0);
            if (n <= 0) {
                err = "websocket handshake closed";
                return false;
            }
            inbox.append(buf, (size_t)n);
            headEnd = inbox.find("\r\n\r\n");
            if (headEnd != std::string::npos) break;
        }
        if (headEnd == std::string::npos) {
            err = "websocket handshake timeout";
            return false;
        }
        const std::string head = inbox.substr(0, headEnd);
        inbox.erase(0, headEnd + 4);
        if (head.find(" 101") == std::string::npos) {
            err = "websocket upgrade rejected (HTTP " + head.substr(0, 24) + ")";
            return false;
        }
        return true;
    }

    bool sendText(const std::string& text, std::string& err) {
        std::string frame;
        frame.push_back((char)0x81);  // FIN + text
        const size_t len = text.size();
        std::string maskKey = randomNonce(4);
        if (len < 126) {
            frame.push_back((char)(0x80 | len));
        } else if (len < 65536) {
            frame.push_back((char)(0x80 | 126));
            frame.push_back((char)((len >> 8) & 0xFF));
            frame.push_back((char)(len & 0xFF));
        } else {
            frame.push_back((char)(0x80 | 127));
            for (int i = 7; i >= 0; i--) frame.push_back((char)((len >> (i * 8)) & 0xFF));
        }
        frame += maskKey;
        for (size_t i = 0; i < len; i++) frame.push_back((char)(text[i] ^ maskKey[i % 4]));
        if (!sendAll(sock, frame)) {
            err = "websocket send failed";
            return false;
        }
        return true;
    }

    // Receive one complete (text) message; handles ping/continuation frames.
    bool recvText(std::string& out, std::string& err, int msgTimeoutMs) {
        const int64_t deadline = nowMs() + (msgTimeoutMs > 0 ? msgTimeoutMs : timeoutMs);
        std::string message;
        bool first = true;
        for (;;) {
            if (!ensureBytes(err, 2, deadline)) return false;
            const unsigned char b0 = (unsigned char)inbox[0];
            const unsigned char b1 = (unsigned char)inbox[1];
            const bool fin = (b0 & 0x80) != 0;
            const int opcode = b0 & 0x0F;
            const bool masked = (b1 & 0x80) != 0;
            size_t pos = 2;
            uint64_t payloadLen = b1 & 0x7F;
            if (payloadLen == 126) {
                if (!ensureBytes(err, 4, deadline)) return false;
                payloadLen = ((uint64_t)(unsigned char)inbox[2] << 8) | (unsigned char)inbox[3];
                pos = 4;
            } else if (payloadLen == 127) {
                if (!ensureBytes(err, 10, deadline)) return false;
                payloadLen = 0;
                for (int i = 0; i < 8; i++) payloadLen = (payloadLen << 8) | (unsigned char)inbox[2 + i];
                pos = 10;
            }
            std::string maskBytes;
            if (masked) {
                if (!ensureBytes(err, pos + 4, deadline)) return false;
                maskBytes = inbox.substr(pos, 4);
                pos += 4;
            }
            if (!ensureBytes(err, pos + (size_t)payloadLen, deadline)) return false;
            std::string payload = inbox.substr(pos, (size_t)payloadLen);
            inbox.erase(0, pos + (size_t)payloadLen);
            if (masked) {
                for (size_t i = 0; i < payload.size(); i++) payload[i] ^= maskBytes[i % 4];
            }
            if (opcode == 0x9) {  // ping -> pong
                std::string frame;
                frame.push_back((char)0x8A);
                frame.push_back((char)(0x80 | (payload.size() & 0x7F)));
                std::string key = randomNonce(4);
                frame += key;
                for (size_t i = 0; i < payload.size(); i++) frame.push_back((char)(payload[i] ^ key[i % 4]));
                sendAll(sock, frame);
                continue;
            }
            if (opcode == 0x8) {
                err = "websocket closed by peer";
                return false;
            }
            if (opcode == 0x1 || opcode == 0x2) {
                message = payload;
                first = false;
                if (fin) {
                    out = message;
                    return true;
                }
                continue;
            }
            if (opcode == 0x0) {  // continuation
                message += payload;
                if (fin) {
                    out = message;
                    return true;
                }
                continue;
            }
            // Unknown opcode: ignore payload.
            if (first) continue;
        }
    }
};

// ---------------------------------------------------------------- browser impl
std::string jsonStr(const json& j, const char* key, const std::string& fallback = "") {
    if (!j.is_object() || !j.contains(key) || !j[key].is_string()) return fallback;
    return j[key].get<std::string>();
}

}  // namespace

// ---------------------------------------------------------------- static helpers
std::string Browser::findInstalledBrowser() {
    const char* env = getenv("PC_BROWSER_PATH");
    std::vector<std::string> candidates;
    if (env && *env) candidates.push_back(env);
    const char* pf86 = getenv("ProgramFiles(x86)");
    const char* pf = getenv("ProgramFiles");
    const char* local = getenv("LOCALAPPDATA");
    if (pf86) {
        candidates.push_back(std::string(pf86) + "\\Microsoft\\Edge\\Application\\msedge.exe");
        candidates.push_back(std::string(pf86) + "\\Google\\Chrome\\Application\\chrome.exe");
    }
    if (pf) {
        candidates.push_back(std::string(pf) + "\\Microsoft\\Edge\\Application\\msedge.exe");
        candidates.push_back(std::string(pf) + "\\Google\\Chrome\\Application\\chrome.exe");
    }
    if (local) {
        candidates.push_back(std::string(local) + "\\Microsoft\\Edge\\Application\\msedge.exe");
        candidates.push_back(std::string(local) + "\\Google\\Chrome\\Application\\chrome.exe");
    }
    for (const auto& c : candidates) {
        if (!c.empty() && fileExists(c)) return c;
    }
    return "";
}

std::string Browser::urlEncode(const std::string& text) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : text) {
        const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                          c == '-' || c == '_' || c == '.' || c == '~';
        if (safe) {
            out.push_back((char)c);
        } else {
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0xF]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}

bool Browser::engineSupported(const std::string& engine) {
    const std::string e = lower(engine);
    return e == "duckduckgo" || e == "ddg" || e == "bing" || e == "google";
}

std::vector<std::string> Browser::supportedEngines() {
    return {"duckduckgo", "bing", "google"};
}

std::string Browser::searchUrl(const std::string& engine, const std::string& query) {
    const std::string e = lower(engine);
    if (e == "bing") return "https://www.bing.com/search?q=" + urlEncode(query);
    if (e == "google") return "https://www.google.com/search?q=" + urlEncode(query);
    return "https://duckduckgo.com/html/?q=" + urlEncode(query);
}

// ---------------------------------------------------------------- public API
struct Browser::Impl {
    BrowserOptions options;
    std::string executable;
    std::string profileDir;
    std::string endpoint;
    std::string pageWsUrl;
    int port = 0;
    HANDLE process = nullptr;
    DWORD pid = 0;
    bool started = false;
    std::string lastError;
    WsClient ws;
    int nextId = 1;
    bool pageEnabled = false;

    std::string actionTimeout() const { return std::to_string(options.actionTimeoutMs); }

    bool isAlive() const {
        if (!process) return false;
        DWORD code = 0;
        return GetExitCodeProcess(process, &code) && code == STILL_ACTIVE;
    }

    std::string wsPath() const {
        // "ws://127.0.0.1:PORT/devtools/page/ID" -> "/devtools/page/ID"
        const size_t scheme = pageWsUrl.find("://");
        if (scheme == std::string::npos) return "";
        const size_t slash = pageWsUrl.find('/', scheme + 3);
        return slash == std::string::npos ? "" : pageWsUrl.substr(slash);
    }

    bool cdp(const std::string& method, const std::string& paramsJson, std::string& resultJson,
             std::string& err) {
        if (!ws.connected()) {
            err = "browser not connected";
            return false;
        }
        const int id = nextId++;
        json msg = {{"id", id}, {"method", method}};
        if (!paramsJson.empty()) {
            json params = json::parse(paramsJson, nullptr, false);
            if (!params.is_discarded()) msg["params"] = std::move(params);
        }
        if (!ws.sendText(msg.dump(), err)) return false;
        const int64_t deadline = nowMs() + options.actionTimeoutMs;
        while (nowMs() < deadline) {
            std::string raw;
            const int64_t left = deadline - nowMs();
            if (!ws.recvText(raw, err, (int)std::max<int64_t>(200, left))) return false;
            json reply = json::parse(raw, nullptr, false);
            if (reply.is_discarded() || !reply.is_object()) continue;
            if (!reply.contains("id") || !reply["id"].is_number_integer()) continue;
            if (reply["id"].get<int>() != id) continue;  // event / other response
            if (reply.contains("error") && !reply["error"].is_null()) {
                const json& e = reply["error"];
                if (e.is_object() && e.contains("message") && e["message"].is_string()) err = e["message"].get<std::string>(); else err = e.is_object() ? "CDP error" : e.dump();
                return false;
            }
            if (reply.contains("result")) {
                resultJson = reply["result"].dump();
                return true;
            }
            err = "CDP response without result";
            return false;
        }
        err = "CDP timeout: " + method;
        return false;
    }

    bool eval(const std::string& expression, std::string& jsonOut, std::string& err) {
        json params = {{"expression", expression}, {"returnByValue", true}, {"awaitPromise", true}};
        std::string resultJson;
        if (!cdp("Runtime.evaluate", params.dump(), resultJson, err)) return false;
        json result = json::parse(resultJson, nullptr, false);
        if (result.is_discarded() || !result.is_object()) {
            err = "Runtime.evaluate returned invalid JSON";
            return false;
        }
        if (result.contains("exceptionDetails")) {
            json details = result["exceptionDetails"];
            std::string msg = (details.contains("text") && details["text"].is_string()) ? details["text"].get<std::string>() : std::string("unknown");
            if (details.contains("exception") && details["exception"].is_object()) {
                if (details["exception"].contains("description") && details["exception"]["description"].is_string())
                    msg += " " + details["exception"]["description"].get<std::string>();
            }
            err = "JS exception: " + msg;
            return false;
        }
        json value;
        if (result.contains("result")) value = result["result"];
        if (value.is_object() && value.contains("value")) {
            if (value["value"].is_string()) {
                jsonOut = value["value"].get<std::string>();
            } else {
                jsonOut = value["value"].dump();
            }
        } else if (value.is_object() && value.contains("description") &&
                   value["description"].is_string()) {
            jsonOut = value["description"].get<std::string>();
        } else {
            jsonOut = "";
        }
        return true;
    }

    bool waitForLoad(std::string& err) {
        const int64_t deadline = nowMs() + options.loadTimeoutMs;
        std::string state;
        while (nowMs() < deadline) {
            if (!eval("document.readyState", state, err)) return false;
            if (state == "complete" || state == "interactive") {
                Sleep(150);  // let late DOM/JS settle
                return true;
            }
            Sleep(100);
        }
        err = "page load timeout (document.readyState=" + state + ")";
        return false;
    }

    bool navigate(const std::string& url, std::string& err) {
        json params = {{"url", url}};
        std::string ignored;
        if (!cdp("Page.navigate", params.dump(), ignored, err)) return false;
        if (url.rfind("about:", 0) == 0) {
            Sleep(100);
            return true;
        }
        return waitForLoad(err);
    }
};

Browser::Browser(BrowserOptions options) : impl_(new Impl()) { impl_->options = std::move(options); }

Browser::~Browser() { close(); }

bool Browser::start(std::string* error) {
    if (impl_->started) return true;
    std::string err;
    impl_->executable = impl_->options.executable.empty() ? findInstalledBrowser()
                                                         : impl_->options.executable;
    if (impl_->executable.empty()) {
        err = "未找到已安装的 Edge/Chrome（安装其一，或设置环境变量 PC_BROWSER_PATH）";
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    if (impl_->options.userDataDir.empty()) {
        impl_->profileDir = tempBaseDir() + "paperclip_browser_" + std::to_string(GetCurrentProcessId()) +
                            "_" + std::to_string(GetTickCount64() % 100000);
    } else {
        impl_->profileDir = impl_->options.userDataDir;
    }
    if (!ensureDir(impl_->profileDir)) {
        err = "无法创建浏览器临时 profile 目录: " + impl_->profileDir;
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    impl_->port = freeLoopbackPort();
    if (impl_->port <= 0) {
        err = "无法分配 CDP 端口";
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    std::string cmd = quoteArg(impl_->executable);
    cmd += " --headless=new --disable-gpu --no-first-run --no-default-browser-check"
           " --disable-extensions --disable-sync --disable-background-networking"
           " --disable-component-update --disable-default-apps --mute-audio";
    cmd += " --remote-debugging-port=" + std::to_string(impl_->port);
    cmd += " --user-data-dir=" + quoteArg(impl_->profileDir);
    cmd += " --window-size=" + std::to_string(impl_->options.width) + "," +
           std::to_string(impl_->options.height);
    for (const auto& a : impl_->options.extraArgs) cmd += " " + quoteArg(a);
    cmd += " about:blank";
    std::wstring wcmd = utf8ToWide(cmd);
    std::vector<wchar_t> buf(wcmd.begin(), wcmd.end());
    buf.push_back(0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                        nullptr, &si, &pi)) {
        err = "启动浏览器失败（CreateProcessW error " + std::to_string((int)GetLastError()) + "）";
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    impl_->process = pi.hProcess;
    impl_->pid = pi.dwProcessId;
    CloseHandle(pi.hThread);

    // Wait for the DevTools HTTP endpoint.
    const int64_t deadline = nowMs() + impl_->options.startTimeoutMs;
    bool up = false;
    while (nowMs() < deadline) {
        std::string body;
        if (httpGet(impl_->port, "/json/version", body, err, 1200)) {
            up = true;
            break;
        }
        if (!impl_->isAlive()) {
            err = "浏览器进程提前退出（headless 启动失败）";
            break;
        }
        Sleep(200);
    }
    if (!up) {
        impl_->lastError = err.empty() ? "CDP 端口未就绪" : err;
        close();
        if (error) *error = impl_->lastError;
        return false;
    }
    impl_->endpoint = "http://127.0.0.1:" + std::to_string(impl_->port);
    // Find a page target (skip extension background pages).
    std::string listBody;
    if (!httpGet(impl_->port, "/json/list", listBody, err, 3000)) {
        impl_->lastError = err;
        close();
        if (error) *error = impl_->lastError;
        return false;
    }
    json targets = json::parse(listBody, nullptr, false);
    if (targets.is_discarded() || !targets.is_array()) {
        impl_->lastError = "无法解析 CDP /json/list";
        close();
        if (error) *error = impl_->lastError;
        return false;
    }
    std::string fallbackWs;
    for (const auto& t : targets) {
        if (jsonStr(t, "type") != "page") continue;
        const std::string wsUrl = jsonStr(t, "webSocketDebuggerUrl");
        if (wsUrl.empty()) continue;
        const std::string url = jsonStr(t, "url");
        if (fallbackWs.empty()) fallbackWs = wsUrl;
        if (url == "about:blank" || url.rfind("data:", 0) == 0) {
            impl_->pageWsUrl = wsUrl;
            break;
        }
    }
    if (impl_->pageWsUrl.empty()) impl_->pageWsUrl = fallbackWs;
    if (impl_->pageWsUrl.empty()) {
        impl_->lastError = "未找到可用的页面 target";
        close();
        if (error) *error = impl_->lastError;
        return false;
    }
    impl_->ws.timeoutMs = impl_->options.actionTimeoutMs;
    if (!impl_->ws.connectTo(impl_->port, impl_->wsPath(), err)) {
        impl_->lastError = err;
        close();
        if (error) *error = impl_->lastError;
        return false;
    }
    // Enable domains (best effort; errors are non-fatal).
    std::string ignored;
    impl_->cdp("Page.enable", "{}", ignored, err);
    impl_->cdp("Runtime.enable", "{}", ignored, err);
    impl_->pageEnabled = true;
    impl_->started = true;
    return true;
}

void Browser::close() {
    if (!impl_) return;
    if (impl_->ws.connected()) {
        std::string ignored;
        impl_->cdp("Browser.close", "{}", ignored, ignored);
        impl_->ws.close();
    }
    if (impl_->process) {
        DWORD code = 0;
        if (GetExitCodeProcess(impl_->process, &code) && code == STILL_ACTIVE) {
            // Kill the whole process tree (browser has helper processes).
            std::string cmd = "taskkill /F /T /PID " + std::to_string(impl_->pid);
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};
            std::wstring wcmd = utf8ToWide(cmd);
            std::vector<wchar_t> buf(wcmd.begin(), wcmd.end());
            buf.push_back(0);
            if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                               nullptr, &si, &pi)) {
                WaitForSingleObject(pi.hProcess, 3000);
                CloseHandle(pi.hThread);
                CloseHandle(pi.hProcess);
            } else {
                TerminateProcess(impl_->process, 1);
            }
        }
        CloseHandle(impl_->process);
        impl_->process = nullptr;
    }
    impl_->started = false;
    impl_->pid = 0;
    impl_->pageEnabled = false;
    if (!impl_->options.keepProfile && !impl_->profileDir.empty() &&
        impl_->profileDir.rfind(tempBaseDir(), 0) == 0) {
        removeTree(impl_->profileDir);
    }
    impl_->profileDir.clear();
}

bool Browser::running() const { return impl_ && impl_->started && impl_->isAlive() && impl_->ws.connected(); }
int Browser::pid() const { return impl_ ? (int)impl_->pid : 0; }
const std::string& Browser::lastError() const { return impl_->lastError; }

bool Browser::open(const std::string& url, std::string* error) {
    std::string err;
    if (!impl_->started && !start(&err)) {
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    if (!impl_->navigate(url, err)) {
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    return true;
}

PageSnapshot Browser::snapshot(int maxTextChars, int maxLinks, int maxHtmlChars, std::string* error) {
    PageSnapshot snap;
    std::string err;
    if (!impl_->started && !start(&err)) {
        snap.error = err;
        if (error) *error = err;
        return snap;
    }
    if (maxTextChars < 0) maxTextChars = 0;
    if (maxLinks < 0) maxLinks = 0;
    if (maxHtmlChars < 0) maxHtmlChars = 0;
    const std::string js =
        "(()=>{try{const txt=((document.body?document.body.innerText:'')||'').slice(0," +
        std::to_string(maxTextChars) + ");"
        "const html=((document.documentElement?document.documentElement.outerHTML:'')||'').slice(0," +
        std::to_string(maxHtmlChars) + ");"
        "const ls=Array.from(document.querySelectorAll('a[href]')).slice(0," +
        std::to_string(maxLinks) +
        ").map(a=>[(a.innerText||a.title||'').trim().slice(0,160),a.href]);"
        "const cs=[];for(const e of document.querySelectorAll('input,textarea,button,[contenteditable=true]')){"
        "if(cs.length>=24)break;"
        "if(!e.getClientRects().length||getComputedStyle(e).visibility!=='visible')continue;"
        "const kind=e.localName;const s=e.id?'#'+CSS.escape(e.id):"
        "(e.name?kind+'[name='+CSS.escape(e.name)+']':'');"
        "if(!s||s.length>160||document.querySelectorAll(s).length!==1)continue;"
        "const label=(e.getAttribute('aria-label')||Array.from(e.labels||[],l=>l.innerText).join(' ')"
        "||e.innerText||e.getAttribute('placeholder')||'').trim().slice(0,100);"
        "cs.push({kind,label,selector:s,disabled:e.matches(':disabled,[aria-disabled=true],[readonly]')});}"
        "return JSON.stringify({t:(document.title||''),u:location.href,txt:txt,html:html,ls:ls,cs:cs});"
        "}catch(e){return JSON.stringify({err:String(e&&e.message||e)});}})()";
    std::string out;
    if (!impl_->eval(js, out, err)) {
        snap.error = err;
        if (error) *error = err;
        return snap;
    }
    json parsed = json::parse(out, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        snap.error = "快照 JSON 解析失败";
        if (error) *error = snap.error;
        return snap;
    }
    if (parsed.contains("err")) {
        snap.error = jsonStr(parsed, "err");
        if (error) *error = snap.error;
        return snap;
    }
    snap.ok = true;
    snap.url = jsonStr(parsed, "u");
    snap.title = jsonStr(parsed, "t");
    snap.text = jsonStr(parsed, "txt");
    snap.html = jsonStr(parsed, "html");
    if (parsed.contains("cs") && parsed["cs"].is_array()) {
        for (const auto& control : parsed["cs"]) {
            if (!control.is_object()) continue;
            snap.controls.push_back({jsonStr(control, "kind"), jsonStr(control, "label"),
                                     jsonStr(control, "selector"), control.value("disabled", false)});
        }
    }
    if (parsed.contains("ls") && parsed["ls"].is_array()) {
        for (const auto& item : parsed["ls"]) {
            if (!item.is_array() || item.size() < 2) continue;
            snap.links.push_back({item[0].is_string() ? item[0].get<std::string>() : "",
                                  item[1].is_string() ? item[1].get<std::string>() : ""});
        }
    }
    return snap;
}

bool Browser::click(const std::string& cssSelector, std::string* error) {
    std::string err;
    if (!impl_->started && !start(&err)) {
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    const std::string js = "(()=>{const el=document.querySelector(" + json(cssSelector).dump() +
                           ");if(!el)return 'NOTFOUND';el.scrollIntoView({block:'center',inline:'center'});"
                           "el.click();return 'OK';})()";
    std::string out;
    if (!impl_->eval(js, out, err)) {
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    if (out == "NOTFOUND") {
        err = "未找到元素: " + cssSelector;
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    Sleep(120);
    return true;
}

bool Browser::type(const std::string& cssSelector, const std::string& text, bool submit,
                   std::string* error) {
    std::string err;
    if (!impl_->started && !start(&err)) {
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    const std::string js =
        "(()=>{const el=document.querySelector(" + json(cssSelector).dump() +
        ");if(!el)return 'NOTFOUND';el.focus();"
        "const v=" + json(text).dump() +
        ";if(el.tagName==='INPUT'||el.tagName==='TEXTAREA'||el.isContentEditable){"
        "const proto=(el.tagName==='INPUT')?HTMLInputElement.prototype:"
        "(el.tagName==='TEXTAREA'?HTMLTextAreaElement.prototype:null);"
        "const desc=proto?Object.getOwnPropertyDescriptor(proto,'value'):null;"
        "if(desc&&desc.set){desc.set.call(el,v);}else if(el.isContentEditable){el.textContent=v;}"
        "else{el.value=v;}"
        "el.dispatchEvent(new Event('input',{bubbles:true}));"
        "el.dispatchEvent(new Event('change',{bubbles:true}));}"
        "if(" + std::string(submit ? "true" : "false") +
        "){if(el.form){if(el.form.requestSubmit){el.form.requestSubmit();}else{el.form.submit();}}"
        "else{el.dispatchEvent(new KeyboardEvent('keydown',{key:'Enter',bubbles:true}));}}"
        "return 'OK';})()";
    std::string out;
    if (!impl_->eval(js, out, err)) {
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    if (out == "NOTFOUND") {
        err = "未找到输入元素: " + cssSelector;
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    if (submit) Sleep(600);
    else Sleep(80);
    return true;
}

std::vector<SearchResult> Browser::search(const std::string& query, const std::string& engine,
                                          int maxResults, std::string* error) {
    std::vector<SearchResult> results;
    std::string err;
    if (!engineSupported(engine)) {
        err = "不支持的搜索引擎: " + engine + "（可用: duckduckgo/bing/google）";
        impl_->lastError = err;
        if (error) *error = err;
        return results;
    }
    if (maxResults <= 0) maxResults = 8;
    if (!impl_->started && !start(&err)) {
        impl_->lastError = err;
        if (error) *error = err;
        return results;
    }
    const std::string e = lower(engine == "ddg" ? "duckduckgo" : engine);
    const std::string url = searchUrl(e, query);
    if (!impl_->navigate(url, err)) {
        // Some engines keep loading ads; still try to extract what is present.
    }
    std::string extract;
    if (e == "bing") {
        extract = R"JS((()=>{return JSON.stringify(Array.from(document.querySelectorAll('li.b_algo')).slice(0,N).map(li=>{const a=li.querySelector('h2 a');const s=li.querySelector('.b_caption p')||li.querySelector('p');return {title:(a?a.innerText:''),url:(a?a.href:''),snippet:(s?s.innerText:'')};}).filter(x=>x.url));})() /*end*/)JS";
    } else if (e == "google") {
        extract = R"JS((()=>{return JSON.stringify(Array.from(document.querySelectorAll('div.g, div.MjjYud')).slice(0,N).map(d=>{const a=d.querySelector('a[href^="http"]');const h=d.querySelector('h3');const s=d.querySelector('[data-sncf], .VwiC3b');return {title:(h?h.innerText:(a?a.innerText:'')),url:(a?a.href:''),snippet:(s?s.innerText:'')};}).filter(x=>x.url));})() /*end*/)JS";
    } else {
        extract = R"JS((()=>{return JSON.stringify(Array.from(document.querySelectorAll('.result, .result__body, article')).slice(0,N).map(r=>{const a=r.querySelector('.result__a, a[href]');const s=r.querySelector('.result__snippet, p');return {title:(a?a.innerText:''),url:(a?a.href:''),snippet:(s?s.innerText:'')};}).filter(x=>x.url&&/^https?:/.test(x.url)));})() /*end*/)JS";
    }
    const size_t npos = extract.find("N");
    if (npos != std::string::npos) {
        // Replace the single "N" placeholder used in `.slice(0,N)` with maxResults.
        std::string fixed = extract;
        const std::string needle = ".slice(0,N)";
        const size_t p = fixed.find(needle);
        if (p != std::string::npos) fixed.replace(p, needle.size(), ".slice(0," + std::to_string(maxResults) + ")");
        extract = fixed;
    }
    std::string out;
    if (!impl_->eval(extract, out, err)) {
        err = "搜索结果提取失败（页面可能被反爬/需要验证码，未做绕过）: " + err;
        impl_->lastError = err;
        if (error) *error = err;
        return results;
    }
    json arr = json::parse(out, nullptr, false);
    if (arr.is_discarded() || !arr.is_array()) {
        err = "搜索结果解析失败";
        impl_->lastError = err;
        if (error) *error = err;
        return results;
    }
    int index = 0;
    for (const auto& item : arr) {
        if (index >= maxResults) break;
        if (!item.is_object()) continue;
        SearchResult r;
        r.title = trimStr(jsonStr(item, "title"));
        r.url = trimStr(jsonStr(item, "url"));
        r.snippet = trimStr(jsonStr(item, "snippet"));
        if (r.url.empty()) continue;
        index++;
        r.citation = "[" + std::to_string(index) + "] " + (r.title.empty() ? r.url : r.title) + " — " + r.url;
        results.push_back(std::move(r));
    }
    if (results.empty()) {
        err = "没有解析到搜索结果（引擎可能显示验证码/同意页；未做绕过，可换引擎或浏览器手动确认）";
        impl_->lastError = err;
        if (error) *error = err;
    }
    return results;
}

bool Browser::evaluate(const std::string& expression, std::string* jsonOut, std::string* error) {
    std::string err;
    if (!impl_->started && !start(&err)) {
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    std::string out;
    if (!impl_->eval(expression, out, err)) {
        impl_->lastError = err;
        if (error) *error = err;
        return false;
    }
    if (jsonOut) *jsonOut = out;
    return true;
}

}  // namespace browser
}  // namespace pc
