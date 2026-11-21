// paperclip/include/paperclip/net/endpoint.h
// OpenAI-compatible endpoint URL construction. Providers differ in how their base
// URL is written (host only, /v1, /api/paas/v4, /compatible-mode/v1, ...), so all
// callers must go through these helpers instead of string concatenation.
#pragma once

#include <string>

namespace pc {
namespace endpoint {

// Trim whitespace and remove trailing '/' characters.
std::string normalizeBaseUrl(const std::string& baseUrl);

// POST target for chat completions:
//   https://api.deepseek.com          -> https://api.deepseek.com/v1/chat/completions
//   https://api.deepseek.com/v1       -> https://api.deepseek.com/v1/chat/completions
//   https://open.bigmodel.cn/api/paas/v4 -> .../api/paas/v4/chat/completions (no /v1!)
//   .../compatible-mode/v1            -> .../compatible-mode/v1/chat/completions
//   base already ending in /chat/completions -> unchanged.
std::string chatCompletionsUrl(const std::string& baseUrl);

// GET target for model listing / health probes:
//   host only                         -> https://host/v1/models
//   anything with a path (/v1, /v4...) -> <base>/models
//   base ending in /models            -> unchanged.
std::string modelsUrl(const std::string& baseUrl);

}  // namespace endpoint
}  // namespace pc
