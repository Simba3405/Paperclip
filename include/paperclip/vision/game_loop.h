// paperclip/include/paperclip/vision/game_loop.h
// Fast perception-action loop for games / long serial tasks.
//
// The LLM plans at ~1 step/second, which cannot drive a real-time game. This
// loop runs LOCALLY at 30-60 fps: capture a screen region, match learned
// templates (or react to motion), and inject input immediately. The model only
// decides the policy (which templates to learn, which rules to arm) and can be
// consulted again later; reaction latency is bounded by capture+match, not by
// the network.
#pragma once

#include <functional>
#include <string>
#include <vector>

#include "paperclip/vision/capture.h"
#include "paperclip/vision/image.h"
#include "paperclip/vision/motion.h"

namespace pc {

// A template is a small picture (button/icon/monster/...) learned from the
// screen once and matched every frame afterwards.
struct GameTemplate {
    std::string name;
    Image image;          // BGRA8 or GRAY8 crop
    RectI sourceRect;     // where it was captured (screen coords)
    double threshold = 0.82;
};

// A rule ties a visual trigger to an input action.
struct GameRule {
    std::string name;
    std::string templateName;     // empty => motion rule (uses minMotion)
    double threshold = 0.82;
    RectI searchRegion;           // screen coords; empty => whole loop region

    enum class ActionKind { Click, KeyPress, KeyDown, KeyUp, None };
    ActionKind action = ActionKind::Click;
    std::string key;              // for key actions ("w", "space", "ctrl+c")
    int offsetX = 0;              // click offset from the match center
    int offsetY = 0;
    int cooldownMs = 250;         // minimum interval between two triggers
    double minMotion = 0.0;       // motion-rule threshold (changed ratio, 0..1)
    int maxTriggers = 0;          // 0 = unlimited
    int minDelayMs = 0;           // wait before the action (e.g. after a transition)
};

// Everything the model has learned/armed so far for this agent run.
struct GameState {
    std::vector<GameTemplate> templates;
    std::vector<GameRule> rules;
};

struct GameEvent {
    double tMs = 0;
    std::string rule;
    std::string templateName;
    float score = 0;
    PointI screenPoint;
    std::string action;
    bool dryRun = false;
};

struct GameLoopConfig {
    RectI region;                 // screen region to watch (empty = whole screen)
    double fps = 30.0;
    double maxSeconds = 10.0;
    int maxActions = 0;           // 0 = unlimited
    bool dryRun = false;
    bool stopOnSceneChange = false;
    bool releaseKeysOnExit = true;   // release keys held by KeyDown rules
};

struct GameLoopStats {
    bool ok = false;
    std::string error;
    int frames = 0;
    double actualFps = 0;
    double avgLoopMs = 0;
    double avgCaptureMs = 0;
    double avgMatchMs = 0;
    double avgActionMs = 0;
    int actions = 0;
    int matches = 0;
    int sceneChanges = 0;
    double firstActionMs = -1;
    std::vector<GameEvent> events;
    std::string summary() const;
};

// The loop itself. Register templates + rules once, then run() it for N seconds.
class GameLoop {
public:
    GameLoop();
    ~GameLoop();

    void clearTemplates();
    bool addTemplate(const GameTemplate& tmpl);
    bool removeTemplate(const std::string& name);
    const std::vector<GameTemplate>& templates() const;

    void clearRules();
    void addRule(const GameRule& rule);
    const std::vector<GameRule>& rules() const;

    // Production path: captures with the given ScreenCapture.
    GameLoopStats run(ScreenCapture* capture, const GameLoopConfig& config);
    // Test path: caller supplies frames (return false to stop).
    GameLoopStats runWithFrames(const std::function<bool(Frame&, int frameIndex)>& producer,
                                const GameLoopConfig& config);

private:
    struct Impl;
    Impl* impl_;
};

}  // namespace pc
