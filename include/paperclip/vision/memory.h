// paperclip/include/paperclip/vision/memory.h
// Local persistence (SQLite) for two things:
//   1. Grounding memory  - which element a query resolved to in which app, and
//      whether the action succeeded. Turns repeated tasks into high-confidence
//      lookups instead of re-scoring from scratch.
//   2. Macros            - recorded action sequences for serial tasks (repetitive
//      UI flows, game routines) that can be replayed deterministically.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "paperclip/vision/elements.h"

namespace pc {

struct MemoryHint {
    int elementId = -1;         // matching element in the current snapshot, -1 if gone
    std::string elementText;
    std::string automationId;
    Role role = Role::Unknown;
    RectI relBounds;            // relative to foreground window
    uint64_t appearanceHash = 0;
    int successes = 0;
    int failures = 0;
    double lastUsedMs = 0;
    double confidence() const;  // Laplace smoothed success rate
};

struct MacroEvent {
    enum Type : int { MouseMove = 0, MouseDown = 1, MouseUp = 2, Wheel = 3, KeyDown = 4, KeyUp = 5, Wait = 6, TypeText = 7 };
    double tMs = 0;
    int type = MouseMove;
    int x = 0, y = 0;           // screen coordinates
    int button = 0;             // 0 left, 1 right, 2 middle
    int keyCode = 0;            // virtual key code
    int wheelDelta = 0;
    std::string text;
};

struct MacroCheckpoint {
    double tMs = 0;
    std::string name;
    // Optional visual assertion: template hash of a region at record time.
    RectI region;
    uint64_t expectedHash = 0;
};

struct Macro {
    std::string name;
    std::string appContext;      // process/window title at record time
    double durationMs = 0;
    uint64_t createdMs = 0;
    std::vector<MacroEvent> events;
    std::vector<MacroCheckpoint> checkpoints;
    std::string toJson() const;
    static Macro fromJson(const std::string& json);
};

class Memory {
public:
    Memory();
    ~Memory();
    Memory(const Memory&) = delete;
    Memory& operator=(const Memory&) = delete;

    // dbPath e.g. "UserData/paperclip.db"; ":memory:" for tests.
    bool initialize(const std::string& dbPath);
    void shutdown();
    bool ready() const { return ready_; }

    // ---- grounding memory ----
    void recordAttempt(const std::string& appContext, const std::string& query,
                       const Element& element, bool success, const RectI& windowBounds);
    std::vector<MemoryHint> lookup(const std::string& appContext, const std::string& query,
                                   int maxResults = 8) const;
    // Feedback for "the element I clicked was the right/wrong one".
    void feedback(const std::string& appContext, const std::string& query,
                  const Element& element, bool success);
    void clearGrounding(const std::string& appContext = "");

    // ---- macros (serial tasks / game routines) ----
    void saveMacro(const Macro& macro);
    bool loadMacro(const std::string& name, Macro& out) const;
    std::vector<std::string> listMacros() const;
    void deleteMacro(const std::string& name);
    // Record the outcome of a replay attempt for strategy selection.
    void recordMacroOutcome(const std::string& name, bool success, double durationMs);

    // ---- stats / tooling ----
    std::string statsJson() const;
    int entryCount() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool ready_ = false;
};

}  // namespace pc
