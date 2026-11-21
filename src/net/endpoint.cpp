// paperclip/src/net/endpoint.cpp
#include "paperclip/net/endpoint.h"

#include <string>

#include "paperclip/core/util.h"

namespace pc {
namespace endpoint {

std::string normalizeBaseUrl(const std::string& baseUrl) {
    std::string url = trim(baseUrl);
    while (!url.empty() && url.back() == '/') url.pop_back();
    return url;
}

namespace {

// Path part after "scheme://host[:port]" (empty for a host-only base URL).
std::string pathOf(const std::string& url) {
    const size_t scheme = url.find("://");
    const size_t hostStart = scheme == std::string::npos ? 0 : scheme + 3;
    const size_t slash = url.find('/', hostStart);
    if (slash == std::string::npos) return std::string();
    return url.substr(slash);  // includes the leading '/'
}

}  // namespace

std::string chatCompletionsUrl(const std::string& baseUrl) {
    std::string base = normalizeBaseUrl(baseUrl);
    if (base.empty()) return base;
    if (endsWith(base, "/chat/completions")) return base;
    // Any non-empty path (e.g. /v1, /api/paas/v4, /compatible-mode/v1) is already
    // the provider's API prefix: append the operation only.
    if (!pathOf(base).empty()) return base + "/chat/completions";
    // Host only: OpenAI-compatible servers expect /v1.
    return base + "/v1/chat/completions";
}

std::string modelsUrl(const std::string& baseUrl) {
    std::string base = normalizeBaseUrl(baseUrl);
    if (base.empty()) return base;
    if (endsWith(base, "/models")) return base;
    if (!pathOf(base).empty()) return base + "/models";
    return base + "/v1/models";
}

}  // namespace endpoint
}  // namespace pc
