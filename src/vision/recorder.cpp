// paperclip/src/vision/recorder.cpp
// Input recorder / replay for serial tasks (repetitive UI flows, game routines).
//
// Recording deliberately uses polling (GetCursorPos + GetAsyncKeyState) instead
// of a low level hook: a hook can stall the whole desktop when the recording
// thread is slow, and this module is also used while the agent is driving the
// machine. The trade-offs of polling are documented where they matter:
//   * auto-repeated keys are not re-recorded (a key that stays down is one char)
//   * mouse wheel changes are not observable -> Wheel events are replayed but
//     never recorded here (a stored macro can still contain them)
//   * fast taps shorter than the sample interval can be missed
//
// Replay uses platform::input (SendInput) and honours InputGuard::dryRun() and
// InputGuard::emergencyStop(). Nothing in this file touches the real desktop
// unless the caller enabled it (tests always set dry run).

#include "paperclip/vision/recorder.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/platform/input.h"
#include "paperclip/platform/screen.h"
#include "paperclip/vision/capture.h"
#include "paperclip/vision/cv.h"
#include "paperclip/vision/engine.h"

namespace pc {

namespace {

constexpr const char* kTag = "recorder";

// How far the cursor must move before another MouseMove is recorded.
constexpr int kMoveThresholdPx = 2;
// Typing pause that closes the current text run into one TypeText event.
constexpr double kTextPauseMs = 400.0;
// Hard stop for runaway recordings (about 40 minutes at 120 Hz worst case).
constexpr size_t kMaxRecordedEvents = 500000;
// A checkpoint whose hash similarity drops below this means the screen changed.
constexpr double kCheckpointMinSimilarity = 0.7;

bool keyHeld(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

bool isModifierVk(int vk) {
    switch (vk) {
        case VK_SHIFT:
        case VK_LSHIFT:
        case VK_RSHIFT:
        case VK_CONTROL:
        case VK_LCONTROL:
        case VK_RCONTROL:
        case VK_MENU:
        case VK_LMENU:
        case VK_RMENU:
        case VK_LWIN:
        case VK_RWIN:
            return true;
        default:
            return false;
    }
}

// Virtual keys we poll. Every key that is not in this list is invisible to the
// recorder by design (a full 0x08..0xFE sweep costs more and records noise).
// Left/right modifier variants are intentionally absent: VK_SHIFT / VK_CONTROL /
// VK_MENU already report either side, and polling both would duplicate events.
const std::vector<int>& scanKeyList() {
    static const std::vector<int> kKeys = [] {
        std::vector<int> v;
        v.reserve(160);
        for (int vk = '0'; vk <= '9'; vk++) v.push_back(vk);
        for (int vk = 'A'; vk <= 'Z'; vk++) v.push_back(vk);
        static const int kSpecial[] = {
            VK_SPACE,     VK_BACK,      VK_RETURN,   VK_TAB,      VK_ESCAPE,
            VK_SHIFT,     VK_CONTROL,   VK_MENU,     VK_LWIN,     VK_RWIN,
            VK_LEFT,      VK_UP,        VK_RIGHT,    VK_DOWN,
            VK_HOME,      VK_END,       VK_PRIOR,    VK_NEXT,     VK_INSERT,
            VK_DELETE,    VK_OEM_1,     VK_OEM_PLUS, VK_OEM_COMMA, VK_OEM_MINUS,
            VK_OEM_PERIOD, VK_OEM_2,    VK_OEM_3,    VK_OEM_4,    VK_OEM_5,
            VK_OEM_6,     VK_OEM_7,     VK_OEM_102,  VK_MULTIPLY, VK_ADD,
            VK_SEPARATOR, VK_SUBTRACT,  VK_DECIMAL,  VK_DIVIDE,
        };
        for (int vk : kSpecial) v.push_back(vk);
        for (int vk = VK_NUMPAD0; vk <= VK_NUMPAD9; vk++) v.push_back(vk);
        for (int vk = VK_F1; vk <= VK_F12; vk++) v.push_back(vk);
        return v;
    }();
    return kKeys;
}

// Translate a key press into the character the active layout would produce.
// CapsLock is intentionally not consulted (the spec wants it ignored), only
// Shift is forwarded, so text stays stable no matter what the lock state was.
std::string keyCharUtf8(int vk, bool shiftDown) {
    BYTE keyboardState[256] = {0};
    if (shiftDown) keyboardState[VK_SHIFT] = 0x80;
    wchar_t buffer[8] = {0};
    const UINT scanCode = MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_VSC);
    const int n = ToUnicodeEx((UINT)vk, scanCode, keyboardState, buffer, 8, 0, GetKeyboardLayout(0));
    if (n != 1) return std::string();  // dead key / no translation -> raw key events
    const wchar_t ch = buffer[0];
    if (ch < 0x20 || ch == 0x7F) return std::string();
    return wideToUtf8(std::wstring(1, ch));
}

// Same "title|process" identity the engine/resolver use for appContext.
std::string foregroundAppContext() {
    const platform::WindowInfo fg = platform::foregroundWindow();
    if (fg.title.empty() && fg.processName.empty()) return std::string();
    std::string context = fg.title;
    if (!fg.processName.empty()) {
        if (!context.empty()) context += "|";
        context += fg.processName;
    }
    return context;
}

platform::MouseButton buttonFor(int index) {
    switch (index) {
        case 1: return platform::MouseButton::Right;
        case 2: return platform::MouseButton::Middle;
        case 0:
        default: return platform::MouseButton::Left;
    }
}

enum class WaitResult { Reached, UserEscape, EmergencyStop };

// Sleep until an absolute deadline (from nowMs()), servicing the stop guards.
// Sleep granularity on Windows is ~1-15 ms, so short slices keep both the stop
// latency and the accumulated drift small.
WaitResult waitUntil(double deadlineMs, bool stopOnUserInput, double ignoreEscapeUntilMs) {
    for (;;) {
        if (platform::InputGuard::emergencyStop()) return WaitResult::EmergencyStop;
        const double now = nowMs();
        if (now >= deadlineMs) return WaitResult::Reached;
        // Simplified user-interrupt detection: Escape pressed by the human.
        // A real implementation needs a low level hook (injected moves would
        // otherwise look exactly like user input); see replay note below.
        if (stopOnUserInput && now >= ignoreEscapeUntilMs &&
            (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
            return WaitResult::UserEscape;
        }
        const double remain = deadlineMs - now;
        ::Sleep(remain >= 1.0 ? (DWORD)(remain > 10.0 ? 10.0 : remain) : 1);
    }
}

// Capture based checkpoint check. Returns true when the checkpoint passes *or*
// cannot be verified (no vision engine, no capture, region off screen): a replay
// must not fail just because verification is unavailable.
bool checkCheckpoint(VisionEngine* vision, const MacroCheckpoint& checkpoint, std::string& reason) {
    if (!vision) return true;
    if (checkpoint.expectedHash == 0) return true;  // nothing was recorded to compare
    ScreenCapture& capture = vision->capture();
    Frame frame;
    if (!capture.grab(frame, 0) || frame.image.empty()) return true;

    // checkpoint.region is in desktop coordinates, frame pixels are image local.
    const RectI imageRegion(checkpoint.region.x - frame.screenOrigin.x,
                            checkpoint.region.y - frame.screenOrigin.y, checkpoint.region.w,
                            checkpoint.region.h);
    const RectI valid = imageRegion.intersect(frame.image.bounds());
    if (valid.empty()) return true;

    const uint64_t hash = cv::regionHash(frame.image, valid);
    const double similarity = cv::hammingSimilarity(hash, checkpoint.expectedHash);
    if (similarity < kCheckpointMinSimilarity) {
        char text[192];
        snprintf(text, sizeof(text), "checkpoint '%s' mismatch (similarity %.2f)",
                 checkpoint.name.c_str(), similarity);
        reason = text;
        return false;
    }
    return true;
}

}  // namespace

// ===========================================================================
// Recorder
// ===========================================================================
struct Recorder::Impl {
    mutable std::mutex mutex;
    RecordOptions options;
    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<bool> stopRequested{false};
    std::atomic<double> elapsed{0.0};
    double startMs = 0.0;
    std::vector<MacroEvent> events;   // guarded by mutex

    void pushEvent(const MacroEvent& event) {
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back(event);
    }
    size_t eventCount() const {
        std::lock_guard<std::mutex> lock(mutex);
        return events.size();
    }
    void run();
};

void Recorder::Impl::run() {
    const RecordOptions opt = options;  // stable copy for this recording
    const double t0 = startMs;
    double interval = 1000.0 / (double)(opt.sampleHz > 0 ? opt.sampleHz : 1);
    if (interval < 4.0) interval = 4.0;

    const std::vector<int>& scanKeys = scanKeyList();
    const int mouseVk[3] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON};

    POINT cursor{0, 0};
    GetCursorPos(&cursor);
    POINT lastEmitted = cursor;
    bool haveLastEmitted = false;
    bool buttons[3] = {false, false, false};
    bool keysDown[256] = {false};
    bool rawKeyEmitted[256] = {false};  // key produced explicit KeyDown/KeyUp events
    std::string textBuffer;
    double lastCharAt = 0.0;
    size_t emitted = 0;

    auto addEvent = [&](const MacroEvent& event) {
        if (emitted >= kMaxRecordedEvents) return false;
        pushEvent(event);
        emitted++;
        return true;
    };
    auto pushMouse = [&](double t, int type, int x, int y, int button) {
        MacroEvent event;
        event.tMs = t;
        event.type = type;
        event.x = x;
        event.y = y;
        event.button = button;
        addEvent(event);
    };
    auto pushKey = [&](double t, int vk, bool down) {
        MacroEvent event;
        event.tMs = t;
        event.type = down ? MacroEvent::KeyDown : MacroEvent::KeyUp;
        event.keyCode = vk;
        addEvent(event);
    };
    auto flushText = [&](double t) {
        if (textBuffer.empty()) return;
        MacroEvent event;
        event.tMs = t;
        event.type = MacroEvent::TypeText;
        event.text = textBuffer;
        textBuffer.clear();
        addEvent(event);
    };

    double nextSample = t0 + interval;
    while (!stopRequested.load(std::memory_order_relaxed)) {
        const double now = nowMs();
        const double t = now - t0;
        elapsed.store(t, std::memory_order_relaxed);

        // Close a text run after a pause so replay keeps the human rhythm.
        if (!textBuffer.empty() && t - lastCharAt > kTextPauseMs) flushText(t);

        if (opt.captureMouse) {
            POINT p{0, 0};
            if (GetCursorPos(&p)) {
                cursor = p;
                if (!haveLastEmitted) {
                    lastEmitted = p;
                    haveLastEmitted = true;
                } else if (std::abs((int)p.x - (int)lastEmitted.x) > kMoveThresholdPx ||
                           std::abs((int)p.y - (int)lastEmitted.y) > kMoveThresholdPx) {
                    pushMouse(t, MacroEvent::MouseMove, (int)p.x, (int)p.y, 0);
                    lastEmitted = p;
                }
            }
            for (int b = 0; b < 3; b++) {
                const bool down = keyHeld(mouseVk[b]);
                if (down == buttons[b]) continue;
                buttons[b] = down;
                flushText(t);  // text typed before the click must stay before it
                pushMouse(t, down ? MacroEvent::MouseDown : MacroEvent::MouseUp, (int)cursor.x,
                          (int)cursor.y, b);
                lastEmitted = cursor;
                haveLastEmitted = true;
            }
        }

        if (opt.captureKeys) {
            const bool shiftDown = keyHeld(VK_SHIFT);
            const bool ctrlDown = keyHeld(VK_CONTROL) || keyHeld(VK_LCONTROL) ||
                                  keyHeld(VK_RCONTROL);
            const bool altDown = keyHeld(VK_MENU) || keyHeld(VK_LMENU) || keyHeld(VK_RMENU);
            const bool winDown = keyHeld(VK_LWIN) || keyHeld(VK_RWIN);
            const bool textAllowed = opt.captureText && !ctrlDown && !altDown && !winDown;

            for (int vk : scanKeys) {
                const bool down = keyHeld(vk);
                if (down == keysDown[vk]) continue;
                keysDown[vk] = down;

                if (isModifierVk(vk)) {
                    // Modifiers are always raw events (shortcuts, games). Shift alone
                    // does not break a text run because it only changes the case;
                    // Ctrl/Alt/Win end the run because the following keys become
                    // commands, not text.
                    if (down && vk != VK_SHIFT) flushText(t);
                    pushKey(t, vk, down);
                    rawKeyEmitted[vk] = true;
                    continue;
                }
                if (down) {
                    // Printable keys become TypeText instead of raw key events:
                    // replaying both would type every character twice, and unicode
                    // text survives layouts that VK injection would mangle.
                    std::string ch;
                    if (textAllowed) ch = keyCharUtf8(vk, shiftDown);
                    if (!ch.empty()) {
                        textBuffer += ch;
                        lastCharAt = t;
                        // Log the VK only, never the typed character (privacy).
                        PC_LOGT(kTag, "text key vk=%d buffered (%llu chars)", vk,
                                (unsigned long long)textBuffer.size());
                        continue;
                    }
                    flushText(t);
                    pushKey(t, vk, true);
                    rawKeyEmitted[vk] = true;
                } else if (rawKeyEmitted[vk]) {
                    pushKey(t, vk, false);
                    rawKeyEmitted[vk] = false;
                }
            }
        }

        // ---- pacing: sample on a fixed grid, wake up often enough to stop fast
        double wait = nextSample - nowMs();
        while (wait > 0.0 && !stopRequested.load(std::memory_order_relaxed)) {
            ::Sleep(wait >= 1.0 ? (DWORD)(wait > 10.0 ? 10.0 : wait) : 1);
            wait = nextSample - nowMs();
        }
        nextSample += interval;
        const double behind = nowMs() - nextSample;
        if (behind > 1000.0) nextSample = nowMs() + interval;  // never burst a backlog
        if (emitted >= kMaxRecordedEvents) {
            PC_LOGW(kTag, "event cap reached (%llu), stopping recording",
                    (unsigned long long)emitted);
            break;
        }
    }

    const double finalT = nowMs() - t0;
    flushText(finalT);
    elapsed.store(finalT, std::memory_order_relaxed);
    running.store(false, std::memory_order_release);
    PC_LOGI(kTag, "recording ended: %llu events in %.0f ms", (unsigned long long)eventCount(),
            finalT);
}

Recorder::Recorder() : impl_(new Impl()) {}

Recorder::~Recorder() {
    if (!impl_) return;
    impl_->stopRequested.store(true, std::memory_order_release);
    if (impl_->thread.joinable()) {
        if (impl_->thread.get_id() == std::this_thread::get_id()) {
            impl_->thread.detach();
        } else {
            impl_->thread.join();
        }
    }
}

bool Recorder::start(const RecordOptions& options) {
    if (!impl_) return false;
    if (impl_->running.load(std::memory_order_acquire)) {
        PC_LOGW(kTag, "start ignored: already recording");
        return false;
    }
    // A thread that stopped on its own (event cap) must be reaped before reuse.
    if (impl_->thread.joinable()) impl_->thread.join();

    RecordOptions opt = options;
    if (opt.sampleHz < 1) opt.sampleHz = 1;
    if (opt.sampleHz > 1000) opt.sampleHz = 1000;
    if (opt.name.empty()) opt.name = "macro";
    if (opt.appContext.empty()) opt.appContext = foregroundAppContext();

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->events.clear();
        impl_->events.reserve(4096);
    }
    impl_->options = opt;
    impl_->stopRequested.store(false, std::memory_order_release);
    impl_->elapsed.store(0.0, std::memory_order_release);
    impl_->startMs = nowMs();
    impl_->running.store(true, std::memory_order_release);

    Impl* impl = impl_.get();
    impl_->thread = std::thread([impl] { impl->run(); });

    PC_LOGI(kTag, "recording \"%s\" ctx=\"%s\" hz=%d mouse=%d keys=%d text=%d", opt.name.c_str(),
            opt.appContext.c_str(), opt.sampleHz, opt.captureMouse ? 1 : 0,
            opt.captureKeys ? 1 : 0, opt.captureText ? 1 : 0);
    return true;
}

Macro Recorder::stop() {
    Macro macro;
    if (!impl_) return macro;

    impl_->stopRequested.store(true, std::memory_order_release);
    if (impl_->thread.joinable()) {
        if (impl_->thread.get_id() == std::this_thread::get_id()) {
            // stop() from inside a recorder callback: cannot join ourselves.
            impl_->thread.detach();
        } else {
            impl_->thread.join();
        }
    }
    impl_->running.store(false, std::memory_order_release);

    std::lock_guard<std::mutex> lock(impl_->mutex);
    macro.name = impl_->options.name;
    macro.appContext = impl_->options.appContext;
    macro.durationMs = impl_->elapsed.load(std::memory_order_relaxed);
    macro.createdMs = (uint64_t)wallClockMs();
    macro.events = std::move(impl_->events);
    impl_->events.clear();
    return macro;
}

bool Recorder::recording() const { return impl_ && impl_->running.load(std::memory_order_acquire); }

double Recorder::elapsedMs() const {
    return impl_ ? impl_->elapsed.load(std::memory_order_relaxed) : 0.0;
}

size_t Recorder::eventCount() const { return impl_ ? impl_->eventCount() : 0; }

const RecordOptions& Recorder::options() const { return impl_->options; }

// ===========================================================================
// MacroPlayer
// ===========================================================================
MacroPlayer::MacroPlayer() = default;

MacroPlayer::MacroPlayer(VisionEngine* vision) : vision_(vision) {}

MacroPlayer::~MacroPlayer() = default;

ReplayResult MacroPlayer::play(const Macro& macro, const ReplayOptions& options) {
    ReplayResult result;
    const double startedAt = nowMs();
    auto finish = [&]() {
        result.elapsedMs = nowMs() - startedAt;
        return result;
    };

    if (platform::InputGuard::emergencyStop()) {
        result.failureReason = "emergency-stop";
        result.abortedByUser = true;
        return finish();
    }

    const bool dryRun = platform::InputGuard::dryRun();
    if (dryRun) {
        // Nothing is injected, but the timeline is honoured so a dry run measures
        // the real duration. The reason stays on the result as evidence.
        result.failureReason = "dry-run";
    }

    double speed = options.speed;
    if (!(speed > 0.0)) speed = 1.0;
    if (speed > 100.0) speed = 100.0;  // avoid absurd timestamps / div by tiny values

    std::vector<MacroCheckpoint> checkpoints = macro.checkpoints;
    std::sort(checkpoints.begin(), checkpoints.end(),
              [](const MacroCheckpoint& a, const MacroCheckpoint& b) { return a.tMs < b.tMs; });

    const bool stopOnUser = options.stopOnUserInput;
    size_t nextCheckpoint = 0;
    double ignoreEscapeUntil = 0.0;

    auto handleStop = [&](WaitResult wr) -> bool {
        if (wr == WaitResult::Reached) return false;
        if (wr == WaitResult::UserEscape) {
            result.abortedByUser = true;
            result.failureReason = "user-input";
        } else {
            result.failureReason = "emergency-stop";
        }
        return true;  // replay must stop
    };

    auto fireDueCheckpoints = [&](double upToMs) -> bool {
        while (nextCheckpoint < checkpoints.size() &&
               checkpoints[nextCheckpoint].tMs / speed <= upToMs) {
            const MacroCheckpoint& cp = checkpoints[nextCheckpoint];
            const WaitResult wr =
                waitUntil(startedAt + cp.tMs / speed, stopOnUser, ignoreEscapeUntil);
            if (handleStop(wr)) return false;
            if (options.verifyCheckpoints && vision_) {
                std::string reason;
                if (!checkCheckpoint(vision_, cp, reason)) {
                    result.checkpointFailed = true;
                    result.failureReason = reason;
                    return false;
                }
            }
            nextCheckpoint++;
        }
        return true;
    };

    for (size_t i = 0; i < macro.events.size(); i++) {
        const MacroEvent& event = macro.events[i];
        const double target = event.tMs / speed;

        if (options.maxDurationMs > 0 && target > (double)options.maxDurationMs) {
            result.failureReason = "max-duration";
            return finish();
        }

        // Checkpoints that come due before this event fire first, in order.
        if (!fireDueCheckpoints(target)) return finish();

        if (handleStop(waitUntil(startedAt + target, stopOnUser, ignoreEscapeUntil)))
            return finish();

        // onStep is a *veto*: returning false aborts before the step is injected.
        if (options.onStep && !options.onStep((int)i, event)) {
            result.abortedByUser = true;  // generic "caller asked to stop"
            result.failureReason = "onStep-abort";
            return finish();
        }

        if (!dryRun) {
            switch (event.type) {
                case MacroEvent::MouseMove:
                    platform::mouseMoveAbs(event.x, event.y);
                    break;
                case MacroEvent::MouseDown:
                    platform::mouseDown(buttonFor(event.button));
                    break;
                case MacroEvent::MouseUp:
                    platform::mouseUp(buttonFor(event.button));
                    break;
                case MacroEvent::Wheel:
                    platform::mouseScroll(event.wheelDelta);
                    break;
                case MacroEvent::KeyDown:
                    // Our own injected Escape must not trip the user-interrupt check.
                    if (event.keyCode == VK_ESCAPE) ignoreEscapeUntil = nowMs() + 150.0;
                    platform::keyDownVirtual(event.keyCode);
                    break;
                case MacroEvent::KeyUp:
                    platform::keyUpVirtual(event.keyCode);
                    break;
                case MacroEvent::Wait:
                    break;  // timing only
                case MacroEvent::TypeText:
                    platform::typeUnicode(event.text);
                    break;
                default:
                    break;
            }
        }
        result.stepsPlayed++;
    }

    // Checkpoints recorded after the last input event still have to be checked.
    if (!fireDueCheckpoints(1.0e18)) return finish();

    result.completed = true;
    return finish();
}

ReplayResult MacroPlayer::playByName(Memory& memory, const std::string& name,
                                     const ReplayOptions& options) {
    Macro macro;
    if (!memory.loadMacro(name, macro)) {
        ReplayResult result;
        result.failureReason = "macro-not-found: " + name;
        return result;
    }
    return play(macro, options);
}

}  // namespace pc
