// paperclip/src/agent/mcp.cpp
// MCP (Model Context Protocol) stdio client + manager.
//
// Design notes:
//  * Win32 CreateProcessW + anonymous pipes; no threads (PeekNamedPipe polling with
//    a deadline keeps timeouts deterministic and shutdown simple).
//  * JSON-RPC 2.0 messages are newline-delimited JSON over stdout; LSP-style
//    `Content-Length: N` framing is also parsed. stderr is drained into a tail
//    buffer for diagnostics.
//  * The manager wraps each discovered tool into mcp__<server>__<tool> handlers.
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "json.hpp"
#include "paperclip/agent/mcp.h"
#include "paperclip/agent/tools.h"
#include "paperclip/core/util.h"

using nlohmann::json;
using namespace std::chrono;

namespace pc {
namespace {

int64_t mcpNowMs() {
    return (int64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string toLowerAscii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

bool startsWithNoCase(const std::string& s, const char* prefix) {
    const size_t n = strlen(prefix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; i++)
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)prefix[i])) return false;
    return true;
}

// Quote one Windows command-line argument (MSVCRT rules).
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

std::string buildCommandLine(const std::string& exe, const std::vector<std::string>& args) {
    std::string line = quoteArg(exe);
    for (const auto& a : args) {
        line.push_back(' ');
        line += quoteArg(a);
    }
    return line;
}

// Inherit current process environment, then apply overrides; returns a sorted
// UTF-16 environment block (double-NUL terminated) or empty when no overrides.
std::vector<wchar_t> buildEnvBlock(const std::map<std::string, std::string>& extra) {
    std::vector<wchar_t> block;
    if (extra.empty()) return block;
    std::map<std::string, std::string> env;
    LPWCH current = GetEnvironmentStringsW();
    if (current) {
        for (const wchar_t* p = current; *p;) {
            const std::wstring entry(p);
            const size_t eq = entry.find(L'=');
            if (eq != std::wstring::npos && eq > 0) {
                env[wideToUtf8(entry.substr(0, eq))] = wideToUtf8(entry.substr(eq + 1));
            }
            p += entry.size() + 1;
        }
        FreeEnvironmentStringsW(current);
    }
    for (const auto& kv : extra) env[kv.first] = kv.second;
    std::map<std::string, std::string, std::less<std::string>> sorted(env.begin(), env.end());
    for (const auto& kv : sorted) {
        const std::wstring line = utf8ToWide(kv.first + "=" + kv.second);
        block.insert(block.end(), line.begin(), line.end());
        block.push_back(0);
    }
    block.push_back(0);
    return block;
}

// Extract "result" or "error" from a JSON-RPC response text.
bool rpcResult(const json& msg, std::string& resultJson, std::string& err) {
    if (msg.contains("error") && !msg["error"].is_null()) {
        const json& e = msg["error"];
        if (e.is_object()) {
            err = e.value("message", "");
            if (e.contains("data") && !e["data"].is_null()) err += " data=" + e["data"].dump();
        } else {
            err = e.dump();
        }
        if (err.empty()) err = "MCP error";
        return false;
    }
    if (msg.contains("result")) {
        resultJson = msg["result"].dump();
        return true;
    }
    err = "MCP response without result/error";
    return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// McpClient
// ---------------------------------------------------------------------------
struct McpClient::Impl {
    McpServerConfig cfg;
    HANDLE process = nullptr;
    HANDLE thread = nullptr;
    HANDLE stdinWrite = nullptr;
    HANDLE stdoutRead = nullptr;
    HANDLE stderrRead = nullptr;
    DWORD pid = 0;
    bool running = false;
    int nextId = 1;
    std::string outBuf;
    std::string errBuf;
    std::string protocolVersion;
    std::string serverName;
    std::string serverVersion;

    void closeHandles() {
        if (stdinWrite) CloseHandle(stdinWrite);
        if (stdoutRead) CloseHandle(stdoutRead);
        if (stderrRead) CloseHandle(stderrRead);
        if (thread) CloseHandle(thread);
        if (process) CloseHandle(process);
        stdinWrite = stdoutRead = stderrRead = thread = process = nullptr;
    }

    void readAvailable() {
        if (stdoutRead) {
            for (;;) {
                DWORD avail = 0;
                if (!PeekNamedPipe(stdoutRead, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) break;
                char buf[4096];
                DWORD got = 0;
                const DWORD want = avail > sizeof(buf) ? (DWORD)sizeof(buf) : avail;
                if (!ReadFile(stdoutRead, buf, want, &got, nullptr) || got == 0) break;
                outBuf.append(buf, got);
                if (outBuf.size() > (1u << 20)) outBuf.erase(0, outBuf.size() - (1u << 20));
            }
        }
        if (stderrRead) {
            for (;;) {
                DWORD avail = 0;
                if (!PeekNamedPipe(stderrRead, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) break;
                char buf[2048];
                DWORD got = 0;
                const DWORD want = avail > sizeof(buf) ? (DWORD)sizeof(buf) : avail;
                if (!ReadFile(stderrRead, buf, want, &got, nullptr) || got == 0) break;
                errBuf.append(buf, got);
                if (errBuf.size() > 8000) errBuf.erase(0, errBuf.size() - 8000);
            }
        }
    }

    // Pop one JSON-RPC message from outBuf; false = need more bytes.
    bool popMessage(json& msg) {
        for (;;) {
            if (outBuf.empty()) return false;
            // Skip stray CR/LF between messages.
            size_t lead = outBuf.find_first_not_of("\r\n");
            if (lead == std::string::npos) {
                outBuf.clear();
                return false;
            }
            if (lead > 0) outBuf.erase(0, lead);
            // LSP / Content-Length framing.
            if (startsWithNoCase(outBuf, "content-length:")) {
                const size_t hdrEnd = outBuf.find("\r\n\r\n");
                const size_t altEnd = outBuf.find("\n\n");
                size_t headerEnd = hdrEnd;
                size_t bodyStart = hdrEnd == std::string::npos ? std::string::npos : hdrEnd + 4;
                if (headerEnd == std::string::npos && altEnd != std::string::npos) {
                    headerEnd = altEnd;
                    bodyStart = altEnd + 2;
                }
                if (bodyStart == std::string::npos) return false;
                const std::string headers = outBuf.substr(0, headerEnd);
                int contentLength = -1;
                size_t pos = 0;
                while (pos < headers.size()) {
                    size_t eol = headers.find('\n', pos);
                    std::string line = headers.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (startsWithNoCase(line, "content-length:")) {
                        contentLength = atoi(line.c_str() + strlen("content-length:"));
                    }
                    if (eol == std::string::npos) break;
                    pos = eol + 1;
                }
                if (contentLength < 0) {
                    outBuf.erase(0, bodyStart);
                    continue;
                }
                if (outBuf.size() < bodyStart + (size_t)contentLength) return false;
                const std::string body = outBuf.substr(bodyStart, (size_t)contentLength);
                outBuf.erase(0, bodyStart + (size_t)contentLength);
                json parsed = json::parse(body, nullptr, false);
                if (parsed.is_discarded()) continue;
                msg = std::move(parsed);
                return true;
            }
            // Newline-delimited JSON (stdio default).
            const size_t nl = outBuf.find('\n');
            if (nl == std::string::npos) return false;
            std::string line = outBuf.substr(0, nl);
            outBuf.erase(0, nl + 1);
            line = trim(line);
            if (line.empty()) continue;
            json parsed = json::parse(line, nullptr, false);
            if (parsed.is_discarded()) continue;  // noise on stdout: ignore
            msg = std::move(parsed);
            return true;
        }
    }

    bool sendRaw(const std::string& jsonLine, std::string& err) {
        if (!running || !stdinWrite) {
            err = "MCP server not running";
            return false;
        }
        const std::string payload = jsonLine + "\n";
        DWORD written = 0;
        if (!WriteFile(stdinWrite, payload.data(), (DWORD)payload.size(), &written, nullptr) ||
            written != payload.size()) {
            err = "MCP write to server stdin failed";
            return false;
        }
        return true;
    }

    bool sendNotification(const std::string& method, const std::string& paramsJson) {
        json msg = {{"jsonrpc", "2.0"}, {"method", method}};
        if (!paramsJson.empty()) {
            json p = json::parse(paramsJson, nullptr, false);
            if (!p.is_discarded()) msg["params"] = std::move(p);
        }
        std::string err;
        return sendRaw(msg.dump(), err);
    }

    bool request(const std::string& method, const std::string& paramsJson, std::string& resultJson,
                 std::string& err, int timeoutMs) {
        resultJson.clear();
        if (!running) {
            err = "MCP server not running";
            return false;
        }
        const int id = nextId++;
        json msg = {{"jsonrpc", "2.0"}, {"id", id}, {"method", method}};
        if (!paramsJson.empty()) {
            json p = json::parse(paramsJson, nullptr, false);
            if (!p.is_discarded()) msg["params"] = std::move(p);
        }
        if (!sendRaw(msg.dump(), err)) return false;
        const int64_t deadline = mcpNowMs() + (timeoutMs > 0 ? timeoutMs : cfg.timeoutMs);
        while (mcpNowMs() <= deadline) {
            readAvailable();
            json reply;
            while (popMessage(reply)) {
                if (reply.contains("id") && reply["id"].is_number_integer() &&
                    reply["id"].get<int>() == id) {
                    return rpcResult(reply, resultJson, err);
                }
                // Server -> client request: answer method-not-found so the server
                // does not block (we do not advertise any client capabilities).
                if (reply.contains("method") && reply.contains("id")) {
                    json resp = {{"jsonrpc", "2.0"},
                                 {"id", reply["id"]},
                                 {"error", {{"code", -32601}, {"message", "method not supported"}}}};
                    std::string ignored;
                    sendRaw(resp.dump(), ignored);
                }
                // Notifications (log/progress) are ignored.
            }
            if (process) {
                DWORD code = 0;
                if (GetExitCodeProcess(process, &code) && code != STILL_ACTIVE) {
                    readAvailable();
                    running = false;
                    err = "MCP server exited (code " + std::to_string((int)code) + ")";
                    const std::string tail = errBuf.size() > 2000 ? errBuf.substr(errBuf.size() - 2000) : errBuf;
                    if (!tail.empty()) err += ": " + tail;
                    return false;
                }
            }
            Sleep(8);
        }
        err = "MCP request timeout after " + std::to_string(timeoutMs > 0 ? timeoutMs : cfg.timeoutMs) +
              " ms (" + method + ")";
        return false;
    }

    std::string stderrTail(size_t maxBytes) const {
        if (errBuf.size() <= maxBytes) return errBuf;
        return errBuf.substr(errBuf.size() - maxBytes);
    }
};

McpClient::McpClient(McpServerConfig config) : impl_(new Impl()) { impl_->cfg = std::move(config); }
McpClient::~McpClient() { stop(); }
const McpServerConfig& McpClient::config() const { return impl_->cfg; }
bool McpClient::running() const { return impl_->running; }
int McpClient::pid() const { return (int)impl_->pid; }
std::string McpClient::protocolVersion() const { return impl_->protocolVersion; }
std::string McpClient::serverName() const { return impl_->serverName; }
std::string McpClient::serverVersion() const { return impl_->serverVersion; }
std::string McpClient::stderrTail(size_t maxBytes) const { return impl_->stderrTail(maxBytes); }

bool McpClient::start(std::string& err) {
    err.clear();
    if (impl_->running) return true;
    if (impl_->cfg.command.empty()) {
        err = "MCP server command is empty";
        return false;
    }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE childStdinRead = nullptr, parentStdinWrite = nullptr;
    HANDLE parentStdoutRead = nullptr, childStdoutWrite = nullptr;
    HANDLE parentStderrRead = nullptr, childStderrWrite = nullptr;
    if (!CreatePipe(&childStdinRead, &parentStdinWrite, &sa, 0) ||
        !CreatePipe(&parentStdoutRead, &childStdoutWrite, &sa, 0) ||
        !CreatePipe(&parentStderrRead, &childStderrWrite, &sa, 0)) {
        err = "CreatePipe failed";
        return false;
    }
    SetHandleInformation(parentStdinWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(parentStdoutRead, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(parentStderrRead, HANDLE_FLAG_INHERIT, 0);

    const std::string cmdLineUtf8 = buildCommandLine(impl_->cfg.command, impl_->cfg.args);
    std::wstring cmdLine = utf8ToWide(cmdLineUtf8);
    std::vector<wchar_t> envBlock = buildEnvBlock(impl_->cfg.env);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = childStdinRead;
    si.hStdOutput = childStdoutWrite;
    si.hStdError = childStderrWrite;
    PROCESS_INFORMATION pi{};
    const DWORD creationFlags =
        CREATE_NO_WINDOW | (envBlock.empty() ? 0 : CREATE_UNICODE_ENVIRONMENT);
    const BOOL ok = CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, TRUE,
                                   creationFlags, envBlock.empty() ? nullptr : envBlock.data(),
                                   nullptr, &si, &pi);
    CloseHandle(childStdinRead);
    CloseHandle(childStdoutWrite);
    CloseHandle(childStderrWrite);
    if (!ok) {
        CloseHandle(parentStdinWrite);
        CloseHandle(parentStdoutRead);
        CloseHandle(parentStderrRead);
        err = "CreateProcessW failed for '" + impl_->cfg.command + "' (error " +
              std::to_string((int)GetLastError()) + ")";
        return false;
    }
    impl_->process = pi.hProcess;
    impl_->thread = pi.hThread;
    impl_->pid = pi.dwProcessId;
    impl_->stdinWrite = parentStdinWrite;
    impl_->stdoutRead = parentStdoutRead;
    impl_->stderrRead = parentStderrRead;
    impl_->running = true;
    impl_->nextId = 1;
    return true;
}

void McpClient::stop() {
    if (!impl_->running && !impl_->process) {
        impl_->closeHandles();
        return;
    }
    impl_->running = false;
    if (impl_->stdinWrite) {
        CloseHandle(impl_->stdinWrite);  // EOF -> server should exit
        impl_->stdinWrite = nullptr;
    }
    if (impl_->process) {
        if (WaitForSingleObject(impl_->process, 1200) == WAIT_TIMEOUT) TerminateProcess(impl_->process, 1);
        WaitForSingleObject(impl_->process, 500);
    }
    impl_->closeHandles();
    impl_->pid = 0;
    impl_->outBuf.clear();
}

bool McpClient::request(const std::string& method, const std::string& paramsJson,
                        std::string& resultJson, std::string& err, int timeoutMs) {
    return impl_->request(method, paramsJson, resultJson, err, timeoutMs);
}

bool McpClient::initialize(std::string& err, int timeoutMs) {
    json params = {{"protocolVersion", "2024-11-05"},
                   {"capabilities", json::object()},
                   {"clientInfo", {{"name", "paperclip"}, {"version", "2.0.0"}}}};
    std::string resultJson;
    if (!impl_->request("initialize", params.dump(), resultJson, err, timeoutMs)) return false;
    json result = json::parse(resultJson, nullptr, false);
    if (result.is_object()) {
        impl_->protocolVersion = result.value("protocolVersion", "");
        if (result.contains("serverInfo") && result["serverInfo"].is_object()) {
            impl_->serverName = result["serverInfo"].value("name", "");
            impl_->serverVersion = result["serverInfo"].value("version", "");
        }
    }
    if (impl_->protocolVersion.empty()) impl_->protocolVersion = "2024-11-05";
    if (!impl_->sendNotification("notifications/initialized", "")) {
        err = "MCP failed to send notifications/initialized";
        return false;
    }
    return true;
}

bool McpClient::listTools(std::vector<McpToolInfo>& out, std::string& err, int timeoutMs) {
    out.clear();
    std::string resultJson;
    if (!impl_->request("tools/list", "{}", resultJson, err, timeoutMs)) return false;
    json result = json::parse(resultJson, nullptr, false);
    if (result.is_discarded() || !result.is_object()) {
        err = "MCP tools/list result is not an object";
        return false;
    }
    if (!result.contains("tools") || !result["tools"].is_array()) {
        err = "MCP tools/list result has no tools array";
        return false;
    }
    for (const auto& t : result["tools"]) {
        if (!t.is_object()) continue;
        McpToolInfo info;
        info.name = t.value("name", "");
        if (info.name.empty()) continue;
        info.description = t.value("description", "");
        if (t.contains("inputSchema") && !t["inputSchema"].is_null()) {
            info.inputSchemaJson = t["inputSchema"].dump();
            if (t["inputSchema"].is_object() && t["inputSchema"].contains("properties") &&
                t["inputSchema"]["properties"].is_object()) {
                info.paramsJson = t["inputSchema"]["properties"].dump();
            }
        }
        out.push_back(info);
    }
    return true;
}

bool McpClient::callTool(const std::string& toolName, const std::string& argsJson,
                         std::string& textOut, bool& isError, std::string& err, int timeoutMs) {
    textOut.clear();
    isError = false;
    json args = json::parse(argsJson, nullptr, false);
    if (args.is_discarded() || !args.is_object()) args = json::object();
    json params = {{"name", toolName}, {"arguments", args}};
    std::string resultJson;
    if (!impl_->request("tools/call", params.dump(), resultJson, err, timeoutMs)) return false;
    json result = json::parse(resultJson, nullptr, false);
    if (result.is_discarded() || !result.is_object()) {
        err = "MCP tools/call result is invalid";
        return false;
    }
    isError = result.value("isError", false);
    std::vector<std::string> parts;
    if (result.contains("content")) {
        const json& content = result["content"];
        if (content.is_array()) {
            for (const auto& c : content) {
                if (c.is_string()) {
                    parts.push_back(c.get<std::string>());
                } else if (c.is_object()) {
                    if (c.contains("text") && c["text"].is_string())
                        parts.push_back(c["text"].get<std::string>());
                    else if (c.contains("resource") && c["resource"].is_object() &&
                             c["resource"].contains("text") &&
                             c["resource"]["text"].is_string())
                        parts.push_back(c["resource"]["text"].get<std::string>());
                    else if (c.contains("data") && c["data"].is_string())
                        parts.push_back(c["data"].get<std::string>());
                }
            }
        } else if (content.is_string()) {
            parts.push_back(content.get<std::string>());
        }
    }
    if (parts.empty() && result.contains("structuredContent")) {
        parts.push_back(result["structuredContent"].dump());
    }
    std::string joined;
    for (const auto& p : parts) {
        if (!joined.empty()) joined += "\n";
        joined += p;
    }
    textOut = joined;
    if (textOut.empty() && isError) textOut = "MCP tool returned an error without content";
    return true;
}

// ---------------------------------------------------------------------------
// McpManager
// ---------------------------------------------------------------------------
namespace {

std::string sanitizeToolPart(const std::string& s) {
    std::string out;
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '-' || c == '.';
        out.push_back(ok ? c : '_');
    }
    if (out.empty()) out = "x";
    return out;
}

std::string schemaTypeOf(const std::string& paramsJson, const std::string& key) {
    if (paramsJson.empty()) return "";
    json p = json::parse(paramsJson, nullptr, false);
    if (p.is_discarded() || !p.is_object() || !p.contains(key)) return "";
    const json& def = p[key];
    if (!def.is_object()) return "";
    std::string type = def.value("type", "");
    if (type.empty() && def.contains("type") && def["type"].is_array() && !def["type"].empty() &&
        def["type"][0].is_string())
        type = def["type"][0].get<std::string>();
    return type;
}

std::string typeLabel(const std::string& schemaType) {
    if (schemaType == "integer" || schemaType == "number") return "number";
    if (schemaType == "boolean") return "bool";
    if (schemaType == "array") return "json";
    if (schemaType == "object") return "json";
    return "string";
}

json coerceArgs(const ToolCall& call, const std::string& paramsJson) {
    json args = json::object();
    for (const auto& kv : call.args) {
        const std::string type = schemaTypeOf(paramsJson, kv.first);
        bool set = false;
        if (type == "integer") {
            json v = json::parse(kv.second, nullptr, false);
            if (!v.is_discarded() && v.is_number_integer()) {
                args[kv.first] = v;
                set = true;
            } else {
                args[kv.first] = atoll(kv.second.c_str());
                set = true;
            }
        } else if (type == "number") {
            json v = json::parse(kv.second, nullptr, false);
            if (!v.is_discarded() && v.is_number()) {
                args[kv.first] = v;
            } else {
                args[kv.first] = atof(kv.second.c_str());
            }
            set = true;
        } else if (type == "boolean") {
            const std::string lower = toLowerAscii(trim(kv.second));
            args[kv.first] = (lower == "true" || lower == "1" || lower == "yes" || lower == "on");
            set = true;
        } else if (type == "array" || type == "object") {
            json v = json::parse(kv.second, nullptr, false);
            args[kv.first] = v.is_discarded() ? json(kv.second) : v;
            set = true;
        }
        if (!set) args[kv.first] = kv.second;
    }
    return args;
}

}  // namespace

struct McpManager::Impl {
    const Config* config = nullptr;
    struct ServerState {
        McpServerConfig cfg;
        std::unique_ptr<McpClient> client;
        McpServerStatus status;
        std::vector<McpToolInfo> tools;
    };
    std::vector<ServerState> servers;

    ServerState* find(const std::string& name) {
        for (auto& s : servers)
            if (s.cfg.name == name) return &s;
        return nullptr;
    }

    bool startOne(ServerState& s) {
        s.status = McpServerStatus();
        s.status.name = s.cfg.name;
        s.status.enabled = s.cfg.enabled;
        s.tools.clear();
        s.client.reset();
        if (!s.cfg.enabled) {
            s.status.lastError = "disabled in config";
            return false;
        }
        s.client.reset(new McpClient(s.cfg));
        std::string err;
        if (!s.client->start(err)) {
            s.status.lastError = err;
            s.client.reset();
            return false;
        }
        if (!s.client->initialize(err)) {
            s.status.lastError = "initialize failed: " + err;
            s.client->stop();
            s.client.reset();
            return false;
        }
        if (!s.client->listTools(s.tools, err)) {
            s.status.lastError = "tools/list failed: " + err;
            s.client->stop();
            s.client.reset();
            return false;
        }
        s.status.running = true;
        s.status.initialized = true;
        s.status.pid = s.client->pid();
        s.status.protocolVersion = s.client->protocolVersion();
        s.status.serverName = s.client->serverName();
        s.status.serverVersion = s.client->serverVersion();
        s.status.toolsCount = (int)s.tools.size();
        return true;
    }
};

McpManager::McpManager(const Config& config) : impl_(new Impl()) { impl_->config = &config; }

McpManager::~McpManager() { stopAll(); }

int McpManager::scan() {
    stopAll();
    impl_->servers.clear();
    if (!impl_->config) return 0;
    for (const auto& cfg : impl_->config->mcpServers()) {
        Impl::ServerState s;
        s.cfg = cfg;
        s.status.name = cfg.name;
        s.status.enabled = cfg.enabled;
        if (!cfg.enabled) s.status.lastError = "disabled in config";
        impl_->servers.push_back(std::move(s));
    }
    return (int)impl_->servers.size();
}

int McpManager::startAll() {
    int ok = 0;
    for (auto& s : impl_->servers) {
        if (s.cfg.enabled && impl_->startOne(s)) ok++;
    }
    return ok;
}

void McpManager::stopAll() {
    for (auto& s : impl_->servers) {
        if (s.client) s.client->stop();
        s.client.reset();
        s.status.running = false;
        s.status.initialized = false;
    }
}

int McpManager::reload() {
    scan();
    return startAll();
}

bool McpManager::startServer(const std::string& name) {
    auto* s = impl_->find(name);
    if (!s) return false;
    if (s->client && s->client->running()) return true;
    return impl_->startOne(*s);
}

void McpManager::stopServer(const std::string& name) {
    auto* s = impl_->find(name);
    if (!s) return;
    if (s->client) s->client->stop();
    s->client.reset();
    s->status.running = false;
    s->status.initialized = false;
}

int McpManager::registerTools(ToolRegistry& registry) {
    int count = 0;
    for (auto& s : impl_->servers) {
        if (!s.client || !s.client->running()) continue;
        for (const auto& tool : s.tools) {
            const std::string serverPart = sanitizeToolPart(s.cfg.name);
            const std::string toolPart = sanitizeToolPart(tool.name);
            const std::string fullName = "mcp__" + serverPart + "__" + toolPart;
            ToolSpec spec;
            spec.name = fullName;
            spec.summary = tool.description.empty()
                               ? ("MCP 工具 " + s.cfg.name + "/" + tool.name)
                               : (tool.description + "（MCP:" + s.cfg.name + "）");
            spec.usage = "<" + fullName + " key=\"value\"/>";
            if (!tool.paramsJson.empty()) {
                json props = json::parse(tool.paramsJson, nullptr, false);
                if (props.is_object()) {
                    for (auto it = props.begin(); it != props.end(); ++it) {
                        std::string type;
                        if (it.value().is_object()) type = it.value().value("type", "");
                        spec.params.push_back(it.key() + ":" + typeLabel(type));
                    }
                }
            }
            spec.touchesUi = false;
            spec.heavy = false;
            McpClient* client = s.client.get();
            const std::string rawTool = tool.name;
            const std::string paramsJson = tool.paramsJson;
            const std::string serverName = s.cfg.name;
            spec.handler = [client, rawTool, paramsJson, serverName, fullName](const ToolCall& call,
                                                                     ToolContext&) -> ToolResult {
                ToolResult result;
                if (!client || !client->running()) {
                    result.ok = false;
                    result.observation = "MCP 服务器不可用: " + serverName;
                    result.error = result.observation;
                    return result;
                }
                const json args = coerceArgs(call, paramsJson);
                std::string text;
                bool isError = false;
                std::string err;
                const bool called = client->callTool(rawTool, args.dump(), text, isError, err);
                if (!called) {
                    result.ok = false;
                    result.error = "MCP 调用失败: " + err;
                    result.observation = result.error;
                    return result;
                }
                if (isError) {
                    result.ok = false;
                    result.observation = text.empty() ? "MCP 工具返回错误" : text;
                    result.error = result.observation;
                    return result;
                }
                result.ok = true;
                result.observation = text.empty() ? ("MCP 工具 " + fullName + " 返回空结果") : text;
                return result;
            };
            registry.add(std::move(spec));
            count++;
        }
    }
    return count;
}

const std::vector<McpServerStatus>& McpManager::statuses() const {
    // Light snapshot rebuilt on demand; valid until the next call.
    static thread_local std::vector<McpServerStatus> snapshot;
    snapshot.clear();
    for (const auto& s : impl_->servers) {
        McpServerStatus st = s.status;
        st.toolsCount = (int)s.tools.size();
        snapshot.push_back(std::move(st));
    }
    return snapshot;
}

std::string McpManager::report() const {
    std::ostringstream os;
    int running = 0, tools = 0;
    for (const auto& s : impl_->servers) {
        if (s.status.running) running++;
        tools += (int)s.tools.size();
    }
    os << "MCP servers: " << impl_->servers.size() << " (running " << running << ", tools " << tools
       << ")\n";
    for (const auto& s : impl_->servers) {
        if (!s.cfg.enabled) {
            os << "  [--] " << s.cfg.name << "  (disabled)\n";
        } else if (s.status.running) {
            os << "  [OK] " << s.cfg.name << "  pid=" << s.status.pid << "  protocol="
               << s.status.protocolVersion << "  tools=" << s.tools.size();
            if (!s.status.serverName.empty())
                os << "  server=" << s.status.serverName << "/" << s.status.serverVersion;
            os << "\n";
            for (const auto& t : s.tools) {
                os << "       - " << t.name << "  " << trim(t.description) << "\n";
            }
        } else {
            os << "  [FAIL] " << s.cfg.name << "  " << s.status.lastError << "\n";
        }
    }
    return os.str();
}

std::string McpManager::asJson() const {
    json arr = json::array();
    for (const auto& s : impl_->servers) {
        json item = {{"name", s.cfg.name},
                     {"enabled", s.cfg.enabled},
                     {"running", s.status.running},
                     {"initialized", s.status.initialized},
                     {"protocolVersion", s.status.protocolVersion},
                     {"serverName", s.status.serverName},
                     {"serverVersion", s.status.serverVersion},
                     {"pid", s.status.pid},
                     {"toolsCount", (int)s.tools.size()},
                     {"error", s.status.lastError}};
        json tools = json::array();
        for (const auto& t : s.tools) tools.push_back(t.name);
        item["tools"] = tools;
        arr.push_back(std::move(item));
    }
    return json({{"servers", arr}}).dump();
}

bool McpManager::anyRunning() const {
    for (const auto& s : impl_->servers)
        if (s.status.running) return true;
    return false;
}

int McpManager::totalTools() const {
    int n = 0;
    for (const auto& s : impl_->servers) n += (int)s.tools.size();
    return n;
}

}  // namespace pc
