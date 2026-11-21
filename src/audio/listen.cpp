// paperclip/src/audio/listen.cpp
// "Hearing" for Paperclip: WASAPI capture (system loopback / microphone) and
// local speech recognition.
//
// Design notes / measured findings (see docs/STATUS.md, ## vision-sense (audio)):
//  * Capture: IMMDeviceEnumerator -> IAudioCaptureClient. Loopback uses the
//    default *render* endpoint + AUDCLNT_STREAMFLAGS_LOOPBACK; microphone uses
//    the default capture endpoint. The engine mix format (usually 48 kHz
//    float32 stereo) is downmixed to mono and linearly resampled to 16 kHz
//    PCM16 (speech recognizers / whisper prefer that).
//  * Speech: Windows.Media.SpeechRecognition only ever captures from the
//    *microphone* and has no API to feed arbitrary PCM/file audio (verified
//    against windows.media.speechrecognition.h: ISpeechRecognizer has only
//    CompileConstraintsAsync/RecognizeAsync/RecognizeWithUIAsync, and
//    ISpeechRecognizer2 exposes the mic-driven ContinuousRecognitionSession).
//    For system loopback audio the only local, offline option on this machine
//    is the SAPI 5 desktop recognizer (System.Speech.Recognition in .NET,
//    zh-CN pack installed: "MS-2052-80-DESK"). It consumes WAV files, so a
//    persistent Windows PowerShell worker is used as the recognizer backend:
//      PCM16 -> WAV -> {"cmd":"rec","path":...} -> {"ok":true,"text":"..."}
//    backendName() therefore reports "sapi-powershell" when recognition works;
//    without it ListenResult.backend falls back to "wasapi-only" (capture,
//    loudness, WAV still fully usable).
//  * Every AudioEngine/SpeechRecognizer call lazily CoInitializeEx(MTA) on the
//    calling thread; all COM interfaces are released; per-object mutexes make
//    one instance safe to share between threads (calls are serialized).
//  * GCC 16.2 -O2 mis-devirtualizes abstract COM interfaces on this toolchain
//    (same crash we hit in vision/ocr_win.cpp), so devirtualization is
//    disabled for this translation unit.
//
// SAFETY: capture is read-only (WASAPI shared mode). No input is injected.

#include <windows.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <propsys.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <json.hpp>

#include "paperclip/audio/listen.h"
#include "paperclip/platform/process.h"

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("no-devirtualize")
#endif

namespace pc {
namespace {

// ---------------------------------------------------------------------------
// COM GUIDs (hand-written so we do not depend on libuuid/InitGuid symbols).
// The desktop audio interfaces are stable public ABI.
// ---------------------------------------------------------------------------
const GUID kCLSID_MMDeviceEnumerator = {
    0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const GUID kIID_IMMDeviceEnumerator = {
    0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const GUID kIID_IAudioClient = {
    0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
const GUID kIID_IAudioCaptureClient = {
    0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};
const GUID kSubtypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
const GUID kSubtypePcm = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
// PKEY_Device_FriendlyName {a45c254e-df1c-4efd-8020-67d146a850e0},14
const PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};

constexpr int kTargetSampleRate = 16000;

// ---------------------------------------------------------------------------
// Small utilities
// ---------------------------------------------------------------------------
using Clock = std::chrono::steady_clock;
double NowMs() {
    static const Clock::time_point start = Clock::now();
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

std::string WideToUtf8(const wchar_t* w, int len = -1) {
    if (!w) return std::string();
    if (len < 0) len = (int)wcslen(w);
    if (len <= 0) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w, len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, len, &out[0], n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n);
    return out;
}

std::string HrString(HRESULT hr) {
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%08lX", (unsigned long)hr);
    return buf;
}

template <class T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

// COM apartment per calling thread (WASAPI needs it). We only uninitialize what
// we initialized ourselves (S_OK); S_FALSE means the caller already owns it.
struct ThreadComGuard {
    HRESULT hr = E_FAIL;
    ThreadComGuard() { hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED); }
    ~ThreadComGuard() {
        if (hr == S_OK) CoUninitialize();
    }
};
void EnsureThreadCom() {
    static thread_local ThreadComGuard guard;
    (void)guard;
}

// ---------------------------------------------------------------------------
// Runtime paths + WAV writer
// ---------------------------------------------------------------------------
void EnsureDirectoryA(const char* path) {
    if (!path || !*path) return;
    CreateDirectoryA(path, nullptr);
}

// UserData/audio/listen_YYYYMMDD_HHMMSS_mmm.wav (relative to the process CWD)
std::string MakeWavPath() {
    EnsureDirectoryA("UserData");
    EnsureDirectoryA("UserData/audio");
    SYSTEMTIME st;
    GetLocalTime(&st);
    char name[160];
    snprintf(name, sizeof(name), "UserData/audio/listen_%04d%02d%02d_%02d%02d%02d_%03d.wav",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return std::string(name);
}

// 44-byte canonical PCM16 WAV header writer (mono unless channels > 1).
bool WriteWav16(const std::string& path, const std::vector<int16_t>& pcm, int sampleRate,
                int channels) {
    if (path.empty() || sampleRate <= 0) return false;
    if (channels <= 0) channels = 1;
    const uint32_t dataBytes = (uint32_t)(pcm.size() * sizeof(int16_t));
    const uint16_t blockAlign = (uint16_t)(channels * 2);
    const uint32_t byteRate = (uint32_t)(sampleRate * blockAlign);
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    auto w32 = [&](uint32_t v) { fwrite(&v, 4, 1, f); };
    auto w16 = [&](uint16_t v) { fwrite(&v, 2, 1, f); };
    fwrite("RIFF", 1, 4, f);
    w32(36 + dataBytes);
    fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f);
    w32(16);              // fmt chunk size
    w16(1);               // PCM
    w16((uint16_t)channels);
    w32((uint32_t)sampleRate);
    w32(byteRate);
    w16(blockAlign);
    w16(16);              // bits per sample
    fwrite("data", 1, 4, f);
    w32(dataBytes);
    if (dataBytes) fwrite(pcm.data(), 1, dataBytes, f);
    fclose(f);
    return true;
}

// ---------------------------------------------------------------------------
// Mono 16 kHz linear resampler (stateful across polls)
// ---------------------------------------------------------------------------
class MonoResampler {
public:
    void init(int srcRate, int dstRate) {
        srcRate_ = srcRate > 0 ? srcRate : kTargetSampleRate;
        dstRate_ = dstRate > 0 ? dstRate : kTargetSampleRate;
        ratio_ = (double)srcRate_ / (double)dstRate_;
        buf_.clear();
        pos_ = 0.0;
    }
    void push(const float* src, size_t count, std::vector<int16_t>& out) {
        if (!src || count == 0) return;
        buf_.insert(buf_.end(), src, src + count);
        while (pos_ + 1.0 < (double)buf_.size()) {
            const size_t i = (size_t)pos_;
            const double frac = pos_ - (double)i;
            const double v = (double)buf_[i] * (1.0 - frac) + (double)buf_[i + 1] * frac;
            int s = (int)std::lround(v * 32767.0);
            if (s > 32767) s = 32767;
            if (s < -32768) s = -32768;
            out.push_back((int16_t)s);
            pos_ += ratio_;
        }
        const size_t consumed = (size_t)pos_;
        if (consumed > 0) {
            buf_.erase(buf_.begin(), buf_.begin() + (std::ptrdiff_t)consumed);
            pos_ -= (double)consumed;
        }
    }
    void reset() {
        buf_.clear();
        pos_ = 0.0;
    }

private:
    int srcRate_ = 48000;
    int dstRate_ = kTargetSampleRate;
    double ratio_ = 3.0;
    std::vector<float> buf_;
    double pos_ = 0.0;
};

// ---------------------------------------------------------------------------
// WASAPI capture
// ---------------------------------------------------------------------------
struct MixFormatInfo {
    int sampleRate = 0;
    int channels = 0;
    int bits = 0;
    bool isFloat = false;
};

bool DescribeFormat(const WAVEFORMATEX* wf, MixFormatInfo& out) {
    if (!wf || wf->nChannels <= 0 || wf->nSamplesPerSec <= 0) return false;
    out.sampleRate = (int)wf->nSamplesPerSec;
    out.channels = (int)wf->nChannels;
    out.bits = (int)wf->wBitsPerSample;
    out.isFloat = false;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        out.isFloat = true;
        return out.bits == 32 || out.bits == 64;
    }
    if (wf->wFormatTag == WAVE_FORMAT_PCM) {
        return out.bits == 16 || out.bits == 24 || out.bits == 32;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        if (IsEqualGUID(ext->SubFormat, kSubtypeIeeeFloat)) {
            out.isFloat = true;
            return out.bits == 32 || out.bits == 64;
        }
        if (IsEqualGUID(ext->SubFormat, kSubtypePcm))
            return out.bits == 16 || out.bits == 24 || out.bits == 32;
    }
    return false;
}

// Downmix one interleaved device-format block to mono floats in [-1, 1].
void DownmixToMono(const BYTE* data, UINT32 frames, const MixFormatInfo& fmt,
                   std::vector<float>& out) {
    out.resize(frames);
    const int ch = fmt.channels > 0 ? fmt.channels : 1;
    const double invCh = 1.0 / (double)ch;
    if (fmt.isFloat && fmt.bits == 32) {
        const float* p = reinterpret_cast<const float*>(data);
        for (UINT32 i = 0; i < frames; i++) {
            double sum = 0;
            for (int c = 0; c < ch; c++) sum += p[(size_t)i * ch + c];
            out[i] = (float)(sum * invCh);
        }
        return;
    }
    if (fmt.isFloat && fmt.bits == 64) {
        const double* p = reinterpret_cast<const double*>(data);
        for (UINT32 i = 0; i < frames; i++) {
            double sum = 0;
            for (int c = 0; c < ch; c++) sum += p[(size_t)i * ch + c];
            out[i] = (float)(sum * invCh);
        }
        return;
    }
    if (!fmt.isFloat && fmt.bits == 16) {
        const int16_t* p = reinterpret_cast<const int16_t*>(data);
        for (UINT32 i = 0; i < frames; i++) {
            int sum = 0;
            for (int c = 0; c < ch; c++) sum += p[(size_t)i * ch + c];
            out[i] = (float)((double)sum * invCh / 32768.0);
        }
        return;
    }
    if (!fmt.isFloat && fmt.bits == 24) {
        for (UINT32 i = 0; i < frames; i++) {
            int sum = 0;
            for (int c = 0; c < ch; c++) {
                const BYTE* b = data + ((size_t)i * ch + c) * 3;
                int32_t v = (int32_t)((uint32_t)b[0] | ((uint32_t)b[1] << 8) |
                                      ((uint32_t)b[2] << 16));
                if (v & 0x800000) v |= (int32_t)0xFF000000;
                sum += v;
            }
            out[i] = (float)((double)sum * invCh / 8388608.0);
        }
        return;
    }
    if (!fmt.isFloat && fmt.bits == 32) {
        const int32_t* p = reinterpret_cast<const int32_t*>(data);
        for (UINT32 i = 0; i < frames; i++) {
            double sum = 0;
            for (int c = 0; c < ch; c++) sum += p[(size_t)i * ch + c];
            out[i] = (float)(sum * invCh / 2147483648.0);
        }
        return;
    }
    std::fill(out.begin(), out.end(), 0.0f);
}

class WasapiCapture {
public:
    ~WasapiCapture() { close(); }

    bool open(AudioSource source, std::string& err) {
        close();
        EnsureThreadCom();
        HRESULT hr = CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                      kIID_IMMDeviceEnumerator, (void**)&enumerator_);
        if (FAILED(hr) || !enumerator_) {
            err = "CoCreateInstance(MMDeviceEnumerator) failed " + HrString(hr);
            return false;
        }
        const EDataFlow flow = (source == AudioSource::Loopback) ? eRender : eCapture;
        hr = enumerator_->GetDefaultAudioEndpoint(flow, eConsole, &device_);
        if (FAILED(hr) || !device_) {
            err = std::string("GetDefaultAudioEndpoint(") + (flow == eRender ? "render" : "capture") +
                  ") failed " + HrString(hr) + " (no default audio device?)";
            close();
            return false;
        }
        hr = device_->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&client_);
        if (FAILED(hr) || !client_) {
            err = "IMMDevice::Activate(IAudioClient) failed " + HrString(hr);
            close();
            return false;
        }
        WAVEFORMATEX* mix = nullptr;
        hr = client_->GetMixFormat(&mix);
        if (FAILED(hr) || !mix) {
            err = "IAudioClient::GetMixFormat failed " + HrString(hr);
            close();
            return false;
        }
        mix_ = mix;
        if (!DescribeFormat(mix, format_)) {
            char buf[128];
            snprintf(buf, sizeof(buf), "unsupported mix format (tag=%u bits=%u ch=%u)",
                     (unsigned)mix->wFormatTag, (unsigned)mix->wBitsPerSample,
                     (unsigned)mix->nChannels);
            err = buf;
            close();
            return false;
        }
        DWORD flags = 0;
        if (source == AudioSource::Loopback) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
        // Shared mode, engine-default buffer. Loopback also works with 0 here.
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, mix, nullptr);
        if (FAILED(hr)) {
            err = "IAudioClient::Initialize failed " + HrString(hr) +
                  (source == AudioSource::Loopback ? " (loopback)" : " (microphone)");
            close();
            return false;
        }
        hr = client_->GetService(kIID_IAudioCaptureClient, (void**)&capture_);
        if (FAILED(hr) || !capture_) {
            err = "IAudioClient::GetService(IAudioCaptureClient) failed " + HrString(hr);
            close();
            return false;
        }
        resampler_.init(format_.sampleRate, kTargetSampleRate);
        hr = client_->Start();
        if (FAILED(hr)) {
            err = "IAudioClient::Start failed " + HrString(hr);
            close();
            return false;
        }
        started_ = true;
        source_ = source;
        return true;
    }

    void close() {
        if (client_ && started_) {
            client_->Stop();
            started_ = false;
        }
        SafeRelease(capture_);
        SafeRelease(client_);
        if (mix_) {
            CoTaskMemFree(mix_);
            mix_ = nullptr;
        }
        SafeRelease(device_);
        SafeRelease(enumerator_);
        resampler_.reset();
    }

    struct BlockStats {
        double rms = 0;
        double peak = 0;
        double ms = 0;
        bool hadData = false;
    };

    // Drain all available packets, appending 16 kHz mono PCM16 to `out16k` and
    // reporting the loudness of this block (measured at the device rate).
    bool poll(std::vector<int16_t>& out16k, BlockStats& stats, std::string& err) {
        stats = BlockStats();
        if (!capture_) {
            err = "capture not open";
            return false;
        }
        double sumSq = 0;
        double peak = 0;
        long long sampleCount = 0;
        UINT32 next = 0;
        HRESULT hr = capture_->GetNextPacketSize(&next);
        if (FAILED(hr)) {
            err = "GetNextPacketSize failed " + HrString(hr);
            return false;
        }
        while (next > 0) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            UINT64 devicePos = 0, qpcPos = 0;
            hr = capture_->GetBuffer(&data, &frames, &flags, &devicePos, &qpcPos);
            if (FAILED(hr)) {
                err = "IAudioCaptureClient::GetBuffer failed " + HrString(hr);
                return false;
            }
            if (frames > 0) {
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    mono_.assign(frames, 0.0f);
                } else {
                    DownmixToMono(data, frames, format_, mono_);
                }
                for (float v : mono_) {
                    const double d = (double)v;
                    sumSq += d * d;
                    const double a = d < 0 ? -d : d;
                    if (a > peak) peak = a;
                }
                sampleCount += (long long)mono_.size();
                resampler_.push(mono_.data(), mono_.size(), out16k);
            }
            capture_->ReleaseBuffer(frames);
            hr = capture_->GetNextPacketSize(&next);
            if (FAILED(hr)) break;
        }
        if (sampleCount > 0) {
            stats.rms = std::sqrt(sumSq / (double)sampleCount);
            stats.peak = peak;
            stats.ms = 1000.0 * (double)sampleCount / (double)format_.sampleRate;
            stats.hadData = true;
        }
        return true;
    }

    const MixFormatInfo& format() const { return format_; }
    bool isOpen() const { return capture_ != nullptr; }
    AudioSource source() const { return source_; }

private:
    IMMDeviceEnumerator* enumerator_ = nullptr;
    IMMDevice* device_ = nullptr;
    IAudioClient* client_ = nullptr;
    IAudioCaptureClient* capture_ = nullptr;
    WAVEFORMATEX* mix_ = nullptr;
    MixFormatInfo format_;
    MonoResampler resampler_;
    std::vector<float> mono_;
    bool started_ = false;
    AudioSource source_ = AudioSource::Loopback;
};

// Enumerate default device friendly name (used by the probe; cheap).
bool DefaultDeviceName(AudioSource source, std::string& outName, std::string& outId) {
    EnsureThreadCom();
    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                  kIID_IMMDeviceEnumerator, (void**)&enumerator);
    if (FAILED(hr) || !enumerator) return false;
    IMMDevice* device = nullptr;
    hr = enumerator->GetDefaultAudioEndpoint(source == AudioSource::Loopback ? eRender : eCapture,
                                             eConsole, &device);
    bool ok = false;
    if (SUCCEEDED(hr) && device) {
        IPropertyStore* store = nullptr;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) && store) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(store->GetValue(kPkeyDeviceFriendlyName, &pv)) &&
                pv.vt == VT_LPWSTR && pv.pwszVal) {
                outName = WideToUtf8(pv.pwszVal);
                ok = true;
            }
            PropVariantClear(&pv);
            store->Release();
        }
        LPWSTR id = nullptr;
        if (SUCCEEDED(device->GetId(&id)) && id) {
            outId = WideToUtf8(id);
            CoTaskMemFree(id);
        }
        device->Release();
    }
    enumerator->Release();
    return ok;
}

// ---------------------------------------------------------------------------
// SAPI speech recognizer broker (PowerShell worker, WAV-file based)
// ---------------------------------------------------------------------------
// Protocol: one JSON per line. Startup line reports the chosen recognizer.
// ASCII only: PowerShell 5.1 reads BOM-less files as ANSI.
const char kSapiWorkerScript[] = R"SAPI(
param([string]$wantLang = 'zh-CN')
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false)
[Console]::InputEncoding = New-Object System.Text.UTF8Encoding($false)
Add-Type -AssemblyName System.Speech
$engines = @([System.Speech.Recognition.SpeechRecognitionEngine]::InstalledRecognizers())
if ($engines.Count -eq 0) {
    [Console]::Out.WriteLine('{"ready":false,"error":"no SAPI recognizer installed"}')
    [Console]::Out.Flush()
    exit 1
}
$chosen = $engines[0]
if ($wantLang -and $wantLang.Length -gt 0) {
    foreach ($e in $engines) { if ($e.Culture.Name -ieq $wantLang) { $chosen = $e; break } }
}
try {
    $rec = New-Object System.Speech.Recognition.SpeechRecognitionEngine($chosen.Culture)
    $rec.LoadGrammar((New-Object System.Speech.Recognition.DictationGrammar))
} catch {
    [Console]::Out.WriteLine('{"ready":false,"error":"cannot create SAPI recognizer"}')
    [Console]::Out.Flush()
    exit 2
}
$langList = ($engines | ForEach-Object { $_.Culture.Name }) -join ','
[Console]::Out.WriteLine('{"ready":true,"language":"' + $chosen.Culture.Name + '","recognizer":"' + $chosen.Name + '","languages":"' + $langList + '"}')
[Console]::Out.Flush()
function EscJson([string]$s) {
    if ($null -eq $s) { return '' }
    $s = $s -replace '\\', '\\\\'
    $s = $s -replace '"', '\"'
    $s = $s -replace "`r", ' '
    $s = $s -replace "`n", ' '
    $s = $s -replace "`t", ' '
    return $s
}
while ($true) {
    $line = [Console]::In.ReadLine()
    if ($null -eq $line) { break }
    if ($line.Trim().Length -eq 0) { continue }
    try {
        $req = $line | ConvertFrom-Json
        if ($req.cmd -eq 'ping') {
            [Console]::Out.WriteLine('{"ok":true,"pong":true}')
            [Console]::Out.Flush()
            continue
        }
        if ($req.cmd -ne 'rec') { throw 'unknown cmd' }
        $path = [string]$req.path
        $rec.SetInputToWaveFile($path)
        $parts = @()
        $conf = 0.0
        # NOTE: after the wave file is exhausted, the next Recognize() throws
        # "No audio input is supplied" - so every call is guarded individually
        # and a throw means "end of utterance", not an error.
        for ($i = 0; $i -lt 8; $i++) {
            $res = $null
            try { $res = $rec.Recognize() } catch { break }
            if ($null -eq $res) { break }
            if ($res.Text -and $res.Text.Length -gt 0) { $parts += $res.Text }
            $conf = $res.Confidence
        }
        try { $rec.SetInputToNull() } catch { }
        $text = ($parts -join ' ')
        [Console]::Out.WriteLine('{"ok":true,"text":"' + (EscJson $text) + '","confidence":' + $conf.ToString('0.000') + '}')
        [Console]::Out.Flush()
    } catch {
        $msg = EscJson ($_.Exception.Message)
        [Console]::Out.WriteLine('{"ok":false,"error":"' + $msg + '"}')
        [Console]::Out.Flush()
    }
}
)SAPI";

class SapiWorker {
public:
    ~SapiWorker() { stop(); }

    bool start(const std::string& langTag, std::string& err) {
        stop();
        if (!WriteScript(err)) return false;
        std::string psPath;
        if (!FindPowershell(psPath)) {
            err = "powershell.exe not found";
            return false;
        }
        std::string lang = langTag.empty() ? "zh-CN" : langTag;
        std::string cmd = "\"" + psPath +
                          "\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                          scriptPath_ + "\" " + lang;
        if (!proc_.start(cmd)) {
            err = "cannot start powershell speech worker";
            return false;
        }
        std::string hello;
        if (!readJsonLine(hello, 30000)) {
            err = "speech worker did not report ready";
            proc_.terminate();
            return false;
        }
        nlohmann::json j = nlohmann::json::parse(hello, nullptr, false);
        if (j.is_discarded() || !j.value("ready", false)) {
            err = "speech worker handshake failed: " +
                  (j.is_discarded() ? hello.substr(0, 200) : j.value("error", std::string("?")));
            proc_.terminate();
            return false;
        }
        language = j.value("language", lang);
        recognizerName = j.value("recognizer", std::string());
        availableLanguages = j.value("languages", std::string());
        return true;
    }

    // Returns true when the broker answered (text may be empty for silence).
    bool recognizeWav(const std::string& wavPath, std::string& text, double& confidence,
                      std::string& err) {
        text.clear();
        confidence = 0.0;
        if (!proc_.running()) {
            err = "speech worker not running";
            return false;
        }
        nlohmann::json req;
        req["cmd"] = "rec";
        req["path"] = wavPath;
        if (!proc_.writeLine(req.dump())) {
            err = "speech worker stdin closed";
            return false;
        }
        std::string resp;
        if (!readJsonLine(resp, 30000)) {
            err = "speech worker timeout";
            return false;
        }
        nlohmann::json j = nlohmann::json::parse(resp, nullptr, false);
        if (j.is_discarded()) {
            err = "speech worker returned invalid JSON";
            return false;
        }
        if (!j.value("ok", false)) {
            err = "speech worker error: " + j.value("error", std::string("unknown"));
            return false;
        }
        text = j.value("text", std::string());
        confidence = j.value("confidence", 0.0);
        return true;
    }

    void stop() {
        if (proc_.running()) {
            proc_.writeLine("{\"cmd\":\"bye\"}");
            proc_.terminate();
        }
        if (!scriptPath_.empty()) DeleteFileA(scriptPath_.c_str());
        scriptPath_.clear();
        language.clear();
        recognizerName.clear();
        availableLanguages.clear();
    }

    std::string language;
    std::string recognizerName;
    std::string availableLanguages;

private:
    platform::ChildProcess proc_;
    std::string scriptPath_;

    bool FindPowershell(std::string& out) {
        wchar_t sysDir[MAX_PATH] = {0};
        GetSystemDirectoryW(sysDir, MAX_PATH);
        std::wstring ps = std::wstring(sysDir) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
        if (GetFileAttributesW(ps.c_str()) == INVALID_FILE_ATTRIBUTES) {
            out = "powershell.exe";
            return true;
        }
        out = WideToUtf8(ps.c_str());
        return true;
    }

    bool WriteScript(std::string& err) {
        wchar_t tmp[MAX_PATH * 2] = {0};
        DWORD n = GetTempPathW((DWORD)(sizeof(tmp) / sizeof(tmp[0])), tmp);
        if (n == 0) {
            err = "GetTempPath failed";
            return false;
        }
        char name[128];
        snprintf(name, sizeof(name), "paperclip_sapi_worker_%lu.ps1",
                 (unsigned long)GetCurrentProcessId());
        std::string path = WideToUtf8(tmp) + name;
        FILE* f = fopen(path.c_str(), "wb");
        if (!f) {
            err = "cannot write speech worker script";
            return false;
        }
        const char kPrefix[] = "\xEF\xBB\xBF";
        fwrite(kPrefix, 1, 3, f);
        fwrite(kSapiWorkerScript, 1, strlen(kSapiWorkerScript), f);
        fclose(f);
        scriptPath_ = path;
        return true;
    }

    bool readJsonLine(std::string& out, int timeoutMs) {
        const DWORD start = GetTickCount();
        for (;;) {
            const DWORD elapsed = GetTickCount() - start;
            const int remain = timeoutMs - (int)elapsed;
            if (remain <= 0) return false;
            std::string line;
            if (!proc_.readLine(line, remain)) return false;
            size_t first = line.find_first_not_of(" \t\r\n");
            if (first == std::string::npos || line[first] != '{') continue;  // PS noise
            out = line;
            return true;
        }
    }
};

// Cheap availability probe: is a SAPI 5 desktop recognizer registered?
bool SapiRecognizerInstalled() {
    static std::atomic<int> cached(-1);
    int v = cached.load();
    if (v >= 0) return v != 0;
    int count = 0;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Speech\\Recognizers\\Tokens", 0,
                      KEY_READ, &key) == ERROR_SUCCESS) {
        wchar_t name[256];
        DWORD index = 0;
        for (;;) {
            DWORD len = (DWORD)(sizeof(name) / sizeof(name[0]));
            if (RegEnumKeyExW(key, index, name, &len, nullptr, nullptr, nullptr, nullptr) !=
                ERROR_SUCCESS)
                break;
            ++count;
            ++index;
        }
        RegCloseKey(key);
    }
    cached.store(count > 0 ? 1 : 0);
    return count > 0;
}

}  // namespace

// ===========================================================================
// SpeechRecognizer
// ===========================================================================
struct SpeechRecognizer::Impl {
    std::mutex mutex;
    SapiWorker worker;
    std::vector<int16_t> pcm;   // pending utterance at 16 kHz mono
    bool started = false;
};

SpeechRecognizer::SpeechRecognizer() : impl_(new Impl) {}

SpeechRecognizer::~SpeechRecognizer() { shutdown(); }

bool SpeechRecognizer::available() { return SapiRecognizerInstalled(); }

bool SpeechRecognizer::initialize(const std::string& langTag) {
    if (!impl_) return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->started) {
        ready_ = true;
        return true;
    }
    lastError_.clear();
    if (!SapiRecognizerInstalled()) {
        backend_ = "none";
        ready_ = false;
        lastError_ = "no SAPI 5 desktop recognizer installed";
        return false;
    }
    std::string err;
    if (!impl_->worker.start(langTag, err)) {
        backend_ = "none";
        ready_ = false;
        lastError_ = "sapi-powershell: " + err;
        return false;
    }
    impl_->started = true;
    backend_ = "sapi-powershell";
    language_ = impl_->worker.language;
    ready_ = true;
    return true;
}

void SpeechRecognizer::shutdown() {
    if (!impl_) {
        ready_ = false;
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->worker.stop();
    impl_->pcm.clear();
    impl_->started = false;
    ready_ = false;
    backend_ = "none";
    language_.clear();
}

std::string SpeechRecognizer::feedPcm16(const int16_t* samples, size_t count) {
    if (!samples || count == 0 || !impl_) return std::string();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->started) return std::string();
    // WAV-file SAPI recognition is not streaming; accumulate and return "" until
    // finishUtterance(). The header allows that ("recognizers that work in
    // streaming mode accumulate internally" - this one flushes at the end).
    impl_->pcm.insert(impl_->pcm.end(), samples, samples + count);
    // Guard against runaway memory (16 kHz * 2 bytes * 120 s = 3.8 MB).
    const size_t kMaxSamples = (size_t)kTargetSampleRate * 120;
    if (impl_->pcm.size() > kMaxSamples) impl_->pcm.erase(impl_->pcm.begin(),
                                                          impl_->pcm.begin() +
                                                              (std::ptrdiff_t)(impl_->pcm.size() -
                                                                               kMaxSamples));
    return std::string();
}

std::string SpeechRecognizer::finishUtterance() {
    if (!impl_) return std::string();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->started || impl_->pcm.empty()) {
        impl_->pcm.clear();
        return std::string();
    }
    // Write a temporary 16 kHz mono WAV and let the SAPI worker read it.
    wchar_t tmp[MAX_PATH * 2] = {0};
    std::string wavPath;
    if (GetTempPathW((DWORD)(sizeof(tmp) / sizeof(tmp[0])), tmp) > 0) {
        char name[128];
        snprintf(name, sizeof(name), "paperclip_speech_%lu.wav",
                 (unsigned long)GetCurrentProcessId());
        wavPath = WideToUtf8(tmp) + name;
    }
    std::string text;
    std::string err;
    if (wavPath.empty() || !WriteWav16(wavPath, impl_->pcm, kTargetSampleRate, 1)) {
        lastError_ = "cannot write temp WAV for speech recognition";
    } else {
        double confidence = 0;
        if (impl_->worker.recognizeWav(wavPath, text, confidence, err)) {
            lastError_.clear();
        } else {
            lastError_ = "sapi-powershell: " + err;
        }
        DeleteFileA(wavPath.c_str());
    }
    impl_->pcm.clear();
    return text;
}

void SpeechRecognizer::resetUtterance() {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->pcm.clear();
}

// ===========================================================================
// AudioEngine
// ===========================================================================
struct AudioEngine::Impl {
    std::mutex mutex;                       // serializes listen()/probeLevel()
    std::thread background;
    std::atomic<bool> stop{false};
    std::atomic<bool> running{false};
    std::function<void(const ListenResult&)> callback;
};

AudioEngine::AudioEngine() : impl_(new Impl), recognizer_(new SpeechRecognizer) {}

AudioEngine::~AudioEngine() { shutdown(); }

bool AudioEngine::initialize(const ListenConfig& config) {
    if (!impl_) return false;
    EnsureThreadCom();
    config_ = config;
    lastError_.clear();
    ready_ = false;

    // 1) Validate capture for the configured source (open + immediately close).
    {
        WasapiCapture probe;
        std::string err;
        if (!probe.open(config_.source, err)) {
            lastError_ = "capture: " + err;
            ready_ = false;
            return false;
        }
        probe.close();
    }

    // 2) Speech recognition is best-effort: without it listening still works
    //    (loudness / WAV / heardSound) with backend "wasapi-only".
    if (!recognizer_) recognizer_.reset(new SpeechRecognizer());
    if (!recognizer_->ready()) {
        if (!recognizer_->initialize(config_.language)) {
            lastError_ = "speech unavailable: " + recognizer_->lastError();
        }
    }
    ready_ = true;
    return true;
}

void AudioEngine::shutdown() {
    if (!impl_) {
        ready_ = false;
        return;
    }
    stopBackground();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->callback = nullptr;
    }
    if (recognizer_) recognizer_->shutdown();
    ready_ = false;
}

ListenResult AudioEngine::listen(double seconds) {
    ListenResult r;
    if (!impl_ || !ready_) {
        r.error = "AudioEngine not initialized";
        r.backend = "none";
        r.language = config_.language;
        return r;
    }
    EnsureThreadCom();
    std::lock_guard<std::mutex> lock(impl_->mutex);

    const double targetSec = seconds > 0 ? seconds
                                         : (config_.maxSeconds > 0 ? config_.maxSeconds : 3.0);
    const double targetMs = targetSec * 1000.0;
    const double silenceStopMs = 700.0;
    const double silenceThreshold = 0.008;

    WasapiCapture capture;
    std::string err;
    if (!capture.open(config_.source, err)) {
        lastError_ = err;
        r.error = err;
        r.backend = "none";
        r.language = config_.language;
        return r;
    }

    std::vector<int16_t> pcm;
    pcm.reserve((size_t)(kTargetSampleRate * targetSec));
    double elapsedMs = 0;      // captured audio duration
    double wallStart = NowMs();
    double silenceRunMs = 0;
    double rmsSqMs = 0;        // sum(rms^2 * blockMs)
    double totalBlockMs = 0;
    double peak = 0;
    std::string pollErr;

    while (elapsedMs < targetMs) {
        WasapiCapture::BlockStats st;
        if (!capture.poll(pcm, st, pollErr)) break;
        if (st.hadData) {
            elapsedMs += st.ms;
            rmsSqMs += st.rms * st.rms * st.ms;
            totalBlockMs += st.ms;
            if (st.peak > peak) peak = st.peak;
            if (st.rms < silenceThreshold) {
                silenceRunMs += st.ms;
            } else {
                silenceRunMs = 0;
            }
            // Early stop on trailing silence, but only after the caller has had
            // a chance to start speaking (a 700 ms lead-in is not silence).
            if (silenceRunMs >= silenceStopMs && elapsedMs >= 1000.0) break;
        }
        // Don't spin: the shared-mode engine delivers packets every 5-20 ms.
        Sleep(5);
        if (NowMs() - wallStart > targetMs * 4.0 + 3000.0) break;  // safety
    }
    capture.close();

    r.durationMs = elapsedMs;
    if (totalBlockMs > 0) r.rmsAvg = std::sqrt(rmsSqMs / totalBlockMs);
    r.rmsPeak = peak;
    r.heardSound = peak > 0.01;
    r.language = config_.language;
    r.backend = "wasapi-only";
    if (!pollErr.empty()) r.error = pollErr;

    // Diagnostics (very useful when a machine has no loopback audio).
    if (!pollErr.empty() && totalBlockMs <= 0.0) {
        lastError_ = pollErr;
        r.ok = false;
        r.backend = "none";
        return r;
    }

    if (config_.saveWav && !pcm.empty()) {
        const std::string path = MakeWavPath();
        if (WriteWav16(path, pcm, kTargetSampleRate, 1)) {
            r.wavPath = path;
        } else {
            if (!r.error.empty()) r.error += "; ";
            r.error += "WAV write failed";
        }
    }

    // ---- speech recognition (best effort) ----
    if (recognizer_ && recognizer_->ready() && !pcm.empty()) {
        const size_t chunk = 1600;  // 100 ms @ 16 kHz
        for (size_t i = 0; i < pcm.size(); i += chunk) {
            const size_t n = std::min(chunk, pcm.size() - i);
            recognizer_->feedPcm16(pcm.data() + i, n);
        }
        std::string text = recognizer_->finishUtterance();
        r.transcript = text;
        r.backend = "sapi-speech";
        r.language = recognizer_->language();
    } else if (recognizer_ && !recognizer_->ready()) {
        if (!lastError_.empty()) lastError_ += "; ";
        lastError_ += "speech unavailable: " + recognizer_->lastError();
        r.transcript.clear();
        // Make the missing capability visible to the agent instead of a silent
        // empty string (the header keeps only this fixed set of fields).
        if (r.heardSound) {
            const std::string& why = recognizer_->lastError();
            r.transcript = "[STT unavailable: " + (why.empty() ? "unknown reason" : why) + "]";
        }
    }

    r.ok = true;
    return r;
}

AudioLevel AudioEngine::probeLevel(int milliseconds) {
    AudioLevel level;
    if (!impl_ || !ready_) return level;
    EnsureThreadCom();
    std::lock_guard<std::mutex> lock(impl_->mutex);

    const double targetMs = milliseconds > 0 ? (double)milliseconds : 120.0;
    WasapiCapture capture;
    std::string err;
    if (!capture.open(config_.source, err)) {
        lastError_ = err;
        return level;
    }
    double sumSqMs = 0;
    double totalMs = 0;
    double peak = 0;
    const double start = NowMs();
    std::vector<int16_t> discard;
    while (totalMs < targetMs && NowMs() - start < targetMs * 4.0 + 2000.0) {
        WasapiCapture::BlockStats st;
        std::string e;
        if (!capture.poll(discard, st, e)) {
            lastError_ = e;
            break;
        }
        discard.clear();
        if (st.hadData) {
            sumSqMs += st.rms * st.rms * st.ms;
            totalMs += st.ms;
            if (st.peak > peak) peak = st.peak;
            if (totalMs < targetMs) Sleep(std::min(10.0, targetMs - totalMs) < 1.0 ? 1 : 5);
        } else {
            Sleep(5);
        }
    }
    capture.close();
    if (totalMs > 0) level.rms = std::sqrt(sumSqMs / totalMs);
    level.peak = peak;
    level.heardSound = peak > 0.01;
    level.timestampMs = NowMs();
    return level;
}

void AudioEngine::startBackground(
    const std::function<void(const ListenResult&)>& onUtterance) {
    if (!impl_ || !ready_) return;
    stopBackground();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->callback = onUtterance;
        impl_->stop.store(false);
        impl_->running.store(true);
    }
    impl_->background = std::thread([this]() {
        while (!impl_->stop.load()) {
            ListenResult r = listen(3.0);
            if (impl_->stop.load()) break;
            const bool interesting = r.heardSound || !r.transcript.empty();
            if (interesting && impl_->callback) {
                try {
                    impl_->callback(r);
                } catch (...) {
                    // never let a user callback kill the listening thread
                }
            }
            Sleep(50);
        }
        impl_->running.store(false);
    });
}

void AudioEngine::stopBackground() {
    if (!impl_) return;
    impl_->stop.store(true);
    if (impl_->background.joinable()) {
        impl_->background.join();  // a listen() chunk is at most ~3-4 s
    }
    impl_->running.store(false);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->callback = nullptr;
}

bool AudioEngine::listening() const {
    return impl_ && impl_->running.load();
}

}  // namespace pc
