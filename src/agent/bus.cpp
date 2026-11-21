// paperclip/src/agent/bus.cpp
// Inter-agent communication: inboxes, broadcast, shared blackboard, traffic log.
#include "paperclip/agent/bus.h"

#include <algorithm>

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"

namespace pc {

namespace {
constexpr size_t kLogCapacity = 200;
const char* kBroadcastInbox = "";  // seed queue used before any inbox exists
}  // namespace

void AgentBus::appendLogLocked(BusMessage msg) {
    log_.push_back(std::move(msg));
    if (log_.size() > kLogCapacity) log_.erase(log_.begin(), log_.end() - (long)kLogCapacity);
}

void AgentBus::send(const std::string& from, const std::string& to, const std::string& text) {
    BusMessage m;
    m.from = from;
    m.to = to;
    m.text = text;
    m.tMs = nowMs();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!to.empty()) {
        inboxes_[to].push_back(m);
    } else {
        // Broadcast: drop a copy into every known inbox so each teammate sees it
        // once. If nobody has registered yet, keep one seed copy.
        bool delivered = false;
        for (auto& kv : inboxes_) {
            if (kv.first.empty()) continue;
            kv.second.push_back(m);
            delivered = true;
        }
        if (!delivered) inboxes_[kBroadcastInbox].push_back(m);
    }
    appendLogLocked(std::move(m));
    PC_LOGD("agent", "bus %s -> %s: %s", from.c_str(), to.empty() ? "(broadcast)" : to.c_str(),
            text.c_str());
}

void AgentBus::broadcast(const std::string& from, const std::string& text) { send(from, "", text); }

void AgentBus::logEvent(const std::string& from, const std::string& to, const std::string& text) {
    BusMessage m;
    m.from = from;
    m.to = to;
    m.text = text;
    m.tMs = nowMs();
    std::lock_guard<std::mutex> lock(mutex_);
    appendLogLocked(std::move(m));
}

std::vector<BusMessage> AgentBus::take(const std::string& agent, int maxMessages) {
    std::vector<BusMessage> out;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = inboxes_.find(agent);
    if (it == inboxes_.end()) {
        inboxes_[agent];  // register this agent so future broadcasts reach it
        return out;
    }
    std::vector<BusMessage>& box = it->second;
    // A broadcast that arrived before this agent existed is kept in the seed queue.
    auto seed = inboxes_.find(kBroadcastInbox);
    if (seed != inboxes_.end() && !seed->second.empty() && agent != kBroadcastInbox) {
        for (auto& m : seed->second) box.push_back(m);
        seed->second.clear();
    }
    if (maxMessages <= 0) return out;
    const size_t count = std::min<size_t>((size_t)maxMessages, box.size());
    out.assign(box.begin(), box.begin() + (long)count);
    box.erase(box.begin(), box.begin() + (long)count);
    return out;
}

size_t AgentBus::pending(const std::string& agent) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = inboxes_.find(agent);
    size_t n = it == inboxes_.end() ? 0 : it->second.size();
    auto seed = inboxes_.find(kBroadcastInbox);
    if (seed != inboxes_.end() && agent != kBroadcastInbox) n += seed->second.size();
    return n;
}

void AgentBus::boardSet(const std::string& key, const std::string& value,
                        const std::string& owner) {
    if (key.empty()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    BoardEntry& e = board_[key];
    e.key = key;
    e.value = value;
    e.owner = owner;
    e.updatedMs = nowMs();
    // Blackboard writes are team traffic too: the Studio Team panel shows them.
    BusMessage m;
    m.from = owner.empty() ? "board" : owner;
    m.to = "board";
    m.text = "[board] " + key + " = " + value;
    m.tMs = e.updatedMs;
    appendLogLocked(std::move(m));
    PC_LOGD("agent", "board %s = %s (by %s)", key.c_str(), value.c_str(), owner.c_str());
}

bool AgentBus::boardGet(const std::string& key, std::string* value, std::string* owner) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = board_.find(key);
    if (it == board_.end()) return false;
    if (value) *value = it->second.value;
    if (owner) *owner = it->second.owner;
    return true;
}

std::vector<BoardEntry> AgentBus::boardList() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<BoardEntry> out;
    out.reserve(board_.size());
    for (auto& kv : board_) out.push_back(kv.second);
    return out;
}

bool AgentBus::boardDelete(const std::string& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool erased = board_.erase(key) > 0;
    if (erased) {
        BusMessage m;
        m.from = "board";
        m.to = "board";
        m.text = "[board] 删除 " + key;
        m.tMs = nowMs();
        appendLogLocked(std::move(m));
    }
    return erased;
}

std::vector<BusMessage> AgentBus::log(int maxLines) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<BusMessage> out;
    if (maxLines <= 0) maxLines = 40;
    const size_t count = std::min<size_t>((size_t)maxLines, log_.size());
    out.assign(log_.end() - (long)count, log_.end());
    return out;
}

void AgentBus::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    inboxes_.clear();
    board_.clear();
    log_.clear();
}

}  // namespace pc
