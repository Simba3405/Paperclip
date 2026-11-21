// paperclip/include/paperclip/agent/bus.h
// Inter-agent communication for a team of Paperclip agents.
//
// Why: a single agent cannot both watch the whole screen and act at game speed.
// The Lead plans; sub-agents each own one concern (recon / CAPTCHA reading /
// combat / movement / weapons) and talk to each other through this bus:
//   - send/broadcast: direct messages or team announcements
//   - take: drain my inbox when I start a step
//   - boardSet/boardGet: shared blackboard for findings ("enemy=骑士 @ (980,420)")
// Everything is thread-safe; the Studio renders log() as the team conversation.
#pragma once

#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace pc {

struct BusMessage {
    std::string from;
    std::string to;      // empty = broadcast
    std::string text;
    double tMs = 0;
};

struct BoardEntry {
    std::string key;
    std::string value;
    std::string owner;
    double updatedMs = 0;
};

class AgentBus {
public:
    // Direct message (to = agent name) or team broadcast (to empty).
    void send(const std::string& from, const std::string& to, const std::string& text);
    void broadcast(const std::string& from, const std::string& text);

    // Drain up to maxMessages from an agent's inbox (oldest first).
    std::vector<BusMessage> take(const std::string& agent, int maxMessages = 20);
    size_t pending(const std::string& agent) const;

    // Shared blackboard ("recon.enemy", "captcha.answer", "plan.now").
    void boardSet(const std::string& key, const std::string& value, const std::string& owner);
    bool boardGet(const std::string& key, std::string* value, std::string* owner = nullptr) const;
    std::vector<BoardEntry> boardList() const;
    bool boardDelete(const std::string& key);

    // Append a team event to the traffic log without delivering it to any inbox
    // (spawn/delegate dispatch, agent reports). `to` conventions used by the UI:
    //   "board"  blackboard writes        "[team]"  team lifecycle events
    void logEvent(const std::string& from, const std::string& to, const std::string& text);

    // Recent traffic for the UI / reporting.
    std::vector<BusMessage> log(int maxLines = 40) const;
    void clear();

private:
    void appendLogLocked(BusMessage msg);   // caller holds mutex_

    mutable std::mutex mutex_;
    std::map<std::string, std::vector<BusMessage>> inboxes_;
    std::map<std::string, BoardEntry> board_;
    std::vector<BusMessage> log_;
};

}  // namespace pc
