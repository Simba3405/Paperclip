// paperclip/src/vision/game_loop.cpp
// Fast local perception-action loop (games / long serial tasks).
#include "paperclip/vision/game_loop.h"

#include <windows.h>
#include <timeapi.h>   // timeBeginPeriod: accurate 30/60fps pacing

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "paperclip/platform/input.h"
#include "paperclip/platform/screen.h"
#include "paperclip/vision/capture.h"
#include "paperclip/vision/cv.h"

namespace pc {
namespace {

double nowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

void sleepMs(double ms) {
    if (ms <= 0) return;
    std::this_thread::sleep_for(std::chrono::microseconds((long long)(ms * 1000.0)));
}

const char* actionName(GameRule::ActionKind k) {
    switch (k) {
        case GameRule::ActionKind::Click: return "click";
        case GameRule::ActionKind::KeyPress: return "keypress";
        case GameRule::ActionKind::KeyDown: return "keydown";
        case GameRule::ActionKind::KeyUp: return "keyup";
        default: return "none";
    }
}

int vkOf(const std::string& key) {
    if (key.empty()) return 0;
    // Accept "w", "space", "enter", "f5", "ctrl+a" style first token.
    std::string first = key;
    const size_t plus = first.find('+');
    if (plus != std::string::npos) first = first.substr(plus + 1);
    return platform::vkFromName(first);
}

}  // namespace

struct GameLoop::Impl {
    std::vector<GameTemplate> templates;
    std::vector<GameRule> rules;
};

GameLoop::GameLoop() : impl_(new Impl) {}
GameLoop::~GameLoop() { delete impl_; }

void GameLoop::clearTemplates() { impl_->templates.clear(); }

bool GameLoop::addTemplate(const GameTemplate& tmpl) {
    if (tmpl.name.empty() || tmpl.image.empty()) return false;
    for (auto& existing : impl_->templates) {
        if (existing.name == tmpl.name) {
            existing = tmpl;
            return true;
        }
    }
    impl_->templates.push_back(tmpl);
    return true;
}

bool GameLoop::removeTemplate(const std::string& name) {
    for (auto it = impl_->templates.begin(); it != impl_->templates.end(); ++it) {
        if (it->name == name) {
            impl_->templates.erase(it);
            return true;
        }
    }
    return false;
}

const std::vector<GameTemplate>& GameLoop::templates() const { return impl_->templates; }
void GameLoop::clearRules() { impl_->rules.clear(); }
void GameLoop::addRule(const GameRule& rule) { impl_->rules.push_back(rule); }
const std::vector<GameRule>& GameLoop::rules() const { return impl_->rules; }

std::string GameLoopStats::summary() const {
    char buf[512];
    snprintf(buf, sizeof(buf),
             "本地实时环：%d 帧 / %.1f fps / 动作 %d 次 / 命中 %d 次 / 平均每帧 %.1fms（采集 %.1fms 匹配 "
             "%.1fms 动作 %.1fms）%s",
             frames, actualFps, actions, matches, avgLoopMs, avgCaptureMs, avgMatchMs, avgActionMs,
             firstActionMs >= 0 ? (" / 首次反应 " + std::to_string((int)firstActionMs) + "ms").c_str() : "");
    return buf;
}

GameLoopStats GameLoop::run(ScreenCapture* capture, const GameLoopConfig& config) {
    if (!capture || !capture->ready()) {
        GameLoopStats st;
        st.error = "屏幕采集不可用";
        return st;
    }
    GameLoopConfig cfg = config;
    Frame last;
    return runWithFrames(
        [&](Frame& out, int) {
            bool ok = cfg.region.empty() ? capture->grab(out, 0)
                                         : capture->grabRegion(out, cfg.region, 0);
            if (ok && !out.image.empty()) {
                last = out;
                return true;
            }
            // Never stall the loop on a missed frame: reuse the previous one.
            if (!last.image.empty()) {
                out = last;
                return true;
            }
            return false;
        },
        cfg);
}

GameLoopStats GameLoop::runWithFrames(const std::function<bool(Frame&, int)>& producer,
                                      const GameLoopConfig& config) {
    GameLoopStats st;
    if (!producer) {
        st.error = "没有帧来源";
        return st;
    }
    const bool dry = config.dryRun || platform::InputGuard::dryRun();
    const double start = nowMs();
    const double deadline = start + std::max(0.1, config.maxSeconds) * 1000.0;
    const double frameBudget = 1000.0 / std::max(1.0, std::min(240.0, config.fps));

    std::map<std::string, double> lastTriggerMs;
    std::map<std::string, int> triggerCount;
    std::set<int> heldKeys;
    std::vector<double> captureTimes, matchTimes, actionTimes, workTimes;
    double firstAction = -1;
    int sceneChanges = 0;

    motion::MotionAnalyzer motion;
    motion::MotionConfig mcfg;
    mcfg.minRegionArea = 32;

    // Raise the timer resolution so a 30/60fps pacing sleep is accurate
    // (default Windows granularity is ~15.6ms, which would cap us at ~32fps).
    const bool timerRaised = timeBeginPeriod(1) == TIMERR_NOERROR;

    // Large frames are matched at half resolution: a 64x64 needle over 1920x1080
    // costs ~13ms at full res but ~4ms at half res, and the coarse-to-fine NCC
    // refinement keeps the score/position precise enough for clicking.
    double matchScale = 1.0;
    Image matchHaystack;
    std::map<std::string, Image> scaledNeedles;
    bool scaleDecided = false;

    int frameIndex = 0;
    double lastLoopMs = 0;
    while (nowMs() < deadline) {
        const double frameStart = nowMs();
        Frame frame;
        if (!producer(frame, frameIndex)) break;
        if (frame.image.empty()) break;
        ++frameIndex;

        // ---- 1. capture timing (producer is the capture here) ----
        captureTimes.push_back(nowMs() - frameStart);

        // ---- 2. motion (cheap: diff of consecutive frames) ----
        motion.setConfig(mcfg);
        motion::MotionFrame mf = motion.analyze(frame.image, frameStart - start);

        // ---- 3. match each template at most once per frame ----
        if (!scaleDecided) {
            matchScale = (frame.image.width() > 480 || frame.image.height() > 360) ? 0.5 : 1.0;
            for (const auto& tmpl : impl_->templates) {
                scaledNeedles[tmpl.name] =
                    matchScale < 0.999 ? tmpl.image.scaledToWidth(std::max(8, (int)(tmpl.image.width() * matchScale)))
                                       : tmpl.image;
            }
            scaleDecided = true;
        }
        matchHaystack = matchScale < 0.999
                            ? frame.image.scaledToWidth(std::max(64, (int)(frame.image.width() * matchScale)))
                            : frame.image;
        const double matchStart = nowMs();
        struct Hit {
            bool found = false;
            float score = 0;
            RectI box;
        };
        std::map<std::string, Hit> hits;
        for (const auto& tmpl : impl_->templates) {
            Hit hit;
            auto needleIt = scaledNeedles.find(tmpl.name);
            if (needleIt == scaledNeedles.end() || needleIt->second.empty()) continue;
            const Image& needle = needleIt->second;
            for (const auto& rule : impl_->rules) {
                if (rule.templateName != tmpl.name) continue;
                RectI roi;
                if (!rule.searchRegion.empty()) {
                    roi = RectI(rule.searchRegion.x - frame.screenOrigin.x,
                                rule.searchRegion.y - frame.screenOrigin.y, rule.searchRegion.w,
                                rule.searchRegion.h);
                    roi = roi.intersect(frame.image.bounds());
                    if (roi.empty()) continue;
                    if (matchScale < 0.999) {
                        roi = RectI((int)(roi.x * matchScale), (int)(roi.y * matchScale),
                                    std::max(8, (int)(roi.w * matchScale)),
                                    std::max(8, (int)(roi.h * matchScale)));
                    }
                }
                const double minScore = std::max(0.3, std::min(rule.threshold, tmpl.threshold) - 0.15);
                auto matches = cv::matchTemplate(matchHaystack, needle, minScore, 4, roi);
                if (matches.empty()) continue;
                const auto& best = matches[0];
                RectI box = best.box;
                if (matchScale < 0.999) {
                    box = RectI((int)(box.x / matchScale), (int)(box.y / matchScale),
                                std::max(1, (int)(box.w / matchScale)),
                                std::max(1, (int)(box.h / matchScale)));
                }
                if (!hit.found || best.score > hit.score) {
                    hit.found = true;
                    hit.score = best.score;
                    hit.box = box;
                }
            }
            hits[tmpl.name] = hit;
        }
        const double matchMs = nowMs() - matchStart;
        matchTimes.push_back(matchMs);

        // ---- 4. evaluate rules and act immediately ----
        for (const auto& rule : impl_->rules) {
            if (rule.action == GameRule::ActionKind::None) continue;
            if (rule.maxTriggers > 0 && triggerCount[rule.name] >= rule.maxTriggers) continue;
            const double last = lastTriggerMs.count(rule.name) ? lastTriggerMs[rule.name] : -1e9;
            if (nowMs() - last < rule.cooldownMs) continue;

            Hit hit;
            bool triggered = false;
            if (rule.templateName.empty()) {
                if (rule.minMotion > 0 && mf.changedRatio >= rule.minMotion) triggered = true;
            } else {
                auto it = hits.find(rule.templateName);
                if (it != hits.end() && it->second.found && it->second.score >= rule.threshold) {
                    hit = it->second;
                    triggered = true;
                }
            }
            if (!triggered) continue;
            if (rule.minDelayMs > 0) sleepMs(rule.minDelayMs);

            GameEvent ev;
            ev.tMs = nowMs() - start;
            ev.rule = rule.name;
            ev.templateName = rule.templateName;
            ev.score = hit.score;
            ev.action = actionName(rule.action);
            ev.dryRun = dry;
            if (rule.templateName.empty()) {
                ev.screenPoint = PointI(frame.screenOrigin.x + frame.image.width() / 2,
                                        frame.screenOrigin.y + frame.image.height() / 2);
            } else {
                const PointI center(hit.box.x + hit.box.w / 2, hit.box.y + hit.box.h / 2);
                const PointI screen = frame.toScreen(center);
                ev.screenPoint = PointI(screen.x + rule.offsetX, screen.y + rule.offsetY);
            }

            const double actionStart = nowMs();
            if (!dry) {
                switch (rule.action) {
                    case GameRule::ActionKind::Click:
                        platform::mouseClickSmooth(ev.screenPoint.x, ev.screenPoint.y,
                                                   platform::MouseButton::Left, 1, 0);
                        break;
                    case GameRule::ActionKind::KeyPress:
                        platform::keyPressCombo(rule.key);
                        break;
                    case GameRule::ActionKind::KeyDown: {
                        const int vk = vkOf(rule.key);
                        if (vk > 0) {
                            platform::keyDownVirtual(vk);
                            heldKeys.insert(vk);
                        }
                        break;
                    }
                    case GameRule::ActionKind::KeyUp: {
                        const int vk = vkOf(rule.key);
                        if (vk > 0) platform::keyUpVirtual(vk);
                        break;
                    }
                    default: break;
                }
            }
            const double actionMs = nowMs() - actionStart;
            actionTimes.push_back(actionMs);
            if (rule.templateName.empty()) ++st.matches;
            else ++st.matches;
            ++st.actions;
            if (firstAction < 0) firstAction = ev.tMs;
            lastTriggerMs[rule.name] = nowMs();
            ++triggerCount[rule.name];
            st.events.push_back(ev);
            if (st.events.size() > 200) st.events.erase(st.events.begin());
            if (config.maxActions > 0 && st.actions >= config.maxActions) break;
        }

        if (mf.sceneChanged) {
            ++sceneChanges;
            if (config.stopOnSceneChange) break;
        }
        if (config.maxActions > 0 && st.actions >= config.maxActions) break;

        st.frames = frameIndex;
        // ---- 5. pace to the requested fps (work time excludes the sleep) ----
        const double workMs = nowMs() - frameStart;
        lastLoopMs = workMs;
        workTimes.push_back(workMs);
        if (workMs < frameBudget) sleepMs(frameBudget - workMs);
    }

    if (config.releaseKeysOnExit && !dry) {
        for (int vk : heldKeys) platform::keyUpVirtual(vk);
    }

    st.ok = st.frames > 0;
    st.sceneChanges = sceneChanges;
    st.firstActionMs = firstAction;
    double workSum = 0;
    for (double w : workTimes) workSum += w;
    st.avgLoopMs = workTimes.empty() ? 0.0 : workSum / (double)workTimes.size();
    if (timerRaised) timeEndPeriod(1);
    auto avg = [](const std::vector<double>& v) {
        if (v.empty()) return 0.0;
        double sum = 0;
        for (double x : v) sum += x;
        return sum / (double)v.size();
    };
    st.avgCaptureMs = avg(captureTimes);
    st.avgMatchMs = avg(matchTimes);
    st.avgActionMs = avg(actionTimes);
    const double elapsed = (nowMs() - start) / 1000.0;
    st.actualFps = elapsed > 0 ? (double)st.frames / elapsed : 0.0;
    (void)lastLoopMs;
    if (!st.ok) st.error = "没有采到帧";
    return st;
}

}  // namespace pc
