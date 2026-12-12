// paperclip/src/vision/ocr_win.cpp
// Local OCR engine: Windows.Media.Ocr (in-box WinRT OCR) accessed from MinGW
// through the raw WinRT ABI (no C++/WinRT, no Windows SDK, no .NET).
//
// Backends, tried in priority order on initialize():
//   1. "winrt-native" - in-process Windows.Media.Ocr through hand-declared ABI
//      vtables (verified by spikes/ocr: warm 1280x720 frame ~48 ms, first frame
//      ~110 ms; engine language zh-Hans-CN on this machine).
//   2. "powershell"   - fallback broker: a persistent Windows PowerShell worker
//      (Public/broker/ocr_worker.ps1, embedded below and also shipped as a file)
//      that talks one-line JSON over stdin/stdout. Slower (one PNG encode + IPC
//      per frame) but independent of the hand-written ABI.
//   3. "none"         - no backend available; lastError() explains why.
// For deterministic tests the backend can be forced with the env var
// PC_OCR_BACKEND=native|powershell (useful for the probe).
//
// ABI notes (all verified on this Windows 10 19041 machine, see spikes/ocr):
//   * WinRT interfaces: slots 0..2 IUnknown, 3..5 IInspectable, 6.. members.
//   * Generic interfaces are declared with "requires" and are NOT flattened:
//       IAsyncOperation<T> vtable: 6 put_Completed, 7 get_Completed, 8 GetResults;
//       IAsyncInfo must be obtained with QueryInterface(IID_IAsyncInfo) and has
//       get_Id(6) get_Status(7) get_ErrorCode(8) Cancel(9) Close(10).
//       IVectorView<T>: 6 GetAt, 7 get_Size, 8 IndexOf, 9 GetMany.
//   * IIDs below were verified at runtime with RoGetActivationFactory + GetIids.
//   * SoftwareBitmap is created straight from the BGRA8 bytes
//     (CryptographicBuffer.CreateFromByteArray -> SoftwareBitmap.CreateCopyFromBuffer)
//     so no image codec is involved; alpha is forced to 255 which makes
//     "premultiplied" equivalent to "straight".
//
// Coordinates: recognize() returns boxes in the ORIGINAL image coordinate space
// (the image is downscaled/upscaled internally, then boxes are mapped back).
//
// Thread safety: one OcrEngine may be called from several threads; every backend
// operation is serialized by Impl::mutex (WinRT OCR engine objects and the
// broker pipe are not thread safe).

#include <windows.h>
#include <inspectable.h>
#include <roapi.h>
#include <winstring.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <json.hpp>

#include "paperclip/core/log.h"
#include "paperclip/vision/image.h"
#include "paperclip/vision/ocr.h"

// MinGW GCC at -O2 devirtualizes the abstract WinRT ABI interfaces in this
// translation unit incorrectly (the indirect call lands on the module base and
// crashes; a raw vtable-slot call at the exact same slot works). Disabling
// devirtualization for this file is the narrow fix - it only affects calls on
// foreign COM objects here, which are always dispatched through the vtable.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC optimize("no-devirtualize")
#endif

namespace pc {
namespace {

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

std::string LowerAscii(const std::string& s) {
    std::string o = s;
    for (auto& c : o)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return o;
}

template <class T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Hand-written WinRT ABI declarations (see spikes/ocr/src/winrt_ocr_abi.h).
// Copied into this translation unit so that src/vision does not depend on the
// spike directory and include/** stays frozen.
// ---------------------------------------------------------------------------
struct IAsyncInfoAbi;
struct IOcrEngineAbi;
struct IOcrResultAbi;
struct IOcrLineAbi;
struct IOcrWordAbi;
struct ILanguageAbi;
struct ISoftwareBitmapAbi;
struct IBufferAbi;

static const GUID kIID_IAsyncInfo = {
    0x00000036, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
static const GUID kIID_IOcrEngineStatics = {
    0x5BFFA85A, 0x3384, 0x3540, {0x99, 0x40, 0x69, 0x91, 0x20, 0xD4, 0x28, 0xA8}};
static const GUID kIID_ISoftwareBitmapStatics = {
    0xDF0385DB, 0x672F, 0x4A9D, {0x80, 0x6E, 0xC2, 0x44, 0x2F, 0x34, 0x3E, 0x86}};
static const GUID kIID_ICryptographicBufferStatics = {
    0x320B7E22, 0x3CB0, 0x4CDF, {0x86, 0x63, 0x1D, 0x28, 0x91, 0x00, 0x65, 0xEB}};

struct WinRtRect {
    FLOAT X;
    FLOAT Y;
    FLOAT Width;
    FLOAT Height;
};

enum BitmapPixelFormat : int { BitmapPixelFormat_Bgra8 = 87 };

enum AsyncStatus : int {
    AsyncStatus_Started = 0,
    AsyncStatus_Completed = 1,
    AsyncStatus_Canceled = 2,
    AsyncStatus_Error = 3,
};

struct IAsyncInfoAbi : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Id(UINT32* id) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Status(AsyncStatus* status) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_ErrorCode(HRESULT* errorCode) = 0;
    virtual HRESULT STDMETHODCALLTYPE Cancel() = 0;
    virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

// IAsyncOperation<T> is generic => not flattened (see file header).
template <class TResultPtr>
struct IAsyncOperationAbi : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE put_Completed(void* handler) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Completed(void** handler) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetResults(TResultPtr* results) = 0;
};

template <class TAbi>
struct IVectorViewAbi : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE GetAt(UINT32 index, TAbi* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Size(UINT32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE IndexOf(TAbi element, UINT32* index, BOOLEAN* found) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetMany(UINT32 startIndex, UINT32 itemsSize, TAbi* items,
                                              UINT32* count) = 0;
};

struct ILanguageAbi : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_LanguageTag(HSTRING* value) = 0;
};

struct IBufferAbi : public IInspectable {};
struct ISoftwareBitmapAbi : public IInspectable {};

struct IOcrEngineAbi : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE RecognizeAsync(
        ISoftwareBitmapAbi* bitmap, IAsyncOperationAbi<IOcrResultAbi*>** operation) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_RecognizerLanguage(ILanguageAbi** value) = 0;
};

struct IOcrEngineStaticsAbi : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_MaxImageDimension(UINT32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_AvailableRecognizerLanguages(
        IVectorViewAbi<ILanguageAbi*>** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsLanguageSupported(ILanguageAbi* language,
                                                          BOOLEAN* result) = 0;
    virtual HRESULT STDMETHODCALLTYPE TryCreateFromLanguage(ILanguageAbi* language,
                                                            IOcrEngineAbi** engine) = 0;
    virtual HRESULT STDMETHODCALLTYPE TryCreateFromUserProfileLanguages(IOcrEngineAbi** engine) = 0;
};

struct IOcrResultAbi : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Lines(IVectorViewAbi<IOcrLineAbi*>** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_TextAngle(void** value) = 0;  // IReference<double>
    virtual HRESULT STDMETHODCALLTYPE get_Text(HSTRING* value) = 0;
};

struct IOcrLineAbi : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_Words(IVectorViewAbi<IOcrWordAbi*>** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Text(HSTRING* value) = 0;
};

struct IOcrWordAbi : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_BoundingRect(WinRtRect* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE get_Text(HSTRING* value) = 0;
};

// Method order verified on the installed OS: Copy(6) Convert(7) ConvertWithAlpha(8)
// CreateCopyFromBuffer(9) CreateCopyWithAlphaFromBuffer(10) ...
struct ISoftwareBitmapStaticsAbi : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Copy(ISoftwareBitmapAbi* source,
                                           ISoftwareBitmapAbi** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE Convert(ISoftwareBitmapAbi* source, BitmapPixelFormat format,
                                              ISoftwareBitmapAbi** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE ConvertWithAlpha(ISoftwareBitmapAbi* source,
                                                       BitmapPixelFormat format, int alpha,
                                                       ISoftwareBitmapAbi** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateCopyFromBuffer(IBufferAbi* source,
                                                           BitmapPixelFormat format, INT32 width,
                                                           INT32 height,
                                                           ISoftwareBitmapAbi** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateCopyWithAlphaFromBuffer(
        IBufferAbi* source, BitmapPixelFormat format, INT32 width, INT32 height, int alpha,
        ISoftwareBitmapAbi** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateCopyFromSurfaceAsync(
        void* surface, IAsyncOperationAbi<ISoftwareBitmapAbi*>** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateCopyWithAlphaFromSurfaceAsync(
        void* surface, int alpha, IAsyncOperationAbi<ISoftwareBitmapAbi*>** value) = 0;
};

// CreateFromByteArray is slot 9 (after Compare, GenerateRandom, GenerateRandomNumber).
struct ICryptographicBufferStaticsAbi : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE Compare(IBufferAbi* object1, IBufferAbi* object2,
                                              BOOLEAN* isEqual) = 0;
    virtual HRESULT STDMETHODCALLTYPE GenerateRandom(UINT32 length, IBufferAbi** buffer) = 0;
    virtual HRESULT STDMETHODCALLTYPE GenerateRandomNumber(UINT32* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE CreateFromByteArray(UINT32 valueSize, BYTE* value,
                                                          IBufferAbi** buffer) = 0;
    virtual HRESULT STDMETHODCALLTYPE CopyToByteArray(IBufferAbi* buffer, UINT32* valueSize,
                                                      BYTE** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE DecodeFromHexString(HSTRING value, IBufferAbi** buffer) = 0;
    virtual HRESULT STDMETHODCALLTYPE EncodeToHexString(IBufferAbi* buffer, HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE DecodeFromBase64String(HSTRING value, IBufferAbi** buffer) = 0;
    virtual HRESULT STDMETHODCALLTYPE EncodeToBase64String(IBufferAbi* buffer, HSTRING* value) = 0;
    virtual HRESULT STDMETHODCALLTYPE ConvertStringToBinary(HSTRING value, int encoding,
                                                           IBufferAbi** buffer) = 0;
    virtual HRESULT STDMETHODCALLTYPE ConvertBinaryToString(int encoding, IBufferAbi* buffer,
                                                           HSTRING* value) = 0;
};

// RAII HSTRING.
class HStr {
public:
    HStr() = default;
    explicit HStr(const wchar_t* s) {
        if (s) WindowsCreateString(s, (UINT32)wcslen(s), &h_);
    }
    ~HStr() { reset(); }
    HStr(const HStr&) = delete;
    HStr& operator=(const HStr&) = delete;
    HSTRING get() const { return h_; }
    void reset() {
        if (h_) {
            WindowsDeleteString(h_);
            h_ = nullptr;
        }
    }

private:
    HSTRING h_ = nullptr;
};

std::string HStringToUtf8(HSTRING hs) {
    if (!hs) return std::string();
    UINT32 len = 0;
    const wchar_t* raw = WindowsGetStringRawBuffer(hs, &len);
    return WideToUtf8(raw, (int)len);
}

// WinRT per-thread initialization: RoInitialize, cleaned up at thread exit.
struct RoThreadGuard {
    bool initialized = false;
    RoThreadGuard() {
        HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
        initialized = SUCCEEDED(hr);
    }
    ~RoThreadGuard() {
        if (initialized) RoUninitialize();
    }
};
RoThreadGuard& RoThread() {
    static thread_local RoThreadGuard guard;
    return guard;
}

bool GetActivationFactory(const wchar_t* className, const GUID& iid, void** out,
                          std::string& err) {
    HStr cls(className);
    if (!cls.get()) {
        err = "WindowsCreateString failed";
        return false;
    }
    HRESULT hr = RoGetActivationFactory(cls.get(), iid, out);
    if (FAILED(hr) || !out || !*out) {
        char buf[160];
        snprintf(buf, sizeof(buf), "RoGetActivationFactory(0x%08lX) failed for %ls",
                 (unsigned long)hr, className);
        err = buf;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Native backend: in-process Windows.Media.Ocr
// ---------------------------------------------------------------------------
struct NativeOcr {
    IOcrEngineStaticsAbi* statics = nullptr;
    ISoftwareBitmapStaticsAbi* bmpStatics = nullptr;
    ICryptographicBufferStaticsAbi* crypto = nullptr;
    IOcrEngineAbi* engine = nullptr;
    std::string language;
    UINT32 maxDim = 0;
    std::vector<std::string> available;

    void release() {
        SafeRelease(engine);
        SafeRelease(statics);
        SafeRelease(bmpStatics);
        SafeRelease(crypto);
        language.clear();
        available.clear();
        maxDim = 0;
    }

    bool init(const std::string& wantLang, std::string& err) {
        PC_LOGD("vision", "[ocr-native] init: RoThread().initialized=%d",
                RoThread().initialized ? 1 : 0);
        if (!RoThread().initialized) {
            err = "RoInitialize(MTA) failed";
            return false;
        }
        if (!GetActivationFactory(L"Windows.Media.Ocr.OcrEngine", kIID_IOcrEngineStatics,
                                  (void**)&statics, err))
            return false;
        PC_LOGD("vision", "[ocr-native] OcrEngine statics ok");
        if (!GetActivationFactory(L"Windows.Graphics.Imaging.SoftwareBitmap",
                                  kIID_ISoftwareBitmapStatics, (void**)&bmpStatics, err))
            return false;
        PC_LOGD("vision", "[ocr-native] SoftwareBitmap statics ok");
        if (!GetActivationFactory(L"Windows.Security.Cryptography.CryptographicBuffer",
                                  kIID_ICryptographicBufferStatics, (void**)&crypto, err))
            return false;
        PC_LOGD("vision", "[ocr-native] CryptographicBuffer statics ok");
        // NOTE: these virtual calls need the -fno-devirtualize pragma at the top
        // of this file. Without it GCC 16.2 at -O2 devirtualizes these abstract
        // WinRT interfaces into a bad direct call (crash at module base), while
        // the equivalent raw vtable-slot call works.
        if (FAILED(statics->get_MaxImageDimension(&maxDim))) {
            err = "get_MaxImageDimension failed";
            return false;
        }
        PC_LOGD("vision", "[ocr-native] MaxImageDimension=%lu", (unsigned long)maxDim);

        std::vector<ILanguageAbi*> langs;
        IVectorViewAbi<ILanguageAbi*>* list = nullptr;
        HRESULT langHr = statics->get_AvailableRecognizerLanguages(&list);
        PC_LOGD("vision", "[ocr-native] get_AvailableRecognizerLanguages hr=0x%08lX ptr=%p",
                (unsigned long)langHr, (void*)list);
        if (SUCCEEDED(langHr) && list) {
            UINT32 n = 0;
            list->get_Size(&n);
            PC_LOGD("vision", "[ocr-native] available languages=%lu", (unsigned long)n);
            for (UINT32 i = 0; i < n; i++) {
                ILanguageAbi* lang = nullptr;
                if (FAILED(list->GetAt(i, &lang)) || !lang) continue;
                HSTRING tag = nullptr;
                if (SUCCEEDED(lang->get_LanguageTag(&tag)) && tag) {
                    available.push_back(HStringToUtf8(tag));
                    WindowsDeleteString(tag);
                }
                langs.push_back(lang);
            }
            list->Release();
        }
        std::string langList;
        for (auto& l : available) langList += l + ",";
        PC_LOGD("vision", "[ocr-native] parsed languages=[%s]", langList.c_str());

        // Pick the requested language (exact then prefix), else zh-Hans/zh/first.
        int chosen = -1;
        if (!wantLang.empty()) {
            const std::string want = LowerAscii(wantLang);
            for (size_t i = 0; i < available.size(); i++)
                if (LowerAscii(available[i]) == want) {
                    chosen = (int)i;
                    break;
                }
            if (chosen < 0) {
                for (size_t i = 0; i < available.size(); i++) {
                    if (LowerAscii(available[i]).rfind(want, 0) == 0) {
                        chosen = (int)i;
                        break;
                    }
                }
            }
            if (chosen < 0) {
                for (auto* l : langs) l->Release();
                err = "requested OCR language not available: " + wantLang;
                return false;
            }
        } else {
            auto pickPrefix = [&](const char* prefix) {
                for (size_t i = 0; i < available.size(); i++)
                    if (LowerAscii(available[i]).rfind(prefix, 0) == 0) return (int)i;
                return -1;
            };
            chosen = pickPrefix("zh-hans");
            if (chosen < 0) chosen = pickPrefix("zh");
            if (chosen < 0 && !langs.empty()) chosen = 0;
        }

        HRESULT hr = E_FAIL;
        PC_LOGD("vision", "[ocr-native] chosen language index=%d", chosen);
        if (chosen >= 0) hr = statics->TryCreateFromLanguage(langs[(size_t)chosen], &engine);
        PC_LOGD("vision", "[ocr-native] TryCreateFromLanguage hr=0x%08lX engine=%p",
                (unsigned long)hr, (void*)engine);
        if (FAILED(hr) || !engine) {
            hr = statics->TryCreateFromUserProfileLanguages(&engine);
            PC_LOGD("vision", "[ocr-native] TryCreateFromUserProfileLanguages hr=0x%08lX engine=%p",
                    (unsigned long)hr, (void*)engine);
        }
        for (auto* l : langs) l->Release();
        if (FAILED(hr) || !engine) {
            err = "no Windows OCR engine available for the requested languages";
            return false;
        }
        ILanguageAbi* used = nullptr;
        if (SUCCEEDED(engine->get_RecognizerLanguage(&used)) && used) {
            HSTRING tag = nullptr;
            if (SUCCEEDED(used->get_LanguageTag(&tag)) && tag) {
                language = HStringToUtf8(tag);
                WindowsDeleteString(tag);
            }
            used->Release();
        }
        if (language.empty() && chosen >= 0) language = available[(size_t)chosen];
        if (language.empty()) language = "unknown";
        PC_LOGD("vision", "[ocr-native] engine ready language=%s", language.c_str());
        return true;
    }

    static RectI ToRectI(const WinRtRect& r) {
        const int x0 = (int)std::floor(r.X);
        const int y0 = (int)std::floor(r.Y);
        const int x1 = (int)std::ceil(r.X + r.Width);
        const int y1 = (int)std::ceil(r.Y + r.Height);
        return RectI(x0, y0, x1 - x0, y1 - y0);
    }

    // bgra: width*height*4 bytes, alpha ignored (forced opaque internally).
    bool recognize(const Image& img, std::vector<OcrLine>& out, std::string& err) {
        if (!engine || img.empty()) {
            err = "native OCR not initialized";
            return false;
        }
        if (maxDim > 0 && ((UINT32)img.width() > maxDim || (UINT32)img.height() > maxDim)) {
            char buf[128];
            snprintf(buf, sizeof(buf), "image %dx%d exceeds MaxImageDimension %lu", img.width(),
                     img.height(), (unsigned long)maxDim);
            err = buf;
            return false;
        }
        if (!RoThread().initialized) {
            err = "RoInitialize(MTA) failed on this thread";
            return false;
        }
        const int w = img.width();
        const int h = img.height();
        // Copy into a compact BGRA buffer with forced opaque alpha.
        std::vector<uint8_t> bgra((size_t)w * (size_t)h * 4);
        for (int y = 0; y < h; y++) {
            const uint8_t* src = img.row(y);
            uint8_t* dst = bgra.data() + (size_t)y * (size_t)w * 4;
            for (int x = 0; x < w; x++) {
                dst[(size_t)x * 4 + 0] = src[(size_t)x * 4 + 0];
                dst[(size_t)x * 4 + 1] = src[(size_t)x * 4 + 1];
                dst[(size_t)x * 4 + 2] = src[(size_t)x * 4 + 2];
                dst[(size_t)x * 4 + 3] = 255;
            }
        }

        IBufferAbi* buffer = nullptr;
        ISoftwareBitmapAbi* bitmap = nullptr;
        IAsyncOperationAbi<IOcrResultAbi*>* op = nullptr;
        IAsyncInfoAbi* info = nullptr;
        IOcrResultAbi* result = nullptr;
        bool ok = false;

        HRESULT hr = crypto->CreateFromByteArray((UINT32)bgra.size(), bgra.data(), &buffer);
        if (FAILED(hr) || !buffer) {
            err = "CryptographicBuffer::CreateFromByteArray failed";
            return false;
        }
        hr = bmpStatics->CreateCopyFromBuffer(buffer, BitmapPixelFormat_Bgra8, w, h, &bitmap);
        SafeRelease(buffer);
        if (FAILED(hr) || !bitmap) {
            char buf[96];
            snprintf(buf, sizeof(buf), "SoftwareBitmap::CreateCopyFromBuffer failed 0x%08lX",
                     (unsigned long)hr);
            err = buf;
            return false;
        }
        hr = engine->RecognizeAsync(bitmap, &op);
        SafeRelease(bitmap);
        if (FAILED(hr) || !op) {
            char buf[96];
            snprintf(buf, sizeof(buf), "IOcrEngine::RecognizeAsync failed 0x%08lX",
                     (unsigned long)hr);
            err = buf;
            return false;
        }
        // IAsyncOperation<T> is not flattened: IAsyncInfo is a separate QI.
        if (FAILED(op->QueryInterface(kIID_IAsyncInfo, (void**)&info)) || !info) {
            op->Release();
            err = "QI(IAsyncInfo) failed";
            return false;
        }
        const double deadline = NowMs() + 15000.0;
        AsyncStatus status = AsyncStatus_Started;
        for (;;) {
            HRESULT sh = info->get_Status(&status);
            if (FAILED(sh) || status != AsyncStatus_Started) break;
            if (NowMs() > deadline) {
                SafeRelease(info);
                op->Release();
                err = "RecognizeAsync timed out";
                return false;
            }
            SwitchToThread();
        }
        if (status != AsyncStatus_Completed) {
            HRESULT code = E_FAIL;
            info->get_ErrorCode(&code);
            SafeRelease(info);
            op->Release();
            char buf[96];
            snprintf(buf, sizeof(buf), "RecognizeAsync status=%d hr=0x%08lX", (int)status,
                     (unsigned long)code);
            err = buf;
            return false;
        }
        SafeRelease(info);

        hr = op->GetResults(&result);
        op->Release();
        if (FAILED(hr) || !result) {
            err = "IAsyncOperation<OcrResult>::GetResults failed";
            return false;
        }

        IVectorViewAbi<IOcrLineAbi*>* lines = nullptr;
        if (SUCCEEDED(result->get_Lines(&lines)) && lines) {
            UINT32 nLines = 0;
            lines->get_Size(&nLines);
            for (UINT32 i = 0; i < nLines; i++) {
                IOcrLineAbi* line = nullptr;
                if (FAILED(lines->GetAt(i, &line)) || !line) continue;
                OcrLine outLine;
                HSTRING text = nullptr;
                if (SUCCEEDED(line->get_Text(&text)) && text) {
                    outLine.text = HStringToUtf8(text);
                    WindowsDeleteString(text);
                }
                IVectorViewAbi<IOcrWordAbi*>* words = nullptr;
                if (SUCCEEDED(line->get_Words(&words)) && words) {
                    UINT32 nWords = 0;
                    words->get_Size(&nWords);
                    for (UINT32 j = 0; j < nWords; j++) {
                        IOcrWordAbi* word = nullptr;
                        if (FAILED(words->GetAt(j, &word)) || !word) continue;
                        OcrWord wd;
                        WinRtRect r = {0, 0, 0, 0};
                        if (SUCCEEDED(word->get_BoundingRect(&r))) wd.bounds = ToRectI(r);
                        HSTRING wt = nullptr;
                        if (SUCCEEDED(word->get_Text(&wt)) && wt) {
                            wd.text = HStringToUtf8(wt);
                            WindowsDeleteString(wt);
                        }
                        if (!wd.bounds.empty()) outLine.bounds = outLine.bounds.united(wd.bounds);
                        outLine.words.push_back(std::move(wd));
                        word->Release();
                    }
                    words->Release();
                }
                if (outLine.text.empty()) {
                    for (auto& wd : outLine.words) {
                        if (!outLine.text.empty()) outLine.text += ' ';
                        outLine.text += wd.text;
                    }
                }
                if (outLine.bounds.empty() && !outLine.words.empty())
                    outLine.bounds = outLine.words.front().bounds;
                out.push_back(std::move(outLine));
                line->Release();
            }
            lines->Release();
        }
        result->Release();
        ok = true;
        return ok;
    }
};

// ---------------------------------------------------------------------------
// PowerShell broker fallback
// ---------------------------------------------------------------------------
const char kOcrWorkerScript[] =
    "$ErrorActionPreference = 'Stop'\n"
    "[Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false)\n"
    "[Console]::InputEncoding = New-Object System.Text.UTF8Encoding($false)\n"
    "Add-Type -AssemblyName System.Runtime.WindowsRuntime\n"
    "$null = [Windows.Media.Ocr.OcrEngine, Windows.Foundation, ContentType = WindowsRuntime]\n"
    "$null = [Windows.Storage.StorageFile, Windows.Storage, ContentType = WindowsRuntime]\n"
    "$null = [Windows.Graphics.Imaging.BitmapDecoder, Windows.Graphics.Imaging, ContentType = WindowsRuntime]\n"
    "$null = [Windows.Graphics.Imaging.SoftwareBitmap, Windows.Graphics.Imaging, ContentType = WindowsRuntime]\n"
    "$asTaskGeneric = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {\n"
    "    $_.Name -eq 'AsTask' -and $_.GetParameters().Count -eq 1 -and\n"
    "    $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1' })[0]\n"
    "function AwaitResult($operation, $resultType) {\n"
    "    $asTask = $asTaskGeneric.MakeGenericMethod($resultType)\n"
    "    $task = $asTask.Invoke($null, @($operation))\n"
    "    $task.Wait(-1) | Out-Null\n"
    "    return $task.Result\n"
    "}\n"
    "$engine = [Windows.Media.Ocr.OcrEngine]::TryCreateFromUserProfileLanguages()\n"
    "if ($null -eq $engine) { [Console]::Out.WriteLine('{\"ready\":false}'); [Console]::Out.Flush(); exit 1 }\n"
    "$lang = $engine.RecognizerLanguage.LanguageTag\n"
    "[Console]::Out.WriteLine('{\"ready\":true,\"language\":\"' + $lang + '\"}')\n"
    "[Console]::Out.Flush()\n"
    "while ($true) {\n"
    "    $line = [Console]::In.ReadLine()\n"
    "    if ($null -eq $line) { break }\n"
    "    if ($line.Trim().Length -eq 0) { continue }\n"
    "    try {\n"
    "        $req = $line | ConvertFrom-Json\n"
    "        if ($req.cmd -eq 'ping') {\n"
    "            [Console]::Out.WriteLine('{\"ok\":true,\"pong\":true}')\n"
    "            [Console]::Out.Flush()\n"
    "            continue\n"
    "        }\n"
    "        if ($req.cmd -ne 'ocr') { throw 'unknown cmd' }\n"
    "        $file = AwaitResult ([Windows.Storage.StorageFile]::GetFileFromPathAsync([string]$req.path)) ([Windows.Storage.StorageFile])\n"
    "        $stream = AwaitResult ($file.OpenAsync([Windows.Storage.FileAccessMode]::Read)) ([Windows.Storage.Streams.IRandomAccessStream])\n"
    "        $decoder = AwaitResult ([Windows.Graphics.Imaging.BitmapDecoder]::CreateAsync($stream)) ([Windows.Graphics.Imaging.BitmapDecoder])\n"
    "        $bitmap = AwaitResult ($decoder.GetSoftwareBitmapAsync()) ([Windows.Graphics.Imaging.SoftwareBitmap])\n"
    "        $result = AwaitResult ($engine.RecognizeAsync($bitmap)) ([Windows.Media.Ocr.OcrResult])\n"
    "        $outLines = @()\n"
    "        foreach ($ln in $result.Lines) {\n"
    "            $ws = @()\n"
    "            foreach ($w in $ln.Words) {\n"
    "                $r = $w.BoundingRect\n"
    "                $ws += @{ text = $w.Text; x = $r.X; y = $r.Y; w = $r.Width; h = $r.Height }\n"
    "            }\n"
    "            $outLines += @{ text = $ln.Text; words = $ws }\n"
    "        }\n"
    "        $json = @{ ok = $true; lines = $outLines } | ConvertTo-Json -Depth 6 -Compress\n"
    "        [Console]::Out.WriteLine($json)\n"
    "        [Console]::Out.Flush()\n"
    "        $stream.Dispose()\n"
    "    } catch {\n"
    "        $msg = $_.Exception.Message -replace '\\\\', '/' -replace '\"', \"'\" -replace \"`r\", ' ' -replace \"`n\", ' '\n"
    "        [Console]::Out.WriteLine('{\"ok\":false,\"error\":\"' + $msg + '\"}')\n"
    "        [Console]::Out.Flush()\n"
    "    }\n"
    "}\n";

class PsWorker {
public:
    ~PsWorker() { stop(); }

    bool start(std::string& err) {
        stop();
        if (!WriteScript(err)) return false;
        if (!StartProcess(err)) {
            stop();
            return false;
        }
        std::string hello;
        if (!readLine(hello, 30000)) {
            err = "OCR worker did not report ready in time";
            stop();
            return false;
        }
        nlohmann::json j = nlohmann::json::parse(hello, nullptr, false);
        if (j.is_discarded() || !j.contains("ready") || !j.value("ready", false)) {
            err = "OCR worker handshake failed: " + hello.substr(0, 200);
            stop();
            return false;
        }
        language = j.value("language", std::string());
        // confirm bidirectional pipe
        if (!writeLine("{\"cmd\":\"ping\"}") || !readLine(hello, 10000)) {
            err = "OCR worker ping failed";
            stop();
            return false;
        }
        return true;
    }

    bool recognizePng(const std::string& pngPath, std::vector<OcrLine>& out, std::string& err) {
        nlohmann::json req;
        req["cmd"] = "ocr";
        req["path"] = pngPath;
        if (!writeLine(req.dump())) {
            err = "OCR worker stdin closed";
            return false;
        }
        std::string resp;
        if (!readLine(resp, 30000)) {
            err = "OCR worker timeout";
            return false;
        }
        nlohmann::json j = nlohmann::json::parse(resp, nullptr, false);
        if (j.is_discarded()) {
            err = "OCR worker returned invalid JSON";
            return false;
        }
        if (!j.value("ok", false)) {
            err = "OCR worker error: " + j.value("error", std::string("unknown"));
            return false;
        }
        if (!j.contains("lines") || !j["lines"].is_array()) return true;
        for (auto& ln : j["lines"]) {
            OcrLine line;
            line.text = ln.value("text", std::string());
            if (ln.contains("words") && ln["words"].is_array()) {
                for (auto& wd : ln["words"]) {
                    OcrWord w;
                    w.text = wd.value("text", std::string());
                    const double x = wd.value("x", 0.0), y = wd.value("y", 0.0);
                    const double ww = wd.value("w", 0.0), hh = wd.value("h", 0.0);
                    w.bounds = RectI((int)std::floor(x), (int)std::floor(y),
                                     (int)std::ceil(x + ww) - (int)std::floor(x),
                                     (int)std::ceil(y + hh) - (int)std::floor(y));
                    if (!w.bounds.empty()) line.bounds = line.bounds.united(w.bounds);
                    line.words.push_back(std::move(w));
                }
            }
            if (line.text.empty()) {
                for (auto& wd : line.words) {
                    if (!line.text.empty()) line.text += ' ';
                    line.text += wd.text;
                }
            }
            out.push_back(std::move(line));
        }
        return true;
    }

    void stop() {
        if (in_) {
            CloseHandle(in_);
            in_ = nullptr;
        }
        if (proc_) {
            DWORD waited = WaitForSingleObject(proc_, 2000);
            if (waited == WAIT_TIMEOUT) TerminateProcess(proc_, 1);
            CloseHandle(proc_);
            proc_ = nullptr;
        }
        if (out_) {
            CloseHandle(out_);
            out_ = nullptr;
        }
        buf_.clear();
        language.clear();
        scriptPath_.clear();
    }

    bool running() const { return proc_ != nullptr; }
    std::string language;

private:
    HANDLE in_ = nullptr;   // write end of child's stdin
    HANDLE out_ = nullptr;  // read end of child's stdout
    HANDLE proc_ = nullptr;
    std::string buf_;
    std::string scriptPath_;

    bool WriteScript(std::string& err) {
        wchar_t tmp[MAX_PATH * 2] = {0};
        DWORD n = GetTempPathW((DWORD)(sizeof(tmp) / sizeof(tmp[0])), tmp);
        if (n == 0 || n >= sizeof(tmp) / sizeof(tmp[0])) {
            err = "GetTempPath failed";
            return false;
        }
        std::wstring dir(tmp);
        // Stable name per process; rewritten on every initialize().
        wchar_t name[128];
        swprintf(name, 128, L"paperclip_ocr_worker_%lu.ps1", (unsigned long)GetCurrentProcessId());
        std::wstring path = dir + name;
        FILE* f = _wfopen(path.c_str(), L"wb");
        if (!f) {
            err = "cannot write OCR worker script";
            return false;
        }
        const char kPrefix[] = "\xEF\xBB\xBF";  // UTF-8 BOM: PowerShell 5.1 reads it as UTF-8
        fwrite(kPrefix, 1, 3, f);
        size_t len = strlen(kOcrWorkerScript);
        fwrite(kOcrWorkerScript, 1, len, f);
        fclose(f);
        scriptPath_ = WideToUtf8(path.c_str());
        return true;
    }

    bool StartProcess(std::string& err) {
        SECURITY_ATTRIBUTES sa;
        memset(&sa, 0, sizeof(sa));
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        HANDLE inR = nullptr, inW = nullptr, outR = nullptr, outW = nullptr;
        if (!CreatePipe(&inR, &inW, &sa, 0) || !CreatePipe(&outR, &outW, &sa, 0)) {
            err = "CreatePipe failed";
            return false;
        }
        SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
        HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                 OPEN_EXISTING, 0, nullptr);

        // Prefer the absolute Windows PowerShell path.
        wchar_t sysDir[MAX_PATH] = {0};
        GetSystemDirectoryW(sysDir, MAX_PATH);
        std::wstring ps = std::wstring(sysDir) +
                          L"\\WindowsPowerShell\\v1.0\\powershell.exe";
        if (GetFileAttributesW(ps.c_str()) == INVALID_FILE_ATTRIBUTES) ps = L"powershell.exe";
        std::wstring cmd = L"\"" + ps + L"\" -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" +
                           Utf8ToWide(scriptPath_) + L"\"";
        std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
        cmdBuf.push_back(0);

        STARTUPINFOW si;
        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdInput = inR;
        si.hStdOutput = outW;
        si.hStdError = (nul != INVALID_HANDLE_VALUE) ? nul : outW;
        PROCESS_INFORMATION pi;
        memset(&pi, 0, sizeof(pi));
        BOOL ok = CreateProcessW(nullptr, cmdBuf.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        CloseHandle(inR);
        CloseHandle(outW);
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        if (!ok) {
            CloseHandle(inW);
            CloseHandle(outR);
            char buf[96];
            snprintf(buf, sizeof(buf), "CreateProcess(powershell) failed %lu", (unsigned long)GetLastError());
            err = buf;
            return false;
        }
        CloseHandle(pi.hThread);
        in_ = inW;
        out_ = outR;
        proc_ = pi.hProcess;
        return true;
    }

    bool writeLine(const std::string& line) {
        if (!in_) return false;
        std::string s = line;
        s += '\n';
        DWORD written = 0;
        if (!WriteFile(in_, s.data(), (DWORD)s.size(), &written, nullptr)) return false;
        return written == (DWORD)s.size();
    }

    bool readLine(std::string& out, int timeoutMs) {
        if (!out_) return false;
        const DWORD start = GetTickCount();
        for (;;) {
            const size_t pos = buf_.find('\n');
            if (pos != std::string::npos) {
                std::string line = buf_.substr(0, pos);
                buf_.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.size() >= 3 && (unsigned char)line[0] == 0xEF &&
                    (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF)
                    line.erase(0, 3);
                out = line;
                return true;
            }
            if (buf_.size() >= 3 && (unsigned char)buf_[0] == 0xEF &&
                (unsigned char)buf_[1] == 0xBB && (unsigned char)buf_[2] == 0xBF)
                buf_.erase(0, 3);
            DWORD avail = 0;
            if (!PeekNamedPipe(out_, nullptr, 0, nullptr, &avail, nullptr)) return false;
            if (avail > 0) {
                char tmp[8192];
                DWORD toRead = avail < sizeof(tmp) ? avail : (DWORD)sizeof(tmp);
                DWORD got = 0;
                if (!ReadFile(out_, tmp, toRead, &got, nullptr) || got == 0) return false;
                buf_.append(tmp, got);
                continue;
            }
            if ((DWORD)(GetTickCount() - start) > (DWORD)timeoutMs) return false;
            Sleep(2);
        }
    }
};

}  // namespace

// ===========================================================================
// OcrEngine::Impl
// ===========================================================================
struct OcrEngine::Impl {
    std::mutex mutex;  // serializes all backend calls
    NativeOcr native;
    PsWorker ps;
    std::string backend = "none";
    int tempCounter = 0;

    // ---- helpers (called with mutex held) ----
    void releaseAll() {
        native.release();
        ps.stop();
        backend = "none";
    }

    bool initNative(const std::string& langTag, std::string& err) {
        return native.init(langTag, err);
    }

    bool initPowerShell(std::string& err) { return ps.start(err); }

    std::string TempPngPath() {
        wchar_t tmp[MAX_PATH * 2] = {0};
        DWORD n = GetTempPathW((DWORD)(sizeof(tmp) / sizeof(tmp[0])), tmp);
        if (n == 0) return std::string();
        char name[160];
        snprintf(name, sizeof(name), "pc_ocr_%lu_%d.png", (unsigned long)GetCurrentProcessId(),
                 ++tempCounter);
        return WideToUtf8(tmp) + name;
    }

    bool recognizePowerShell(const Image& work, std::vector<OcrLine>& out, std::string& err) {
        if (!ps.running()) {
            err = "PowerShell OCR worker not running";
            return false;
        }
        // PNG (RGB24: correct channel order for stb) via a temp file.
        Image rgb = work.convert(PixelFormat::RGB24);
        if (rgb.empty()) {
            err = "image conversion failed";
            return false;
        }
        std::vector<uint8_t> png = rgb.encodePng();
        if (png.empty()) {
            err = "PNG encoding failed";
            return false;
        }
        const std::string path = TempPngPath();
        if (path.empty()) {
            err = "no temp dir";
            return false;
        }
        FILE* f = fopen(path.c_str(), "wb");
        if (!f) {
            err = "cannot write temp PNG";
            return false;
        }
        fwrite(png.data(), 1, png.size(), f);
        fclose(f);
        std::vector<OcrLine> raw;
        bool ok = ps.recognizePng(path, raw, err);
        DeleteFileA(path.c_str());
        if (ok) out.insert(out.end(), raw.begin(), raw.end());
        return ok;
    }
};

// ===========================================================================
// OcrEngine
// ===========================================================================
OcrEngine::OcrEngine() : impl_(new Impl()) {}

OcrEngine::~OcrEngine() { shutdown(); }

bool OcrEngine::available() {
    static std::atomic<int> cached(-1);
    int v = cached.load();
    if (v >= 0) return v != 0;
    wchar_t winDir[MAX_PATH] = {0};
    GetWindowsDirectoryW(winDir, MAX_PATH);
    std::wstring dll = std::wstring(winDir) + L"\\System32\\Windows.Media.Ocr.dll";
    int ok = (GetFileAttributesW(dll.c_str()) != INVALID_FILE_ATTRIBUTES) ? 1 : 0;
    cached.store(ok);
    return ok != 0;
}

bool OcrEngine::initialize(const std::string& langTag) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (ready_) return true;
    lastError_.clear();

    const char* forced = getenv("PC_OCR_BACKEND");
    // Native in-process OCR is the primary backend (verified: 14 ms init,
    // ~73 ms warm 1280x720 frame, zh-Hans-CN; see the -fno-devirtualize note at
    // the top of this file - that pragma is what made it stable).
    // PC_OCR_BACKEND=powershell forces the fallback broker; =none disables OCR.
    const bool wantNative = !(forced && _stricmp(forced, "powershell") == 0);
    const bool wantPs = !(forced && _stricmp(forced, "none") == 0);

    if (wantNative) {
        std::string err;
        if (impl_->initNative(langTag, err)) {
            impl_->backend = "winrt-native";
            backend_ = impl_->backend;
            language_ = impl_->native.language;
            ready_ = true;
            return true;
        }
        lastError_ = "winrt-native: " + err;
    }
    if (wantPs) {
        std::string err;
        if (impl_->initPowerShell(err)) {
            impl_->backend = "powershell";
            backend_ = impl_->backend;
            language_ = impl_->ps.language;
            ready_ = true;
            return true;
        }
        if (!lastError_.empty()) lastError_ += "; ";
        lastError_ += "powershell: " + err;
    }
    impl_->releaseAll();
    impl_->backend = "none";
    backend_ = "none";
    ready_ = false;
    if (lastError_.empty()) lastError_ = "no OCR backend available";
    return false;
}

void OcrEngine::shutdown() {
    if (!impl_) {
        ready_ = false;
        return;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->releaseAll();
    ready_ = false;
    backend_ = "none";
    language_.clear();
}

std::vector<OcrLine> OcrEngine::recognize(const Image& image, const OcrOptions& options) {
    std::vector<OcrLine> out;
    if (image.empty()) {
        lastError_ = "recognize: empty image";
        return out;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!ready_) {
        lastError_ = "recognize: engine not initialized";
        return out;
    }
    const double t0 = NowMs();

    // Work in BGRA8 (native path) - the PowerShell path converts to RGB24 later.
    Image work = image.format() == PixelFormat::BGRA8 ? image : image.convert(PixelFormat::BGRA8);
    if (work.empty()) {
        lastError_ = "recognize: image conversion failed";
        lastRecognizeMs_ = NowMs() - t0;
        return out;
    }

    // Downscale wide frames (Windows OCR gets slow / has a pixel limit) and
    // upscale tiny crops (UI text is small). Coordinates are mapped back below.
    const int maxW = options.maxWidth > 0 ? options.maxWidth : 1600;
    if (work.width() > maxW) {
        work = work.scaledToWidth(maxW);
    } else if (options.upscaleSmall && work.width() > 8 && work.width() < 640) {
        int nw = work.width() * 2;
        int nh = work.height() * 2;
        const int cap = 4000;
        if (nw > cap || nh > cap) {
            const double s = (double)cap / (double)(nw > nh ? nw : nh);
            nw = (int)(nw * s);
            nh = (int)(nh * s);
        }
        work = work.scaledTo(nw, nh);
    }
    if (work.empty()) {
        lastError_ = "recognize: scaling failed";
        lastRecognizeMs_ = NowMs() - t0;
        return out;
    }

    std::string err;
    bool ok = false;
    if (impl_->backend == "winrt-native") {
        ok = impl_->native.recognize(work, out, err);
    } else if (impl_->backend == "powershell") {
        ok = impl_->recognizePowerShell(work, out, err);
    } else {
        err = "no backend";
    }
    if (!ok) {
        lastError_ = err;
        out.clear();
        lastRecognizeMs_ = NowMs() - t0;
        return out;
    }

    // Map boxes from the scaled working image back to original image coords.
    const double sx = (double)image.width() / (double)work.width();
    const double sy = (double)image.height() / (double)work.height();
    if (sx != 1.0 || sy != 1.0) {
        auto mapRect = [&](const RectI& r) {
            const int x0 = (int)std::lround(r.x * sx);
            const int y0 = (int)std::lround(r.y * sy);
            const int x1 = (int)std::lround((r.x + r.w) * sx);
            const int y1 = (int)std::lround((r.y + r.h) * sy);
            return RectI(x0, y0, x1 - x0, y1 - y0);
        };
        for (auto& line : out) {
            for (auto& word : line.words) word.bounds = mapRect(word.bounds);
            line.bounds = mapRect(line.bounds);
            if (line.bounds.empty() && !line.words.empty()) line.bounds = line.words.front().bounds;
        }
    }
    lastError_.clear();
    lastRecognizeMs_ = NowMs() - t0;
    return out;
}

void OcrEngine::annotate(Snapshot& snapshot, const OcrOptions& options) {
    if (snapshot.frame.empty()) return;
    std::vector<OcrLine> lines = recognize(snapshot.frame, options);
    snapshot.ocrLines.reserve(snapshot.ocrLines.size() + lines.size());
    for (auto& line : lines) snapshot.ocrLines.push_back(std::move(line));
    snapshot.ocrMs = lastRecognizeMs_;
}

}  // namespace pc
