// paperclip/src/agent/diag.cpp
#include "paperclip/agent/diag.h"

#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "json.hpp"
#include "paperclip/core/util.h"
#include "paperclip/net/endpoint.h"
#include "paperclip/net/http.h"

namespace pc {

namespace {

std::string nowStamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[64];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d", st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buf;
}

std::string nowFileStamp() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char buf[64];
    snprintf(buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d", st.wYear, st.wMonth, st.wDay, st.wHour,
             st.wMinute, st.wSecond);
    return buf;
}

bool isKeyChar(char c) { return isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.'; }

std::string maskToken(const std::string& token) {
    if (token.size() <= 8) return "***";
    return token.substr(0, 4) + "***" + token.substr(token.size() - 2);
}

}  // namespace

// ------------------------------ redaction ------------------------------
std::string redactSecrets(const std::string& text) {
    std::string out = text;
    auto maskTokenAt = [&out](size_t pos) {
        size_t j = pos;
        while (j < out.size() && isKeyChar(out[j])) j++;
        if (j - pos > 6) out.replace(pos, j - pos, maskToken(out.substr(pos, j - pos)));
        return j;
    };
    // sk-xxxx API keys
    for (size_t pos = 0; (pos = out.find("sk-", pos)) != std::string::npos; pos += 3)
        maskTokenAt(pos);
    // Bearer <token>
    for (size_t pos = 0; (pos = out.find("Bearer ", pos)) != std::string::npos; pos += 7)
        maskTokenAt(pos + 7);
    // api_key=xxxx / api-key: xxxx / "apiKey": "xxxx"
    for (const char* marker : {"api_key=", "api-key=", "apiKey\":", "\"apiKey\":"}) {
        for (size_t pos = 0; (pos = out.find(marker, pos)) != std::string::npos; pos += 1) {
            size_t k = pos + strlen(marker);
            while (k < out.size() && (out[k] == ' ' || out[k] == ':' || out[k] == '"' ||
                                      out[k] == '\''))
                k++;
            maskTokenAt(k);
        }
    }
    return out;
}

// ------------------------------ classify / hints ------------------------------
bool isTransientHttpStatus(int httpStatus) {
    // 429 is a rate limit, 5xx is a server-side failure of this attempt; both are
    // cheap to replay once the caller has waited. Every other status is a verdict
    // on the request itself (bad key, bad model, malformed body) or a redirect
    // the HTTP layer already followed, so replaying it cannot change the answer.
    if (httpStatus == 429) return true;
    return httpStatus >= 500 && httpStatus <= 599;
}

std::string classifyModelFailure(int httpStatus, const std::string& transportError) {
    if (httpStatus == 400 || httpStatus == 413 || httpStatus == 415 || httpStatus == 422)
        return "bad_request";
    if (httpStatus == 401 || httpStatus == 403) return "no_key";
    if (httpStatus == 404) return "not_found";
    if (httpStatus == 429) return "quota";
    if (httpStatus >= 500) return "server";
    if (!transportError.empty()) {
        const std::string e = toLower(transportError);
        if (e.find("timeout") != std::string::npos || e.find("timed out") != std::string::npos)
            return "network";
        if (e.find("connect") != std::string::npos || e.find("resolve") != std::string::npos ||
            e.find("dns") != std::string::npos || e.find("ssl") != std::string::npos ||
            e.find("socket") != std::string::npos)
            return "network";
        return "network";
    }
    return "unknown";
}

std::string modelFailureHint(const std::string& category, const std::string& providerId,
                             const std::string& modelId) {
    const std::string who = providerId.empty() ? modelId : (providerId + "/" + modelId);
    if (category == "no_key")
        return "API key 无效、缺失或无权限（" + who +
               "）。请在 设置 → API 检查该 Provider 的 key；或在环境变量 PC_PROVIDER_<ID>_KEY 中提供。";
    if (category == "quota")
        return "该 API 额度不足/限流（" + who +
               "）。请检查账户余额或稍后重试；可在 设置 → 模型 切换其他 Provider。";
    if (category == "not_found")
        return "模型名不存在或接口路径不对（" + who +
               "）。请在 设置 → 模型 选择可用模型（或用 --models 查看探测结果）。";
    if (category == "network")
        return "网络连接失败/超时（" + who +
               "）。请检查网络、代理、防火墙，或该服务是否在运行（本地模型请确认 llama-server 已启动）。";
    if (category == "bad_request")
        return "请求被拒绝（HTTP 400/413/415/422）：模型/参数/上下文与接口不兼容。常见原因：把纯视觉模型"
               "（如 glm-4.6v-flash / *-vl / vision 模型）当聊天模型、上下文超长、模型名或参数不被该"
               "Provider 支持（" + who + "）。请在 设置→分级路由 检查 chat/vision 绑定与模型名；"
               "详细响应体见日志 model_errors.log。";
    if (category == "server")
        return "Provider 服务端错误（" + who + "）。请稍后重试或切换 Provider；详情见日志 model_errors.log。";
    return "模型调用失败（" + who + "）。请检查 设置 → API 的 key/网络/模型名；详细错误见 UserData/logs/model_errors.log。";
}

// ------------------------------ health probe ------------------------------
namespace {

// Cut a UTF-8 string to at most maxBytes bytes WITHOUT splitting a code point.
// The log files are consumed as strict JSON lines (tool_calls.log, model_errors.log),
// so a naive substr(0, N) that lands inside a multi-byte sequence produces a line
// that no UTF-8 reader can decode: one bad byte poisons the whole line, and tools
// that stop at the first bad line lose every later record. Back off to the start of
// the code point instead of emitting a replacement byte.
std::string utf8Prefix(const std::string& in, size_t maxBytes) {
    if (in.size() <= maxBytes) return in;
    size_t cut = maxBytes;
    // A continuation byte is 10xxxxxx; walk back over at most 3 of them.
    size_t back = 0;
    while (cut > 0 && back < 3 && (in[cut] & 0xC0) == 0x80) {
        --cut;
        ++back;
    }
    // If we walked back onto a lead byte, we are inside a sequence: drop it too.
    if (cut == 0) return std::string();
    return in.substr(0, cut);
}

std::mutex g_probeMutex;
struct ProbeCacheEntry {
    ModelProbeResult result;
    double atMs = -1;
};
std::map<std::string, ProbeCacheEntry>& probeCache() {
    static std::map<std::string, ProbeCacheEntry> cache;
    return cache;
}

}  // namespace

ModelProbeResult probeModelEndpoint(const Config& config, const std::string& providerId,
                                    const std::string& model, int timeoutSec) {
    ModelProbeResult out;
    out.providerId = providerId;
    out.modelId = model;
    out.kind = "language";
    std::string baseUrl;
    std::string apiKey;
    if (const Provider* p = config.provider(providerId)) {
        baseUrl = p->baseUrl;
        apiKey = p->apiKey;
        out.kind = p->kind;
    } else {
        // Legacy model alias: find it in the flat model map.
        const ModelConfig* legacy = nullptr;
        if (providerId.empty() && !model.empty()) {
            for (auto& kv : config.models()) {
                if (kv.second.model == model || kv.first == model) legacy = &kv.second;
            }
        }
        if (legacy) {
            baseUrl = legacy->baseUrl;
            apiKey = legacy->apiKey;
            out.kind = legacy->vision ? "vision" : "language";
        }
    }
    out.url = redactSecrets(endpoint::modelsUrl(baseUrl));
    const std::string cacheKey = providerId + "|" + model + "|" + baseUrl;
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        auto it = probeCache().find(cacheKey);
        if (it != probeCache().end() && nowMs() - it->second.atMs <= 60000.0 && it->second.atMs >= 0) {
            ModelProbeResult cached = it->second.result;
            cached.checked = true;
            return cached;
        }
    }
    if (baseUrl.empty()) {
        out.category = "unknown";
        out.error = "Provider 没有 base_url";
        return out;
    }

    std::vector<std::string> headers;
    if (!apiKey.empty()) headers.push_back("Authorization: Bearer " + apiKey);
    const double t0 = nowMs();
    const std::string realUrl = endpoint::modelsUrl(baseUrl);
    HttpResponse resp = Http::get(realUrl, headers, timeoutSec);
    out.latencyMs = nowMs() - t0;
    out.status = (int)resp.status;
    out.error = redactSecrets(resp.error);
    out.bodyExcerpt = redactSecrets(resp.body.substr(0, 300));
    const std::string lowErr = toLower(resp.error);
    out.timeout = lowErr.find("timeout") != std::string::npos;
    out.network = out.status == 0 && !resp.error.empty();
    if (resp.status >= 200 && resp.status < 300) {
        out.ok = true;
        out.category = "ok";
        // If the server lists models, flag a configured model that is not there.
        if (!model.empty() && resp.body.find(model) == std::string::npos) {
            out.category = "ok";
            out.error = "models 列表中没有 " + model + "（可能仍可调用，检查模型名）";
        }
    } else {
        out.category = classifyModelFailure(out.status, resp.error);
    }
    {
        std::lock_guard<std::mutex> lock(g_probeMutex);
        ProbeCacheEntry e;
        e.result = out;
        e.atMs = nowMs();
        probeCache()[cacheKey] = e;
    }
    return out;
}

std::vector<ModelProbeResult> probeConfiguredModels(const Config& config, int timeoutSec) {
    std::vector<ModelProbeResult> out;
    std::vector<std::pair<std::string, std::string>> seen;  // provider, model
    auto addProbe = [&](const std::string& providerId, const std::string& model) {
        if (model.empty()) return;
        for (auto& s : seen)
            if (s.first == providerId && s.second == model) return;
        seen.emplace_back(providerId, model);
        out.push_back(probeModelEndpoint(config, providerId, model, timeoutSec));
    };
    for (auto& kv : config.tiers()) addProbe(kv.second.providerId, kv.second.model);
    for (auto& kv : config.routes()) {
        const ModelConfig* mc = config.route(kv.first);
        if (!mc) continue;
        // Show tier/provider-bound routes under their provider id (the model map
        // entry "p:<provider>:<model>") instead of "legacy".
        std::string pid;
        std::string mid = mc->model;
        for (auto& mkv : config.models()) {
            if (&mkv.second != mc) continue;
            if (mkv.first.rfind("p:", 0) == 0) {
                const size_t c1 = mkv.first.find(':', 2);
                if (c1 != std::string::npos) {
                    pid = mkv.first.substr(2, c1 - 2);
                    mid = mkv.first.substr(c1 + 1);
                }
            }
            break;
        }
        if (pid.empty()) {
            // Merged legacy aliases: attribute the route to the provider that lists
            // this model so "--models" shows "deepseek" instead of "legacy".
            for (auto& pkv : config.providers()) {
                bool has = false;
                for (auto& pm : pkv.second.models) has = has || pm == mid;
                if (has) {
                    pid = pkv.first;
                    break;
                }
            }
        }
        addProbe(pid, mid);
    }
    if (out.empty()) {
        for (auto& kv : config.models()) {
            if (kv.first.rfind("p:", 0) == 0) continue;  // synthetic tier entries
            addProbe("", kv.second.model.empty() ? kv.first : kv.second.model);
        }
    }
    return out;
}

// ------------------------------ RuntimeLog ------------------------------
struct RuntimeLog::Impl {
    mutable std::mutex mutex;
    std::string dir = "UserData/logs";
    std::string sessionId;
    LogLevel minLevel = LogLevel::Info;
    FILE* mainFile = nullptr;
    FILE* sessionFile = nullptr;
    FILE* toolFile = nullptr;
    FILE* errorFile = nullptr;
    size_t mainBytes = 0;
    bool ready = false;

    void rotateIfNeededLocked() {
        const size_t kMax = 10 * 1024 * 1024;  // 10MB per file, keep 3 (log, .1, .2)
        if (mainBytes < kMax) return;
        if (mainFile) {
            fclose(mainFile);
            mainFile = nullptr;
        }
        const std::string path = dir + "/paperclip.log";
        deleteIfExists(path + ".2");
        if (fileExists(path + ".1")) MoveFileExW(utf8ToWide(path + ".1").c_str(),
                                                 utf8ToWide(path + ".2").c_str(),
                                                 MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (fileExists(path)) MoveFileExW(utf8ToWide(path).c_str(),
                                          utf8ToWide(path + ".1").c_str(),
                                          MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        mainFile = fopen(path.c_str(), "ab");
        mainBytes = 0;
    }

    void writeLineLocked(FILE* f, const std::string& line) {
        if (!f) return;
        fputs(line.c_str(), f);
        fflush(f);
    }
};

RuntimeLog& RuntimeLog::instance() {
    static RuntimeLog log;
    return log;
}

void RuntimeLog::initialize(const std::string& dir, const std::string& sessionId,
                            LogLevel minLevel) {
    if (!impl_) impl_ = new Impl();
    Impl& im = *impl_;
    std::lock_guard<std::mutex> lock(im.mutex);
    if (im.ready) {
        for (FILE* f : {im.mainFile, im.sessionFile, im.toolFile, im.errorFile}) {
            if (f) fclose(f);
        }
        im.mainFile = im.sessionFile = im.toolFile = im.errorFile = nullptr;
        im.ready = false;
    }
    im.dir = dir.empty() ? "UserData/logs" : dir;
    ensureDir(im.dir);
    im.sessionId = sessionId.empty() ? nowFileStamp() : sessionId;
    im.minLevel = minLevel;
    im.mainFile = fopen((im.dir + "/paperclip.log").c_str(), "ab");
    im.sessionFile = fopen((im.dir + "/session-" + im.sessionId + ".log").c_str(), "ab");
    im.toolFile = fopen((im.dir + "/tool_calls.log").c_str(), "ab");
    im.errorFile = fopen((im.dir + "/model_errors.log").c_str(), "ab");
    im.ready = true;
    std::string line = "[" + nowStamp() + "] INFO  runtime  会话开始 session=" + im.sessionId + "\n";
    im.writeLineLocked(im.mainFile, line);
    im.writeLineLocked(im.sessionFile, line);
}

void RuntimeLog::shutdown() {
    RuntimeLog& self = instance();
    if (!self.impl_) return;
    Impl& im = *self.impl_;
    std::lock_guard<std::mutex> lock(im.mutex);
    for (FILE* f : {im.mainFile, im.sessionFile, im.toolFile, im.errorFile}) {
        if (f) fclose(f);
    }
    im.mainFile = im.sessionFile = im.toolFile = im.errorFile = nullptr;
    im.ready = false;
}

bool RuntimeLog::initialized() const { return impl_ && impl_->ready; }

void RuntimeLog::setMinLevel(LogLevel level) {
    if (impl_) impl_->minLevel = level;
}

LogLevel RuntimeLog::minLevel() const { return impl_ ? impl_->minLevel : LogLevel::Info; }

static std::string formatArgs(const char* fmt, va_list& ap) {
    char stackBuf[2048];
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(stackBuf, sizeof(stackBuf), fmt, copy);
    va_end(copy);
    if (n < 0) return std::string();
    if ((size_t)n < sizeof(stackBuf)) return std::string(stackBuf);
    std::string out((size_t)n + 1, '\0');
    vsnprintf(&out[0], out.size(), fmt, ap);
    while (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

void RuntimeLog::write(LogLevel level, const char* tag, const char* fmt, ...) {
    if (!impl_ || !impl_->ready) return;
    Impl& im = *impl_;
    if ((int)level < (int)im.minLevel) return;
    va_list ap;
    va_start(ap, fmt);
    const std::string text = formatArgs(fmt, ap);
    va_end(ap);
    static const char* kLevels[] = {"TRACE", "DEBUG", "INFO", "WARN", "ERROR"};
    int li = std::max(0, std::min(4, (int)level));
    std::lock_guard<std::mutex> lock(im.mutex);
    std::string line = "[" + nowStamp() + "] " + kLevels[li] + " " + tag + " " +
                       redactSecrets(text) + "\n";
    im.mainBytes += line.size();
    im.rotateIfNeededLocked();
    im.writeLineLocked(im.mainFile, line);
}

void RuntimeLog::session(const char* fmt, ...) {
    if (!impl_ || !impl_->ready) return;
    Impl& im = *impl_;
    va_list ap;
    va_start(ap, fmt);
    const std::string text = formatArgs(fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lock(im.mutex);
    im.writeLineLocked(im.sessionFile, "[" + nowStamp() + "] " + redactSecrets(text) + "\n");
}

void RuntimeLog::toolCall(const std::string& tool, const std::string& argsSummary, bool ok,
                          double latencyMs, const std::string& observation) {
    if (!impl_ || !impl_->ready) return;
    Impl& im = *impl_;
    auto esc = [](const std::string& in) {
        std::string o;
        o.reserve(in.size() + 8);
        for (unsigned char c : in) {
            if (c == '"' || c == '\\')
                o.push_back('\\'), o.push_back((char)c);
            else if (c < 0x20)
                o.push_back(' ');
            else
                o.push_back((char)c);
        }
        return o;
    };
    char head[256];
    snprintf(head, sizeof(head), "{\"ts\":\"%s\",\"session\":\"%s\",\"tool\":\"%s\",\"ok\":%s,"
                                 "\"latencyMs\":%.1f,\"args\":\"%s\",\"output\":\"",
             nowStamp().c_str(), esc(im.sessionId).c_str(), esc(tool).c_str(), ok ? "true" : "false",
             latencyMs, esc(redactSecrets(utf8Prefix(argsSummary, 300))).c_str());
    std::string line = head;
    line += esc(redactSecrets(utf8Prefix(observation, 200)));
    line += "\"}\n";
    std::lock_guard<std::mutex> lock(im.mutex);
    im.writeLineLocked(im.toolFile, line);
}

void RuntimeLog::modelError(const std::string& task, const std::string& providerId,
                            const std::string& modelId, const std::string& url, int status,
                            const std::string& bodyExcerpt, double latencyMs,
                            const std::string& hint) {
    if (!impl_ || !impl_->ready) return;
    Impl& im = *impl_;
    // Manual JSON (no nlohmann::dump): with JSON_NOEXCEPTION a bad UTF-8 byte would
    // abort the whole process from a logging path — never let logging kill the agent.
    auto esc = [](const std::string& in) {
        std::string o;
        o.reserve(in.size() + 8);
        for (unsigned char c : in) {
            if (c == '"' || c == '\\')
                o.push_back('\\'), o.push_back((char)c);
            else if (c < 0x20)
                o.push_back(' ');
            else
                o.push_back((char)c);
        }
        return o;
    };
    char head[512];
    snprintf(head, sizeof(head),
             "{\"ts\":\"%s\",\"session\":\"%s\",\"task\":\"%s\",\"provider\":\"%s\","
             "\"model\":\"%s\",\"url\":\"%s\",\"status\":%d,\"latencyMs\":%.1f,\"body\":\"",
             nowStamp().c_str(), esc(im.sessionId).c_str(), esc(task).c_str(), esc(providerId).c_str(),
             esc(modelId).c_str(), esc(redactSecrets(url)).c_str(), status, latencyMs);
    std::string line = head;
    line += esc(redactSecrets(utf8Prefix(bodyExcerpt, 300)));
    line += "\",\"hint\":\"";
    line += esc(hint);
    line += "\"}\n";
    std::lock_guard<std::mutex> lock(im.mutex);
    im.writeLineLocked(im.errorFile, line);
    im.writeLineLocked(im.sessionFile,
                       "[" + nowStamp() + "] 模型错误 task=" + task + " " + redactSecrets(url) +
                           " status=" + std::to_string(status) + " hint=" + hint + "\n");
}

const std::string& RuntimeLog::dir() const {
    static const std::string kDefault = "UserData/logs";
    return impl_ ? impl_->dir : kDefault;
}

const std::string& RuntimeLog::sessionId() const {
    static const std::string kEmpty;
    return impl_ ? impl_->sessionId : kEmpty;
}

std::string RuntimeLog::mainLogPath() const { return dir() + "/paperclip.log"; }

std::string RuntimeLog::sessionLogPath() const {
    if (!impl_ || impl_->sessionId.empty()) return std::string();
    return dir() + "/session-" + impl_->sessionId + ".log";
}

std::string RuntimeLog::toolLogPath() const { return dir() + "/tool_calls.log"; }
std::string RuntimeLog::errorLogPath() const { return dir() + "/model_errors.log"; }

std::string RuntimeLog::recentSessionLines(size_t maxLines) const {
    const std::string path = sessionLogPath();
    if (path.empty()) return std::string();
    const std::string text = readTextFile(path);
    std::vector<std::string> lines = split(text, '\n');
    std::string out;
    const size_t start = lines.size() > maxLines ? lines.size() - maxLines : 0;
    for (size_t i = start; i < lines.size(); i++) {
        if (lines[i].empty()) continue;
        out += lines[i] + "\n";
    }
    return out;
}

}  // namespace pc
