// paperclip/include/paperclip/agent/diag.h
// Diagnostics: unified runtime logging (paperclip.log / session-<id>.log /
// tool_calls.log), secret redaction, model-endpoint health probes and actionable
// model error hints. Studio can use logDir()/sessionLogPath()/recentLines() to
// show "打开日志目录 / 最近日志" and model online status.
#pragma once

#include <cstdarg>
#include <string>
#include <vector>

#include "paperclip/core/config.h"
#include "paperclip/core/log.h"

namespace pc {

// ---- secret redaction -------------------------------------------------------
// Masks API keys / bearer tokens (`sk-...`, `Bearer x`, api_key=, apiKey"...)
// before anything is written to a log file, observation or error string.
std::string redactSecrets(const std::string& text);

// ---- model health probe -----------------------------------------------------
struct ModelProbeResult {
    bool ok = false;
    int status = 0;                  // HTTP status (0 = transport failure)
    std::string error;               // transport error text (redacted)
    std::string bodyExcerpt;         // response body head (redacted, <=300 bytes)
    std::string url;                 // redacted request URL
    std::string providerId;
    std::string modelId;
    std::string kind = "language";   // language | vision | both
    double latencyMs = 0;
    bool timeout = false;
    bool network = false;
    bool checked = false;            // false = cached "not checked" entry
    std::string category;            // ok | no_key | quota | not_found | network | server | unknown
};

// GET {base_url}/models (or /v1/models) with a short timeout. Results are cached
// for 60s per provider/model so the Studio status bar can poll cheaply.
ModelProbeResult probeModelEndpoint(const Config& config, const std::string& providerId,
                                    const std::string& model, int timeoutSec = 5);

// Probe every configured tier/route model (deduplicated, cached).
std::vector<ModelProbeResult> probeConfiguredModels(const Config& config, int timeoutSec = 5);

// Classify a failed model call: no_key (401/403), not_found (404), quota (429),
// network (connect/timeout/ssl/dns), server (5xx), unknown.
std::string classifyModelFailure(int httpStatus, const std::string& transportError);

// True for HTTP statuses a caller may replay after a short backoff: 429 and 5xx.
// Everything else is deterministic for the same request body -- a retry would
// only bill the same rejection twice -- so it must fail fast. 500 is included
// on purpose: gateways and proxies report a failed upstream attempt as 500 far
// more often than 502/503/504, and the agent loop treats it as the same class
// of transient server failure that classifyModelFailure() calls "server".
// A transport-level failure (status 0) is not covered here: replaying it is
// only safe when the response reported no usage, which the caller must check.
bool isTransientHttpStatus(int httpStatus);
std::string modelFailureHint(const std::string& category, const std::string& providerId,
                             const std::string& modelId);

// ---- unified runtime log ----------------------------------------------------
class RuntimeLog {
public:
    static RuntimeLog& instance();

    // dir: "UserData/logs" by default. sessionId empty -> timestamp id.
    void initialize(const std::string& dir, const std::string& sessionId = "",
                    LogLevel minLevel = LogLevel::Info);
    void shutdown();
    bool initialized() const;

    void setMinLevel(LogLevel level);
    LogLevel minLevel() const;

    // Main rotating file: <dir>/paperclip.log (10MB x 3).
    void write(LogLevel level, const char* tag, const char* fmt, ...)
#if defined(__GNUC__)
        __attribute__((format(printf, 4, 5)))
#endif
        ;
    // Per-session narrative (user messages / model requests / tokens / errors).
    void session(const char* fmt, ...)
#if defined(__GNUC__)
        __attribute__((format(printf, 2, 3)))
#endif
        ;
    // Machine-readable tool log: <dir>/tool_calls.log (one JSON per line).
    void toolCall(const std::string& tool, const std::string& argsSummary, bool ok, double latencyMs,
                  const std::string& observation);
    // Model error log: <dir>/model_errors.log (one JSON per line).
    void modelError(const std::string& task, const std::string& providerId,
                    const std::string& modelId, const std::string& url, int status,
                    const std::string& bodyExcerpt, double latencyMs, const std::string& hint);

    const std::string& dir() const;
    const std::string& sessionId() const;
    std::string mainLogPath() const;
    std::string sessionLogPath() const;
    std::string toolLogPath() const;
    std::string errorLogPath() const;
    // Last N lines of the session log (for the Studio "recent log" view).
    std::string recentSessionLines(size_t maxLines = 80) const;

private:
    RuntimeLog() = default;
    struct Impl;
    Impl* impl_ = nullptr;
};

}  // namespace pc
