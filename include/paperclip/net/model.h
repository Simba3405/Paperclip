// paperclip/include/paperclip/net/model.h
// OpenAI compatible chat client (text + multimodal). One class per provider
// dialect: OpenAI / DeepSeek / Moonshot / Qwen all share the same wire format.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "paperclip/agent/context.h"
#include "paperclip/core/config.h"

namespace pc {

struct ChatReply {
    bool ok = false;
    std::string text;
    std::string finishReason;
    int promptTokens = 0;
    int completionTokens = 0;
    double latencyMs = 0;
    std::string error;
    std::string rawJson;
    // Actual HTTP response diagnostics of THIS chat request (0 = transport error).
    // Used by the agent loop for error classification instead of probing /models.
    int httpStatus = 0;
    std::string errorBody;  // non-2xx body head (up to 2000 bytes), safe to log
    bool hasPromptTokens = false;
    bool hasCompletionTokens = false;
    int cachedTokens = -1;
};

// Parses one non-streaming chat-completion body into a ChatReply: message.content
// (string or content-parts array), falling back to reasoning_content when the
// gateway leaves content empty, plus finish_reason/usage. Returns false on a
// malformed body and fills reply.error.
bool parseChatCompletionBody(const std::string& rawBody, ChatReply& reply);

class ModelClient {
public:    explicit ModelClient(const ModelConfig& config) : config_(config) {}

    // Provider-specific request cap (e.g. Zhipu chat endpoints reject max_tokens > 1024).
    static int effectiveMaxTokens(const ModelConfig& config, int requested);

    // Blocking chat completion. maxTokens overrides config when > 0.
    ChatReply chat(const std::vector<ChatMessage>& messages, int maxTokens = 0,
                   const std::function<bool()>& shouldCancel = {});

    // Compatibility callback: currently emits the full completed reply once.
    ChatReply chatStream(const std::vector<ChatMessage>& messages,
                         const std::function<void(const std::string&)>& onDelta,
                         int maxTokens = 0, const std::function<bool()>& shouldCancel = {});

    const ModelConfig& config() const { return config_; }

private:
    ModelConfig config_;
};

}  // namespace pc
