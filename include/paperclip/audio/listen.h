// paperclip/include/paperclip/audio/listen.h
// "Hearing" for Paperclip: system-audio / microphone capture plus local speech
// recognition (Windows.Media.SpeechRecognition), so the agent can react to
// sounds (notifications, voice, game cues) and to spoken instructions.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pc {

// Where the audio comes from.
enum class AudioSource : int {
    Loopback = 0,   // system output (what the user hears) - WASAPI loopback
    Microphone = 1, // default capture device
};

struct ListenConfig {
    AudioSource source = AudioSource::Loopback;
    int sampleRate = 16000;     // whisper-friendly, speech recognizers accept it
    int channels = 1;
    double maxSeconds = 10.0;   // hard cap for one listen() call
    bool saveWav = false;       // keep the captured audio (UserData/audio/)
    std::string language = "zh-CN";
};

struct ListenResult {
    bool ok = false;
    std::string error;
    std::string transcript;     // recognized text (may be empty if silence)
    std::string language;
    std::string backend;        // "winrt-speech" / "wasapi-only" / "none"
    double durationMs = 0;
    double rmsAvg = 0;          // 0..1 average loudness
    double rmsPeak = 0;
    bool heardSound = false;    // above the silence threshold
    std::string wavPath;        // set when ListenConfig::saveWav
};

struct AudioLevel {
    double rms = 0;             // 0..1
    double peak = 0;
    bool heardSound = false;
    double timestampMs = 0;
};

// Speech recognition backend abstraction (local only, no cloud calls).
class SpeechRecognizer {
public:
    SpeechRecognizer();
    ~SpeechRecognizer();
    SpeechRecognizer(const SpeechRecognizer&) = delete;
    SpeechRecognizer& operator=(const SpeechRecognizer&) = delete;

    static bool available();
    // langTag such as "zh-CN"; empty = user default.
    bool initialize(const std::string& langTag = "");
    void shutdown();
    bool ready() const { return ready_; }
    const std::string& language() const { return language_; }
    const std::string& backendName() const { return backend_; }
    const std::string& lastError() const { return lastError_; }

    // Feed PCM16 mono 16 kHz audio, return text recognized so far for this
    // utterance. Recognizers that work in streaming mode accumulate internally.
    std::string feedPcm16(const int16_t* samples, size_t count);
    // Flush end-of-utterance and return the final text.
    std::string finishUtterance();
    void resetUtterance();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    bool ready_ = false;
    std::string language_;
    std::string backend_ = "none";
    std::string lastError_;
};

// Capture + recognize. One instance can be reused for repeated listens.
class AudioEngine {
public:
    AudioEngine();
    ~AudioEngine();
    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;

    bool initialize(const ListenConfig& config = {});
    void shutdown();
    bool ready() const { return ready_; }
    const ListenConfig& config() const { return config_; }
    void setConfig(const ListenConfig& config) { config_ = config; }

    // Listen for up to `seconds` (0 = config.maxSeconds), then recognize.
    // Returns a transcript plus loudness stats. Blocking.
    ListenResult listen(double seconds = 3.0);

    // Lightweight loudness probe (no speech recognition): useful for "is there
    // any sound right now" and for plotting a level meter in the UI.
    AudioLevel probeLevel(int milliseconds = 120);

    // Continuous listening in the background; the callback fires for every
    // recognized utterance or sound event. Used for "always listening" mode.
    void startBackground(const std::function<void(const ListenResult&)>& onUtterance);
    void stopBackground();
    bool listening() const;

    const SpeechRecognizer& recognizer() const { return *recognizer_; }
    const std::string& lastError() const { return lastError_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::unique_ptr<SpeechRecognizer> recognizer_;
    ListenConfig config_;
    bool ready_ = false;
    std::string lastError_;
};

}  // namespace pc
