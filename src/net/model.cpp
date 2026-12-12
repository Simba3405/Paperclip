// paperclip/src/net/model.cpp
#include "paperclip/net/model.h"

#include <algorithm>
#include <limits>
#include <sstream>

#include "json.hpp"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/net/endpoint.h"
#include "paperclip/net/http.h"

using nlohmann::json;

namespace pc {

int ModelClient::effectiveMaxTokens(const ModelConfig& config, int requested) {
    int value = requested > 0 ? requested : config.maxTokens;
    // Zhipu's documented chat-completions API caps max_tokens at 1024.
    if (config.baseUrl.find("bigmodel.cn") != std::string::npos ||
        config.baseUrl.find("zhipu") != std::string::npos) {
        value = value > 0 ? std::min(value, 1024) : 1024;
    }
    return value;
}

namespace {

std::string buildRequestBody(const ModelConfig& cfg, const std::vector<ChatMessage>& messages,
                             int maxTokens, bool stream) {    json body;
    body["model"] = cfg.model;
    body["max_tokens"] = ModelClient::effectiveMaxTokens(cfg, maxTokens);
    body["stream"] = stream;
    json arr = json::array();
    for (auto& msg : messages) {
        json jm;
        jm["role"] = msg.role;
        // Text-only models reject (or silently ignore) image parts, so images are
        // only attached when the routed model is declared as a vision model.
        // The local vision engine already supplies element/OCR text observations.
        const bool hasImages =
            cfg.vision && (!msg.imageBase64.empty() || !msg.images.empty());
        if (hasImages) {
            json content = json::array();
            content.push_back({{"type", "text"}, {"text", msg.text}});
            const bool zhipu = cfg.baseUrl.find("bigmodel.cn") != std::string::npos ||
                               cfg.baseUrl.find("zhipu") != std::string::npos;
            const auto addImage = [&](const std::string& base64, const std::string& mime) {
                if (base64.empty()) return;
                const std::string imageUrl =
                    zhipu ? base64 : ("data:" + mime + ";base64," + base64);
                content.push_back({{"type", "image_url"}, {"image_url", {{"url", imageUrl}}}});
            };
            addImage(msg.imageBase64, msg.imageMime);
            for (const auto& img : msg.images) addImage(img.base64, img.mime);
            jm["content"] = content;
        } else {
            jm["content"] = msg.text;
        }
        arr.push_back(jm);
    }
    body["messages"] = arr;
    return body.dump(-1, ' ', false, json::error_handler_t::replace);
}

// Extract the assistant text from a non-streaming chat completion response.
bool parseResponse(const std::string& rawBody, ChatReply& reply) {
    // The build defines JSON_NOEXCEPTION, so a throwing parse() would abort the whole
    // process on a truncated body or an HTML error page. Parse without exceptions.
    const json j = json::parse(rawBody, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        reply.error = "json_parse: invalid json";
        reply.rawJson = rawBody.substr(0, 2000);
        return false;
    }
    if (j.contains("error")) {
        const json& e = j["error"];
        reply.error = e.is_object() ? e.value("message", e.dump()) : e.dump();
        reply.rawJson = rawBody.substr(0, 2000);
        return false;
    }
    if (!j.contains("choices") || !j["choices"].is_array() || j["choices"].empty()) {
        reply.error = "no_choices";
        reply.rawJson = rawBody.substr(0, 2000);
        return false;
    }
    const json& choice = j["choices"][0];
    if (!choice.is_object()) {
        reply.error = "invalid_choice";
        return false;
    }
    if (const auto reason = choice.find("finish_reason"); reason != choice.end()) {
        // Gateways legitimately send null (or a non-string) while still returning a
        // normal completion; only a real string carries stop/length semantics.
        if (reason->is_string() && !reason->get_ref<const std::string&>().empty())
            reply.finishReason = reason->get<std::string>();
    }
    if (choice.contains("message") && choice["message"].contains("content")) {
        const json& content = choice["message"]["content"];
        if (content.is_string()) {
            reply.text = content.get<std::string>();
        } else if (content.is_array()) {
            for (auto& part : content) {
                if (part.is_object() && part.value("type", "") == "text" && part.contains("text"))
                    reply.text += part["text"].get<std::string>();
            }
        }
    }
    // Some gateways (ginka in front of deepseek-v4.x among them) answer with an empty
    // `content` and put the whole assistant turn — tool tags included — into
    // `reasoning_content`. Treating that as "空内容" aborts a perfectly good step.
    if (trim(reply.text).empty() && choice.contains("message") && choice["message"].is_object()) {
        const json& msg = choice["message"];
        for (const char* key : {"reasoning_content", "reasoning"}) {
            const auto it = msg.find(key);
            if (it == msg.end() || !it->is_string()) continue;
            const std::string body = it->get<std::string>();
            if (trim(body).empty()) continue;
            reply.text = body;
            break;
        }
    }
    const auto count = [](const json& object, const char* key) -> int {
        if (!object.is_object()) return -1;
        const auto it = object.find(key);
        if (it == object.end() || !it->is_number_integer()) return -1;
        if (it->is_number_unsigned()) {
            const auto value = it->get<json::number_unsigned_t>();
            return value <= static_cast<json::number_unsigned_t>(std::numeric_limits<int>::max())
                ? static_cast<int>(value) : -1;
        }
        const auto value = it->get<json::number_integer_t>();
        return value >= 0 && value <= std::numeric_limits<int>::max() ? static_cast<int>(value) : -1;
    };
    if (const auto usage = j.find("usage"); usage != j.end() && usage->is_object()) {
        const int input = count(*usage, "prompt_tokens"), output = count(*usage, "completion_tokens");
        reply.hasPromptTokens = input >= 0;
        reply.hasCompletionTokens = output >= 0;
        reply.promptTokens = std::max(0, input);
        reply.completionTokens = std::max(0, output);
        if (const auto details = usage->find("prompt_tokens_details"); details != usage->end())
            reply.cachedTokens = count(*details, "cached_tokens");
        if (reply.cachedTokens < 0) reply.cachedTokens = count(*usage, "prompt_cache_hit_tokens");
        if (reply.cachedTokens < 0) reply.cachedTokens = count(*usage, "cached_tokens");
    }
    reply.ok = true;
    return true;
}

}  // namespace

bool parseChatCompletionBody(const std::string& rawBody, ChatReply& reply) {
    return parseResponse(rawBody, reply);
}

ChatReply ModelClient::chat(const std::vector<ChatMessage>& messages, int maxTokens,
                            const std::function<bool()>& shouldCancel) {
    ChatReply reply;
    const double t0 = nowMs();
    std::string body = buildRequestBody(config_, messages, maxTokens, false);
    const std::string url = endpoint::chatCompletionsUrl(config_.baseUrl);
    std::vector<std::string> headers = {"Content-Type: application/json"};
    if (!config_.apiKey.empty()) headers.push_back("Authorization: Bearer " + config_.apiKey);
    HttpResponse resp = Http::postJson(url, body, headers, config_.timeoutSec, shouldCancel);
    reply.latencyMs = nowMs() - t0;
    if (!resp.error.empty()) {
        reply.error = resp.error;
        reply.httpStatus = 0;  // transport failure (connect/timeout/SSL/DNS)
        return reply;
    }
    if (resp.status < 200 || resp.status >= 300) {
        reply.error = "http_" + std::to_string(resp.status);
        reply.httpStatus = (int)resp.status;
        reply.errorBody = resp.body.substr(0, 2000);
        reply.rawJson = resp.body.substr(0, 2000);
        return reply;
    }
    if (!parseResponse(resp.body, reply)) return reply;
    reply.latencyMs = nowMs() - t0;
    // An empty text with finish_reason=stop is a real gateway answer (some providers
    // put the text into reasoning_content or drop it entirely). Keep the raw body so
    // the agent log can show exactly what came back instead of a bare "空内容".
    if (trim(reply.text).empty()) reply.rawJson = resp.body.substr(0, 1200);
    return reply;
}

ChatReply ModelClient::chatStream(const std::vector<ChatMessage>& messages,
                                  const std::function<void(const std::string&)>& onDelta,
                                  int maxTokens, const std::function<bool()>& shouldCancel) {
    ChatReply reply = chat(messages, maxTokens, shouldCancel);
    if (reply.ok && onDelta && !reply.text.empty()) onDelta(reply.text);
    return reply;
}

}  // namespace pc
