// paperclip/include/paperclip/vision/recorder.h
// Input recorder / replay for serial tasks (repetitive flows, game routines).
// Recording uses low-level polling (GetCursorPos + GetAsyncKeyState) so it never
// installs a hook that could stall the user's system, and replay uses SendInput
// with optional per-step vision verification.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "paperclip/vision/memory.h"

namespace pc {

class VisionEngine;

struct RecordOptions {
    int sampleHz = 120;                 // polling rate
    bool captureKeys = true;
    bool captureMouse = true;
    bool captureText = true;            // reconstruct typed text from key sequence
    std::string appContext;             // filled automatically when empty
    std::string name = "macro";
};

struct ReplayOptions {
    double speed = 1.0;                 // 2.0 = twice as fast
    bool verifyCheckpoints = true;      // abort when a checkpoint's pixels differ
    bool stopOnUserInput = true;        // user mouse/key interrupts replay
    int maxDurationMs = 0;              // 0 = as recorded
    std::function<bool(int stepIndex, const MacroEvent&)> onStep;  // return false to abort
};

struct ReplayResult {
    bool completed = false;
    bool abortedByUser = false;
    bool checkpointFailed = false;
    int stepsPlayed = 0;
    std::string failureReason;
    double elapsedMs = 0;
};

class Recorder {
public:
    Recorder();
    ~Recorder();
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    bool start(const RecordOptions& options = {});
    Macro stop();                        // returns the recording
    bool recording() const;
    double elapsedMs() const;
    // Snapshot of what has been recorded so far (for live UI display).
    size_t eventCount() const;
    const RecordOptions& options() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class MacroPlayer {
public:
    MacroPlayer();
    ~MacroPlayer();
    explicit MacroPlayer(VisionEngine* vision);

    ReplayResult play(const Macro& macro, const ReplayOptions& options = {});

    // Convenience: replay a stored macro by name.
    ReplayResult playByName(Memory& memory, const std::string& name,
                            const ReplayOptions& options = {});

private:
    VisionEngine* vision_ = nullptr;
};

}  // namespace pc
