// paperclip/include/paperclip/agent/context.h
// Conversation state: message history with token budgeting and compaction.
#pragma once

#include <string>
#include <vector>

namespace pc {

class HistoryArchive;

// One user-supplied image attached to a chat turn. Studio sends these as a
// one-shot batch; screenshots keep using the legacy imageBase64 field below.
struct ChatImage {
    std::string base64;              // canonical padded base64
    std::string mime = "image/png";
};

struct ChatMessage {
    std::string role;            // "system" | "user" | "assistant" | "tool"
    std::string text;
    std::string imageBase64;     // optional PNG payload for multimodal turns
    std::string imageMime = "image/png";
    std::vector<ChatImage> images;  // extra user evidence; first request only
    bool keepAlways = false;     // never compacted (system prompt, goal)
    bool historyDigest = false;  // one replaceable digest of discarded evidence

    ChatMessage() = default;
    ChatMessage(std::string r, std::string t) : role(std::move(r)), text(std::move(t)) {}
};

// Rough token estimate: 1 token ~= 1.6 bytes for mixed CJK/ASCII, images cost a
// fixed budget because providers bill by tiles.
int estimateTokens(const std::string& text);
int estimateTokens(const std::vector<ChatMessage>& messages);

class Conversation {
public:
    Conversation();

    void setSystemPrompt(const std::string& prompt);
    void setTokenBudget(int tokens) { budget_ = tokens; }
    int tokenBudget() const { return budget_; }

    void addUser(const std::string& text, const std::string& imageBase64 = "");
    void addAssistant(const std::string& text);
    void addTool(const std::string& text);

    // Compact the middle of the conversation when over budget. Keeps the system
    // prompt, the first user turn (goal) and the most recent messages.
    bool compactIfNeeded();
    int compactCount() const { return compactCount_; }
    // Optional, non-owning; archive must outlive the conversation.
    void setHistoryArchive(HistoryArchive* archive) { archive_ = archive; }
    const std::string& archiveError() const { return archiveError_; }

    const std::vector<ChatMessage>& messages() const { return messages_; }
    std::vector<ChatMessage>& messages() { return messages_; }
    size_t size() const { return messages_.size(); }
    void clearKeepingSystem();

    // Drop image payloads from all but the newest N messages (big token saver
    // for vision agents: old screenshots are rarely worth their tokens).
    void dropOldImages(int keepNewest = 2);

    std::string dumpForLog() const;   // human readable transcript

private:
    std::vector<ChatMessage> messages_;
    int budget_ = 12000;
    int compactCount_ = 0;
    HistoryArchive* archive_ = nullptr;
    std::string archiveError_;
};

}  // namespace pc
