// paperclip/src/agent/context.cpp
// Conversation state: token budgeting, middle compaction, image pruning.
#include "paperclip/agent/context.h"
#include "paperclip/agent/history_archive.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "paperclip/core/util.h"

namespace pc {

namespace {

// Cost of one screenshot sent to a multimodal provider (billed by tiles).
constexpr int kImageTokens = 1200;

// Trim a single line for the Summary: collapse newlines, cut at a codepoint edge.
std::string shortLine(const std::string& text, size_t maxBytes) {
    std::string flat = replaceAll(text, "\r", " ");
    flat = replaceAll(flat, "\n", " ");
    while (flat.find("  ") != std::string::npos) flat = replaceAll(flat, "  ", " ");
    flat = trim(flat);
    if (flat.size() > maxBytes) flat = utf8Truncate(flat, maxBytes);
    return flat;
}

// Pull the action signals out of one compacted assistant/tool message:
//   <click target="保存"/>  ->  click(保存)
//   "文本..."               ->  first short line
void collectSignals(const ChatMessage& msg, std::vector<std::string>& out) {
    if (msg.role != "assistant" && msg.role != "tool") return;
    const std::string& t = msg.text;
    size_t i = 0;
    bool anyTag = false;
    while (i < t.size()) {
        size_t lt = t.find('<', i);
        if (lt == std::string::npos) break;
        size_t p = lt + 1;
        // Tag name: letters, digits, '_', '-'.
        size_t nameStart = p;
        while (p < t.size()) {
            unsigned char c = (unsigned char)t[p];
            bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                      c == '_' || c == '-';
            if (!ok) break;
            p++;
        }
        if (p == nameStart || p >= t.size()) { i = lt + 1; continue; }
        std::string name = toLower(t.substr(nameStart, p - nameStart));
        size_t close = t.find('>', p);
        if (close == std::string::npos) { i = lt + 1; continue; }
        std::string attrs = t.substr(p, close - p);
        // Grab a short target for the signal; fall back to the bare tool name.
        std::string target;
        for (const char* key : {"target=", "text=", "name=", "to="}) {
            size_t k = toLower(attrs).find(key);
            if (k == std::string::npos) continue;
            size_t v = k + strlen(key);
            if (v >= attrs.size()) continue;
            char quote = attrs[v];
            if (quote == '"' || quote == '\'') {
                size_t e = attrs.find(quote, v + 1);
                if (e != std::string::npos) target = attrs.substr(v + 1, e - v - 1);
            } else {
                size_t e = attrs.find_first_of(" \t/>", v);
                target = attrs.substr(v, e == std::string::npos ? e : e - v);
            }
            if (!target.empty()) break;
        }
        std::string sig = name;
        if (!target.empty()) {
            target = shortLine(target, 24);
            if (!target.empty()) sig += "(" + target + ")";
        }
        out.push_back(sig);
        anyTag = true;
        i = close + 1;
    }
    if (!anyTag) {
        std::string line = shortLine(t, 60);
        if (!line.empty()) out.push_back(line);
    }
}

std::string buildSummaryText(const std::vector<ChatMessage>& removed, int compactedRounds) {
    std::vector<std::string> signals;
    for (const auto& m : removed) collectSignals(m, signals);
    // Keep the summary short and readable: newest 8 signals describe where we are.
    if (signals.size() > 8) signals.erase(signals.begin(), signals.end() - 8);
    std::string joined;
    for (size_t i = 0; i < signals.size(); i++) {
        if (i) joined += " -> ";
        joined += signals[i];
    }
    if (joined.size() > 320) joined = utf8Truncate(joined, 320) + " ...";
    std::ostringstream os;
    os << "（历史压缩摘要 #" << (compactedRounds + 1) << "，最近的历史片段，结果未经验证。";
    if (!joined.empty()) os << "记录: " << joined << "。";
    os << "历史不代表当前屏幕状态。）";
    return os.str();
}

}  // namespace

// ------------------------------ token estimation ------------------------------
int estimateTokens(const std::string& text) {
    if (text.empty()) return 0;
    size_t ascii = 0, wide = 0;
    for (size_t i = 0; i < text.size();) {
        unsigned char c = (unsigned char)text[i];
        if (c < 0x80) {
            ascii++;
            i++;
            continue;
        }
        // Non-ASCII codepoint: 2/3/4 byte UTF-8 sequences count as CJK-ish text.
        size_t len = (c < 0xE0) ? 2 : (c < 0xF0 ? 3 : 4);
        wide++;
        i += len;
        if (i > text.size()) break;
    }
    double tokens = (double)ascii / 4.0 + (double)wide / 1.5;
    int n = (int)(tokens + 0.999);  // ceil so tiny strings still cost 1 token
    return n < 1 ? 1 : n;
}

int estimateTokens(const std::vector<ChatMessage>& messages) {
    long total = 0;
    for (auto& m : messages) {
        total += estimateTokens(m.text);
        if (!m.imageBase64.empty()) total += kImageTokens;
        total += static_cast<long>(m.images.size()) * kImageTokens;
    }
    return (int)total;
}

// ------------------------------ conversation ------------------------------
Conversation::Conversation() : budget_(12000) {}

void Conversation::setSystemPrompt(const std::string& prompt) {
    if (!messages_.empty() && messages_[0].role == "system") {
        messages_[0].text = prompt;
        messages_[0].keepAlways = true;
        return;
    }
    ChatMessage sys("system", prompt);
    sys.keepAlways = true;
    messages_.insert(messages_.begin(), sys);
}

void Conversation::addUser(const std::string& text, const std::string& imageBase64) {
    ChatMessage m("user", text);
    m.imageBase64 = imageBase64;
    // The first user turn is the task goal: never compact it away.
    bool hasUser = false;
    for (auto& old : messages_)
        if (old.role == "user" && old.keepAlways) hasUser = true;
    if (!hasUser) m.keepAlways = true;
    messages_.push_back(std::move(m));
}

void Conversation::addAssistant(const std::string& text) {
    messages_.push_back(ChatMessage("assistant", text));
}

void Conversation::addTool(const std::string& text) {
    messages_.push_back(ChatMessage("tool", text));
}

bool Conversation::compactIfNeeded() {
    if (budget_ <= 0) return false;
    if (estimateTokens(messages_) <= budget_) return false;

    const size_t n = messages_.size();
    std::vector<ChatMessage> pinned;
    std::vector<ChatMessage> evidence;
    size_t oldDigest = n;
    for (size_t i = 0; i < n; ++i) {
        const auto& msg = messages_[i];
        if (msg.keepAlways) pinned.push_back(msg);
        else if (msg.historyDigest) oldDigest = i;
        else evidence.push_back(msg);
    }
    if (estimateTokens(pinned) > budget_) {
        for (auto& msg : pinned) {
            msg.imageBase64.clear();
            msg.images.clear();
        }
        if (estimateTokens(pinned) > budget_) return false;
    }
    const size_t tailLimit = std::min<size_t>(evidence.size(), 6);
    std::vector<ChatMessage> out;
    size_t evicted = 0;
    for (size_t tailCount = tailLimit;; --tailCount) {
        out = pinned;
        const size_t cut = evidence.size() - tailCount;
        evicted = cut;
        if (cut > 0) {
            // The digest is replaceable evidence, not another pinned instruction.
            const size_t start = cut > 8 ? cut - 8 : 0;
            std::vector<ChatMessage> sample(evidence.begin() + start, evidence.begin() + cut);
            ChatMessage digest("assistant", buildSummaryText(sample, compactCount_));
            digest.historyDigest = true;
            if (tailCount > 0 || estimateTokens(out) + estimateTokens(digest.text) <= budget_)
                out.push_back(std::move(digest));
        } else if (oldDigest != n) {
            out.push_back(messages_[oldDigest]);
        }
        out.insert(out.end(), evidence.begin() + cut, evidence.end());
        if (estimateTokens(out) <= budget_) break;
        if (tailCount == 0) {
            out = pinned;
            break;
        }
    }
    if (archive_ && evicted > 0) {
        std::vector<HistoryRecord> records;
        records.reserve(evicted);
        for (size_t i = 0; i < evicted; ++i) {
            if (!evidence[i].text.empty()) records.push_back({0, evidence[i].role, evidence[i].text});
        }
        if (!archive_->append(records)) archiveError_ = archive_->error();
    }
    messages_ = std::move(out);
    compactCount_++;
    return true;
}

void Conversation::clearKeepingSystem() {
    std::vector<ChatMessage> kept;
    for (auto& m : messages_)
        if (m.role == "system") kept.push_back(m);
    messages_ = std::move(kept);
}

void Conversation::dropOldImages(int keepNewest) {
    if (keepNewest < 0) keepNewest = 0;
    int kept = 0;
    for (auto it = messages_.rbegin(); it != messages_.rend(); ++it) {
        if (it->imageBase64.empty() && it->images.empty()) continue;
        if (kept < keepNewest) {
            kept++;
            continue;
        }
        it->imageBase64.clear();
        it->images.clear();
    }
}

std::string Conversation::dumpForLog() const {
    std::ostringstream os;
    os << "== conversation: " << messages_.size() << " msgs, ~" << estimateTokens(messages_)
       << " tokens (budget " << budget_ << ", compactions " << compactCount_ << ") ==\n";
    for (size_t i = 0; i < messages_.size(); i++) {
        const ChatMessage& m = messages_[i];
        os << "[" << i << "] " << (m.role.empty() ? "?" : m.role) << " ~" << estimateTokens(m.text)
           << "t";
        if (m.keepAlways) os << " *keep";
        if (!m.imageBase64.empty()) os << " [image " << (m.imageBase64.size() / 1024) << "KB]";
        if (!m.images.empty()) {
            size_t bytes = 0;
            for (const auto& img : m.images) bytes += img.base64.size();
            os << " [images " << m.images.size() << " " << (bytes / 1024) << "KB]";
        }
        os << "\n    ";
        std::string text = m.text;
        if (text.size() > 600) text = utf8Truncate(text, 600);
        text = replaceAll(text, "\n", "\n    ");
        os << text << "\n";
    }
    return os.str();
}

}  // namespace pc
