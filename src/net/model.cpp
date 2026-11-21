// paperclip/src/net/model.cpp
#include "paperclip/net/model.h"

#include <algorithm>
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
                             int maxTokens, bool stream) {
    json body;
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
        if (!msg.imageBase64.empty() && cfg.vision) {
            json content = json::array();
            content.push_back({{"type", "text"}, {"text", msg.text}});
            const bool zhipu = cfg.baseUrl.find("bigmodel.cn") != std::string::npos ||
                               cfg.baseUrl.find("zhipu") != std::string::npos;
            const std::string imageUrl = zhipu ? msg.imageBase64
                                               : ("data:" + msg.imageMime + ";base64," + msg.imageBase64);
            content.push_back({{"type", "image_url"}, {"image_url", {{"url", imageUrl}}}});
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
    json j;
    try {
        j = json::parse(rawBody);
    } catch (const std::exception& e) {
        reply.error = std::string("json_parse: ") + e.what();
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
        // An explicitly null or malformed reason isn't a normal completion.
        reply.finishReason = reason->is_string() && !reason->get_ref<const std::string&>().empty()
            ? reason->get<std::string>() : "invalid_finish_reason";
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
    if (j.contains("usage")) {
        reply.promptTokens = j["usage"].value("prompt_tokens", 0);
        reply.completionTokens = j["usage"].value("completion_tokens", 0);
    }
    reply.ok = true;
    return true;
}

}  // namespace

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
