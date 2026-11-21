// paperclip/tests/probes/probe_audio.cpp
// Owner: vision-sense (audio). Runnable evidence for the "hearing" module:
//   * WASAPI capture (system loopback + microphone), loudness levels, WAV write
//   * local speech recognition (SAPI 5 desktop recognizer via a PowerShell
//     broker: Windows.Media.SpeechRecognition cannot consume arbitrary PCM)
//
// The self-test synthesizes Chinese speech with PowerShell SAPI (System.Speech),
// plays it into the default render device, records it through WASAPI loopback
// and prints loudness + transcript + the saved WAV path.
//
// SAFETY: only reads the audio devices (shared-mode capture) and plays the
// probe's own synthesized TTS file. No input is sent to other applications.
//
// Exit code 0 = capture pipeline, level metering and WAV writing worked and the
// synthesized speech was heard (transcript is reported but not mandatory, since
// offline recognizer language packs are machine-dependent).

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "paperclip/audio/listen.h"
#include "paperclip/platform/process.h"

using namespace pc;

namespace {

using Clock = std::chrono::steady_clock;
Clock::time_point g_start;
double ElapsedMs() {
    return std::chrono::duration<double, std::milli>(Clock::now() - g_start).count();
}

void Log(const char* fmt, ...) {
    char buf[8192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fputs(buf, stdout);
    fputc('\n', stdout);
    fflush(stdout);
}

void SetupConsole() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);
}

std::string WideToUtf8(const wchar_t* w, int len = -1) {
    if (!w) return std::string();
    if (len < 0) len = (int)wcslen(w);
    if (len <= 0) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, len, &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

bool WriteFileWithBom(const std::string& path, const std::string& text) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    const char kBom[] = "\xEF\xBB\xBF";
    fwrite(kBom, 1, 3, f);
    fwrite(text.data(), 1, text.size(), f);
    fclose(f);
    return true;
}

std::string TempPath(const char* name) {
    wchar_t tmp[MAX_PATH * 2] = {0};
    if (GetTempPathW((DWORD)(sizeof(tmp) / sizeof(tmp[0])), tmp) == 0) return std::string();
    return WideToUtf8(tmp) + name;
}

std::string FindPowershell() {
    wchar_t sysDir[MAX_PATH] = {0};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring ps = std::wstring(sysDir) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    if (GetFileAttributesW(ps.c_str()) == INVALID_FILE_ATTRIBUTES) return "powershell.exe";
    return WideToUtf8(ps.c_str());
}

// ---------------------------------------------------------------------------
// Default audio device names (probe-side, independent of listen.cpp internals)
// ---------------------------------------------------------------------------
const GUID kCLSID_MMDeviceEnumeratorP = {
    0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const GUID kIID_IMMDeviceEnumeratorP = {
    0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const PROPERTYKEY kPkeyFriendlyNameP = {
    {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};
const GUID kIID_IAudioClientP = {
    0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};

// Default render endpoint mix format (what WASAPI loopback delivers).
std::string QueryDefaultMixFormat() {
    std::string out = "(unknown)";
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = nullptr;
    IMMDevice* dev = nullptr;
    IAudioClient* client = nullptr;
    if (SUCCEEDED(CoCreateInstance(kCLSID_MMDeviceEnumeratorP, nullptr, CLSCTX_ALL,
                                   kIID_IMMDeviceEnumeratorP, (void**)&en)) &&
        en && SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && dev &&
        SUCCEEDED(dev->Activate(kIID_IAudioClientP, CLSCTX_ALL, nullptr, (void**)&client)) &&
        client) {
        WAVEFORMATEX* mix = nullptr;
        if (SUCCEEDED(client->GetMixFormat(&mix)) && mix) {
            char buf[256];
            snprintf(buf, sizeof(buf), "tag=%u ch=%u rate=%lu bits=%u blockAlign=%u",
                     (unsigned)mix->wFormatTag, (unsigned)mix->nChannels,
                     (unsigned long)mix->nSamplesPerSec, (unsigned)mix->wBitsPerSample,
                     (unsigned)mix->nBlockAlign);
            out = buf;
            CoTaskMemFree(mix);
        }
    }
    if (client) client->Release();
    if (dev) dev->Release();
    if (en) en->Release();
    CoUninitialize();
    return out;
}

// Duration of a PCM16 WAV file in milliseconds (44-byte header, extra chunks
// are ignored: data bytes are approximated as filesize-44).
double WavDurationMs(const std::string& path, std::string& fmtDesc) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return 0;
    unsigned char h[64] = {0};
    size_t got = fread(h, 1, sizeof(h), f);
    fseek(f, 0, SEEK_END);
    long fileSize = ftell(f);
    fclose(f);
    if (got < 44 || fileSize <= 44) return 0;
    uint32_t rate = (uint32_t)h[24] | ((uint32_t)h[25] << 8) | ((uint32_t)h[26] << 16) |
                    ((uint32_t)h[27] << 24);
    uint16_t ch = (uint16_t)(h[22] | (h[23] << 8));
    uint16_t bits = (uint16_t)(h[34] | (h[35] << 8));
    uint32_t blockAlign = (uint32_t)ch * (bits / 8);
    char buf[128];
    snprintf(buf, sizeof(buf), "rate=%lu ch=%u bits=%u", (unsigned long)rate, (unsigned)ch,
             (unsigned)bits);
    fmtDesc = buf;
    const uint32_t bytesPerSec = rate * blockAlign;
    if (!bytesPerSec) return 0;
    const long dataBytes = fileSize - 44;
    return 1000.0 * (double)dataBytes / (double)bytesPerSec;
}

struct DeviceInfo {
    std::string name;
    std::string id;
    bool ok = false;
};

DeviceInfo QueryDefaultDevice(bool render) {
    DeviceInfo info;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = nullptr;
    if (FAILED(CoCreateInstance(kCLSID_MMDeviceEnumeratorP, nullptr, CLSCTX_ALL,
                                kIID_IMMDeviceEnumeratorP, (void**)&en)) ||
        !en) {
        CoUninitialize();
        return info;
    }
    IMMDevice* dev = nullptr;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(render ? eRender : eCapture, eConsole, &dev)) &&
        dev) {
        IPropertyStore* store = nullptr;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(store->GetValue(kPkeyFriendlyNameP, &pv)) && pv.vt == VT_LPWSTR &&
                pv.pwszVal) {
                info.name = WideToUtf8(pv.pwszVal);
                info.ok = true;
            }
            PropVariantClear(&pv);
            store->Release();
        }
        LPWSTR id = nullptr;
        if (SUCCEEDED(dev->GetId(&id)) && id) {
            info.id = WideToUtf8(id);
            CoTaskMemFree(id);
        }
        dev->Release();
    }
    en->Release();
    CoUninitialize();
    return info;
}

// ---------------------------------------------------------------------------
// PowerShell SAPI helpers
// ---------------------------------------------------------------------------
// Synthesize Chinese speech into a WAV file with PowerShell SAPI (blocking).
bool SynthesizeSpeechWav(const std::string& wavPath, const std::string& text, std::string& err) {
    const std::string scriptPath = TempPath("pc_probe_tts.ps1");
    std::string script =
        "Add-Type -AssemblyName System.Speech\r\n"
        "$s = New-Object System.Speech.Synthesis.SpeechSynthesizer\r\n"
        "try { $s.SelectVoice('Microsoft Huihui Desktop') } catch { }\r\n"
        "$s.SetOutputToWaveFile($args[0])\r\n"
        "$s.Speak($args[1])\r\n"
        "$s.Dispose()\r\n";
    if (!WriteFileWithBom(scriptPath, script)) {
        err = "cannot write TTS script";
        return false;
    }
    const std::string cmd = "\"" + FindPowershell() +
                            "\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                            scriptPath + "\" \"" + wavPath + "\" \"" + text + "\"";
    platform::ProcessResult pr = platform::runCommand(cmd, 60000, 8192);
    DeleteFileA(scriptPath.c_str());
    if (!pr.launched) {
        err = "runCommand failed: " + pr.error;
        return false;
    }
    if (pr.exitCode != 0 || GetFileAttributesW(Utf8ToWide(wavPath).c_str()) ==
                               INVALID_FILE_ATTRIBUTES) {
        err = "TTS failed: exit=" + std::to_string(pr.exitCode) + " stderr=" +
              pr.stderrText.substr(0, 300);
        return false;
    }
    return true;
}

// Speak directly to the default render device from a background helper (the
// literal "PowerShell SAPI speaks while listen() records" test).
struct DirectSpeakJob {
    std::string scriptPath;
    std::string err;
    bool ok = false;
    std::thread thread;

    void start(const std::string& text) {
        scriptPath = TempPath("pc_probe_speak.ps1");
        std::string script =
            "Add-Type -AssemblyName System.Speech\r\n"
            "$s = New-Object System.Speech.Synthesis.SpeechSynthesizer\r\n"
            "try { $s.SelectVoice('Microsoft Huihui Desktop') } catch { }\r\n"
            "$s.Speak($args[0])\r\n"
            "$s.Dispose()\r\n";
        if (!WriteFileWithBom(scriptPath, script)) {
            err = "cannot write speak script";
            return;
        }
        const std::string cmd = "\"" + FindPowershell() +
                                "\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                                scriptPath + "\" \"" + text + "\"";
        thread = std::thread([this, cmd]() {
            platform::ProcessResult pr = platform::runCommand(cmd, 60000, 8192);
            ok = pr.launched && pr.exitCode == 0;
            if (!ok) err = "speak failed";
        });
    }
    void join() {
        if (thread.joinable()) thread.join();
        if (!scriptPath.empty()) DeleteFileA(scriptPath.c_str());
    }
};

}  // namespace

int main() {
    g_start = Clock::now();
    SetupConsole();

    Log("================================================================");
    Log(" paperclip probe_audio - WASAPI capture + local speech recognition");
    Log(" t=%.0fms", ElapsedMs());
    Log("================================================================");

    // Watchdog: never leave the probe hanging on a dead audio device.
    std::thread watchdog([]() {
        for (;;) {
            if (ElapsedMs() > 150000) {
                Log("[watchdog] probe exceeded 150 s - forcing exit");
                ExitProcess(3);
            }
            Sleep(200);
        }
    });
    watchdog.detach();

    // ------------------------------------------------------------------
    // [1] devices
    // ------------------------------------------------------------------
    Log("");
    Log("---- audio devices ----");
    DeviceInfo render = QueryDefaultDevice(true);
    DeviceInfo capture = QueryDefaultDevice(false);
    Log("[dev] default render : name=\"%s\" ok=%d", render.name.c_str(), render.ok ? 1 : 0);
    Log("[dev] default capture: name=\"%s\" ok=%d", capture.name.c_str(), capture.ok ? 1 : 0);
    Log("[dev] render mix format: %s", QueryDefaultMixFormat().c_str());
    if (!render.id.empty()) Log("[dev] render id : %s", render.id.c_str());
    if (!capture.id.empty()) Log("[dev] capture id: %s", capture.id.c_str());

    // ------------------------------------------------------------------
    // [2] speech recognizer availability (standalone)
    // ------------------------------------------------------------------
    Log("");
    Log("---- speech recognizer (standalone) ----");
    Log("[speech] available()=%s", SpeechRecognizer::available() ? "true" : "false");
    {
        // Diagnostics: which offline recognizer packs are installed (this is what
        // "STT unavailable" would mean on another machine).
        const std::string cmd =
            "\"" + FindPowershell() +
            "\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "
            "\"Add-Type -AssemblyName System.Speech; "
            "[System.Speech.Recognition.SpeechRecognitionEngine]::InstalledRecognizers() | "
            "ForEach-Object { $_.Culture.Name + '|' + $_.Name + '|' + $_.Description }\"";
        platform::ProcessResult pr = platform::runCommand(cmd, 30000, 8192);
        Log("[speech] installed SAPI recognizers (culture|name|description): count lines=%d",
            (int)std::count(pr.stdoutText.begin(), pr.stdoutText.end(), '\n'));
        size_t pos = 0;
        while (pos < pr.stdoutText.size()) {
            size_t nl = pr.stdoutText.find('\n', pos);
            if (nl == std::string::npos) nl = pr.stdoutText.size();
            std::string line = pr.stdoutText.substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) Log("[speech]   %s", line.c_str());
            pos = nl + 1;
        }
        if (!pr.launched) Log("[speech]   (powershell launch failed: %s)", pr.error.c_str());
    }
    {
        SpeechRecognizer sr;
        const double t0 = ElapsedMs();
        const bool ok = sr.initialize("zh-CN");
        const double ms = ElapsedMs() - t0;
        Log("[speech] initialize=%s ms=%.1f backend=\"%s\" language=\"%s\" lastError=\"%s\"",
            ok ? "OK" : "FAIL", ms, sr.backendName().c_str(), sr.language().c_str(),
            sr.lastError().c_str());
        sr.shutdown();
    }

    // ------------------------------------------------------------------
    // [3] AudioEngine init (loopback) + level probes
    // ------------------------------------------------------------------
    Log("");
    Log("---- AudioEngine (loopback) ----");
    ListenConfig cfg;
    cfg.source = AudioSource::Loopback;
    cfg.sampleRate = 16000;
    cfg.channels = 1;
    cfg.maxSeconds = 10.0;
    cfg.saveWav = true;
    cfg.language = "zh-CN";
    AudioEngine engine;
    {
        const double t0 = ElapsedMs();
        const bool ok = engine.initialize(cfg);
        const double ms = ElapsedMs() - t0;
        const SpeechRecognizer& sr = engine.recognizer();
        Log("[engine] initialize=%s ms=%.1f lastError=\"%s\"", ok ? "OK" : "FAIL", ms,
            engine.lastError().c_str());
        Log("[engine] recognizer backend=\"%s\" language=\"%s\" ready=%d lastError=\"%s\"",
            sr.backendName().c_str(), sr.language().c_str(), sr.ready() ? 1 : 0,
            sr.lastError().c_str());
        Log("[engine] config: source=loopback rate=16000 ch=1 maxSeconds=%.1f saveWav=%d lang=%s",
            cfg.maxSeconds, cfg.saveWav ? 1 : 0, cfg.language.c_str());
    }
    if (!engine.ready()) {
        Log("[engine] FATAL: capture unavailable, stopping here");
        Log(" RESULT: FAIL");
        return 1;
    }

    Log("");
    Log("---- probeLevel(200) x2 (expect low rms when nothing is playing) ----");
    for (int i = 0; i < 2; i++) {
        const double t0 = ElapsedMs();
        AudioLevel lv = engine.probeLevel(200);
        Log("[level %d] rms=%.5f peak=%.5f heardSound=%s ms=%.1f", i + 1, lv.rms, lv.peak,
            lv.heardSound ? "true" : "false", ElapsedMs() - t0);
    }
    {
        AudioLevel lv = engine.probeLevel(150);
        Log("[level mic] rms=%.5f peak=%.5f heardSound=%s lastError=\"%s\"", lv.rms, lv.peak,
            lv.heardSound ? "true" : "false", engine.lastError().c_str());
    }

    // ------------------------------------------------------------------
    // [4] self-test A: PowerShell SAPI TTS -> WAV -> PlaySound -> listen()
    // ------------------------------------------------------------------
    Log("");
    Log("---- self test A: PowerShell SAPI (zh) -> default render -> loopback listen ----");
    const std::string ttsWav = TempPath("pc_probe_tts_zh.wav");
    DeleteFileA(ttsWav.c_str());
    const std::string spokenText = "你好 Paperclip，这是听力测试";
    std::string ttsErr;
    const double ttsStart = ElapsedMs();
    const bool ttsOk = SynthesizeSpeechWav(ttsWav, spokenText, ttsErr);
    Log("[tts] synthesize=%s ms=%.1f path=\"%s\" text=\"%s\"", ttsOk ? "OK" : "FAIL",
        ElapsedMs() - ttsStart, ttsWav.c_str(), spokenText.c_str());
    double ttsDurationMs = 0;
    if (ttsOk) {
        std::string fmtDesc;
        ttsDurationMs = WavDurationMs(ttsWav, fmtDesc);
        Log("[tts] wav duration=%.0fms (%s)", ttsDurationMs, fmtDesc.c_str());
    }
    if (!ttsOk) Log("[tts] error: %s", ttsErr.c_str());

    ListenResult rA;
    bool wavOkA = false;
    if (ttsOk) {
        PlaySoundW(Utf8ToWide(ttsWav).c_str(), nullptr, SND_FILENAME | SND_ASYNC | SND_NODEFAULT);
        Sleep(120);
        const double t0 = ElapsedMs();
        rA = engine.listen(6.0);
        const double ms = ElapsedMs() - t0;
        Log("[listen A] ok=%s ms=%.1f backend=\"%s\" language=\"%s\" durationMs=%.1f",
            rA.ok ? "true" : "false", ms, rA.backend.c_str(), rA.language.c_str(), rA.durationMs);
        Log("[listen A] rmsAvg=%.5f rmsPeak=%.5f heardSound=%s", rA.rmsAvg, rA.rmsPeak,
            rA.heardSound ? "true" : "false");
        Log("[listen A] captured=%.0fms vs tts wav %.0fms (ratio %.2f)", rA.durationMs,
            ttsDurationMs, ttsDurationMs > 0 ? rA.durationMs / ttsDurationMs : 0.0);
        Log("[listen A] transcript=\"%s\"", rA.transcript.c_str());
        Log("[listen A] wavPath=\"%s\" error=\"%s\"", rA.wavPath.c_str(), rA.error.c_str());
        if (!rA.wavPath.empty()) {
            wchar_t full[MAX_PATH * 2] = {0};
            if (GetFullPathNameW(Utf8ToWide(rA.wavPath).c_str(), MAX_PATH * 2, full, nullptr) > 0)
                Log("[listen A] wav full path: %s", WideToUtf8(full).c_str());
            FILE* f = fopen(rA.wavPath.c_str(), "rb");
            if (f) {
                fseek(f, 0, SEEK_END);
                long sz = ftell(f);
                fclose(f);
                wavOkA = sz > 44;
                Log("[listen A] wav bytes=%ld -> %s", sz, wavOkA ? "PASS" : "FAIL");
            }
        }
    }

    // ------------------------------------------------------------------
    // [5] self-test B: PowerShell SAPI speaks *directly* to the device while    //     listen() records (the literal acceptance scenario)
    // ------------------------------------------------------------------
    Log("");
    Log("---- self test B: PowerShell SAPI live speech while listen() records ----");
    ListenResult rB;
    bool speakB = false;
    {
        DirectSpeakJob job;
        job.start(spokenText);
        // Wait until the live speech actually reaches the loopback (PowerShell
        // startup is 1-2 s cold), then record a window around it.
        bool soundDetected = false;
        for (int i = 0; i < 60; i++) {
            AudioLevel lv = engine.probeLevel(120);
            if (lv.heardSound) {
                soundDetected = true;
                break;
            }
            Sleep(60);
        }
        const double t0 = ElapsedMs();
        rB = engine.listen(8.0);
        const double ms = ElapsedMs() - t0;
        job.join();
        speakB = job.ok;
        Log("[speak B] powershell sapi speak exit ok=%s err=\"%s\" soundDetectedBeforeListen=%s",
            job.ok ? "true" : "false", job.err.c_str(), soundDetected ? "true" : "false");
        Log("[listen B] ok=%s ms=%.1f backend=\"%s\" durationMs=%.1f rmsAvg=%.5f rmsPeak=%.5f "
            "heardSound=%s",
            rB.ok ? "true" : "false", ms, rB.backend.c_str(), rB.durationMs, rB.rmsAvg, rB.rmsPeak,
            rB.heardSound ? "true" : "false");
        Log("[listen B] transcript=\"%s\"", rB.transcript.c_str());
    }

    // ------------------------------------------------------------------
    // [5b] self-test C: pure Chinese dictation (mixed English in test A/B is
    // harder for the offline SAPI dictation model)
    // ------------------------------------------------------------------
    Log("");
    Log("---- self test C: pure Chinese TTS dictation ----");
    ListenResult rC;
    {
        const std::string pureText = "请保存文件，然后关闭窗口";
        const std::string pureWav = TempPath("pc_probe_tts_pure.wav");
        DeleteFileA(pureWav.c_str());
        std::string pureErr;
        if (SynthesizeSpeechWav(pureWav, pureText, pureErr)) {
            PlaySoundW(Utf8ToWide(pureWav).c_str(), nullptr,
                       SND_FILENAME | SND_ASYNC | SND_NODEFAULT);
            Sleep(150);
            const double t0 = ElapsedMs();
            rC = engine.listen(6.0);
            Log("[listen C] ms=%.1f heardSound=%s rmsPeak=%.5f transcript=\"%s\"",
                ElapsedMs() - t0, rC.heardSound ? "true" : "false", rC.rmsPeak,
                rC.transcript.c_str());
        } else {
            Log("[tts C] FAIL: %s", pureErr.c_str());
        }
    }

    // ------------------------------------------------------------------
    // [6] background listening smoke test
    // ------------------------------------------------------------------
    Log("");
    Log("---- background listening (startBackground / stopBackground) ----");
    std::atomic<int> bgCallbacks(0);
    std::atomic<int> bgHeard(0);
    if (ttsOk) {
        engine.startBackground([&](const ListenResult& r) {
            ++bgCallbacks;
            if (r.heardSound) ++bgHeard;
            Log("[bg] callback #%d heardSound=%s rmsPeak=%.4f transcript=\"%s\"",
                bgCallbacks.load(), r.heardSound ? "true" : "false", r.rmsPeak,
                r.transcript.c_str());
        });
        Log("[bg] listening=%s (playing TTS in the background for ~4.5 s)",
            engine.listening() ? "true" : "false");
        for (int i = 0; i < 3; i++) {
            PlaySoundW(Utf8ToWide(ttsWav).c_str(), nullptr,
                       SND_FILENAME | SND_ASYNC | SND_NODEFAULT);
            Sleep(1500);
        }
        Sleep(1200);
        engine.stopBackground();
        Log("[bg] stopped, listening=%s callbacks=%d heard=%d", engine.listening() ? "true" : "false",
            bgCallbacks.load(), bgHeard.load());
    }

    // ------------------------------------------------------------------
    // summary
    // ------------------------------------------------------------------
    const bool captureOk = engine.ready();
    const bool heardA = rA.heardSound;
    const bool heardB = rB.heardSound;
    const bool transcriptOk = !rA.transcript.empty() || !rB.transcript.empty() ||
                              !rC.transcript.empty();
    const bool pass = captureOk && ttsOk && heardA && wavOkA;

    Log("");
    Log("================================================================");
    Log(" SUMMARY");
    Log("================================================================");
    Log(" [dev] render=\"%s\" capture=\"%s\"", render.name.c_str(), capture.name.c_str());
    Log(" [capture] engine ready=%s", captureOk ? "PASS" : "FAIL");
    Log(" [tts] PowerShell SAPI synthesize=%s (%s)", ttsOk ? "PASS" : "FAIL",
        ttsOk ? "zh-CN, Microsoft Huihui" : ttsErr.c_str());
    Log(" [hear A] TTS wav playback -> loopback: heardSound=%s rmsPeak=%.5f wav=%s",
        heardA ? "PASS" : "FAIL", rA.rmsPeak, wavOkA ? "PASS" : "FAIL");
    Log(" [hear B] live PowerShell SAPI speech -> loopback: heardSound=%s rmsPeak=%.5f",
        heardB ? "PASS" : "FAIL", rB.rmsPeak);
    Log(" [hear C] pure Chinese dictation: heardSound=%s transcript=\"%s\"",
        rC.heardSound ? "PASS" : "FAIL", rC.transcript.c_str());
    Log(" [speech] backend=\"%s\" language=\"%s\" transcriptA=\"%s\" transcriptB=\"%s\"",
        engine.recognizer().backendName().c_str(), engine.recognizer().language().c_str(),
        rA.transcript.c_str(), rB.transcript.c_str());
    Log(" [speech] transcript present: %s (machine-dependent language pack)",
        transcriptOk ? "yes" : "no (wasapi-only evidence still valid)");
    Log(" [wav] %s", rA.wavPath.empty() ? "(none)" : rA.wavPath.c_str());
    Log("");
    Log(" RESULT: %s", pass ? "PASS" : "FAIL");
    Log("================================================================");
    return pass ? 0 : 1;
}
