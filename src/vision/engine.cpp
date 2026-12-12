// paperclip/src/vision/engine.cpp
// VisionEngine - the local perception + interaction facade.
//
// Pipeline for perceive():
//   ScreenCapture (DXGI / GDI)
//     -> Snapshot metadata (origin / cursor / foreground window)
//     -> UIA element tree (authoritative, exact bounds, invokable)
//     -> OCR text lines (local Windows.Media.Ocr when available)
//     -> CV rectangles + text lines (pixel layer, fills the gaps UIA cannot see)
//     -> merge + dedup + coordinate normalisation -> Snapshot
//
// Interaction always goes through grounding (find -> element) and is followed by
// local verification, so the agent never blindly clicks guessed pixels.
#include "paperclip/vision/engine.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <future>
#include <sstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"
#include "paperclip/net/base64.h"
#include "paperclip/platform/input.h"
#include "paperclip/platform/screen.h"

namespace pc {

namespace {

constexpr const char* kTag = "vision";

// A click target smaller than this is probably an icon fragment.
constexpr int kMinTargetSize = 4;

RectI elementClickRect(const Element& e) {
    RectI r = e.screenBounds;
    if (r.w < kMinTargetSize) r.w = kMinTargetSize;
    if (r.h < kMinTargetSize) r.h = kMinTargetSize;
    // Keep the click inside the element: an element that is partially off-screen (or whose cached
    // rectangle went stale) used to be clicked at its raw centre, which for a clipped control is a
    // point outside the window — the pointer clamp then reported a plausible, wrong click.
    const int insetX = std::min(4, std::max(0, r.w / 4));
    const int insetY = std::min(4, std::max(0, r.h / 4));
    if (r.w - insetX * 2 > 0 && r.h - insetY * 2 > 0) {
        r.x += insetX;
        r.y += insetY;
        r.w -= insetX * 2;
        r.h -= insetY * 2;
    }
    return r;
}

PointI elementClickPoint(const Element& e) { return elementClickRect(e).center(); }

Role guessCvRole(const RectI& box, float score, const RectI& screen) {
    const double aspect = box.aspect();
    const double areaRatio = (double)box.area() / std::max(1, screen.area());
    if (areaRatio > 0.45) return Role::Pane;
    if (box.h <= 56 && box.w <= 260 && score >= 0.35f) return Role::Button;
    if (aspect > 3.5 && box.h <= 60) return Role::Edit;
    if (aspect > 8.0 && box.h <= 28) return Role::Text;
    return Role::Pane;
}

bool overlapsAny(const RectI& box, const std::vector<Element>& refs, double iouThreshold) {
    for (const auto& e : refs) {
        if (e.bounds.empty()) continue;
        if (rectIoU(box, e.bounds) >= iouThreshold) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Win32 child-window element source.
//
// Classic Win32 controls (buttons, edits, static labels, list boxes...) are not
// always reachable through UIA in a timely manner, but they are perfectly
// enumerable with EnumChildWindows: exact rectangles, exact window text, instant.
// This is the second-most precise grounding source after UIA and costs ~1ms,
// which makes it the workhorse for classic desktop apps and game launchers.
// ---------------------------------------------------------------------------
struct Win32Child {
    HWND hwnd = nullptr;
    std::string className;
    std::string text;
    RectI screen;
    bool visible = false;
    bool enabled = false;
};

// Cross-process WM_GETTEXT must not block: a hung target thread would freeze
// the whole perception pipeline. Use a short SendMessageTimeout budget instead.
std::string queryChildText(HWND hwnd, int timeoutMs = 60) {
    wchar_t buffer[512] = {};
    DWORD_PTR result = 0;
    const LRESULT len = SendMessageTimeoutW(hwnd, WM_GETTEXT, (WPARAM)511, (LPARAM)buffer,
                                            SMTO_ABORTIFHUNG | SMTO_BLOCK, (UINT)timeoutMs, &result);
    if (len <= 0) return std::string();
    size_t n = (size_t)((intptr_t)result <= 511 ? (intptr_t)result : 511);
    while (n > 0 && buffer[n - 1] == L'\0') n--;
    return wideToUtf8(std::wstring(buffer, n));
}

BOOL CALLBACK collectChildProc(HWND child, LPARAM ctx) {
    auto* out = (std::vector<Win32Child>*)ctx;
    if (!IsWindowVisible(child)) return TRUE;
    RECT r{};
    if (!GetWindowRect(child, &r)) return TRUE;
    const int w = r.right - r.left;
    const int h = r.bottom - r.top;
    if (w <= 1 || h <= 1 || w > 8000 || h > 8000) return TRUE;
    Win32Child c;
    c.hwnd = child;
    wchar_t cls[128] = {0};
    GetClassNameW(child, cls, 127);
    c.className = wideToUtf8(cls);
    c.text = queryChildText(child);
    c.screen = RectI(r.left, r.top, w, h);
    c.visible = true;
    c.enabled = IsWindowEnabled(child) != FALSE;
    out->push_back(std::move(c));
    return TRUE;
}

Role roleFromWindowClass(const std::string& cls) {
    if (_stricmp(cls.c_str(), "Button") == 0) return Role::Button;
    if (_stricmp(cls.c_str(), "Edit") == 0) return Role::Edit;
    if (_stricmp(cls.c_str(), "RichEdit20W") == 0 || _stricmp(cls.c_str(), "RichEdit50W") == 0)
        return Role::Edit;
    if (_stricmp(cls.c_str(), "Static") == 0) return Role::Text;
    if (_stricmp(cls.c_str(), "ComboBox") == 0 || _stricmp(cls.c_str(), "ComboBoxEx32") == 0)
        return Role::ComboBox;
    if (_stricmp(cls.c_str(), "ListBox") == 0 || _stricmp(cls.c_str(), "SysListView32") == 0)
        return Role::List;
    if (_stricmp(cls.c_str(), "SysTreeView32") == 0) return Role::List;
    if (_stricmp(cls.c_str(), "SysTabControl32") == 0) return Role::Tab;
    if (_stricmp(cls.c_str(), "msctls_trackbar32") == 0) return Role::Slider;
    if (_stricmp(cls.c_str(), "msctls_progress32") == 0) return Role::ProgressBar;
    if (_stricmp(cls.c_str(), "msctls_statusbar32") == 0) return Role::StatusBar;
    if (_stricmp(cls.c_str(), "ScrollBar") == 0) return Role::ScrollBar;
    if (_stricmp(cls.c_str(), "SysHeader32") == 0) return Role::Header;
    if (_stricmp(cls.c_str(), "#32770") == 0) return Role::Dialog;
    if (_stricmp(cls.c_str(), "ToolbarWindow32") == 0) return Role::Toolbar;
    return Role::Other;
}

uint32_t capsFromRole(Role role) {
    switch (role) {
        case Role::Button: case Role::ToggleButton: case Role::SplitButton:
            return CapInvoke | CapFocus;
        case Role::Edit: case Role::ComboBox:
            return CapSetValue | CapText | CapFocus;
        case Role::Checkbox: case Role::Radio:
            return CapToggle | CapFocus | CapInvoke;
        case Role::List: case Role::Tab: case Role::ScrollBar:
            return CapSelect | CapScroll | CapFocus;
        case Role::Text: case Role::Label:
            return CapText;
        case Role::Slider:
            return CapRange | CapSetValue;
        default:
            return CapNone;
    }
}

// Finds the static label that visually belongs to an edit/combo box (typically
// placed to its left on the same row) and returns it as the element's helpText.
const Win32Child* findAssociatedLabel(const Win32Child& target, const std::vector<Win32Child>& all) {
    const Win32Child* best = nullptr;
    int bestScore = 1 << 30;
    for (const auto& c : all) {
        if (&c == &target) continue;
        if (c.text.empty()) continue;
        if (c.className != "Static") continue;
        const int vCenterLabel = c.screen.y + c.screen.h / 2;
        const int vCenterEdit = target.screen.y + target.screen.h / 2;
        if (std::abs(vCenterLabel - vCenterEdit) > target.screen.h) continue;
        const int dx = target.screen.x - c.screen.right();
        if (dx < -8 || dx > 260) continue;  // label should sit left of the control
        const int score = std::abs(dx) + std::abs(vCenterLabel - vCenterEdit) * 2;
        if (score < bestScore) {
            bestScore = score;
            best = &c;
        }
    }
    return best;
}

void appendWin32Elements(const Snapshot& snapshot, std::vector<Element>& out) {
    HWND fg = static_cast<HWND>(platform::rootWindow(GetForegroundWindow()));
    if (!fg) return;
    std::vector<Win32Child> children;
    children.reserve(64);
    EnumChildWindows(fg, collectChildProc, (LPARAM)&children);
    if (children.empty()) return;

    // The foreground window itself as a container element.
    {
        RECT wr{};
        if (GetWindowRect(fg, &wr)) {
            Element e;
            e.source = ElementSource::Win32;
            e.role = Role::Dialog;
            e.screenBounds = RectI(wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top);
            e.text = snapshot.foregroundTitle;
            e.className = snapshot.foregroundClass;
            e.context = snapshot.foregroundTitle;
            out.push_back(std::move(e));
        }
    }

    for (const auto& c : children) {
        Element e;
        e.source = ElementSource::Win32;
        e.role = roleFromWindowClass(c.className);
        e.screenBounds = c.screen;
        e.className = c.className;
        e.enabled = c.enabled;
        e.visible = c.visible;
        e.caps = capsFromRole(e.role);
        e.sourceConfidence = 0.95f;
        e.context = snapshot.foregroundTitle;
        if (e.role == Role::Edit || e.role == Role::ComboBox) {
            e.value = c.text;
            const Win32Child* label = findAssociatedLabel(c, children);
            if (label) e.helpText = label->text;
            if (e.value.empty() && label) e.text = label->text;  // lets "用户名输入框" ground directly
        } else {
            e.text = c.text;
        }
        // Skip unlabeled decoration controls; they add noise without grounding value.
        if (e.text.empty() && e.helpText.empty() && e.value.empty() &&
            (e.role == Role::Other || e.role == Role::Text))
            continue;
        out.push_back(std::move(e));
    }
}

}  // namespace

// ============================================================
// Impl
// ============================================================
struct VisionEngine::Impl {
    // Recursive: an action takes the lock, then verifies via perceiveQuick() on the
    // same thread. Using a plain mutex here deadlocks on itself.
    std::recursive_mutex perceiveMutex;
    mutable std::mutex snapshotMutex;

    Snapshot lastSnapshot;
    Snapshot lastBefore;          // snapshot captured before the last action
    ActionRecord lastAction;
    std::string lastTarget;
    int lastElementId = -1;
    bool lastActionDone = false;

    EngineStats stats;
    double sumPerceive = 0, sumCapture = 0, sumUia = 0, sumOcr = 0, sumCv = 0;
    uint64_t sumCount = 0;

    // Expensive sources are cached while the screen does not change. Static
    // desktops are the common case, so this turns a 220ms perceive into ~2ms.
    std::vector<Element> cachedUia;
    std::vector<OcrLine> cachedOcr;
    uint64_t cachedFrameSeq = 0;
    bool hasCachedFrame = false;
    double cachedUiaAtMs = 0;
    double cachedOcrAtMs = 0;

    int slowUiaRefreshes = 0;   // consecutive refreshes above the slow threshold
    bool uiaWarnedSlow = false;

    // Self-exclusion (Studio looks through its own window).
    void* selfExcludedHwnd = nullptr;
    platform::WindowInfo lastRealForeground;
    bool hasLastRealForeground = false;

    bool ocrInitTried = false;
    bool ocrAvailable = false;
    bool uiaAvailable = false;

    int workerThreads = 2;

    void recordTimings(const Snapshot& s) {
        sumPerceive += s.totalMs;
        sumCapture += s.captureMs;
        sumUia += s.uiaMs;
        sumOcr += s.ocrMs;
        sumCv += s.cvMs;
        sumCount++;
        stats.snapshots++;
        if (sumCount > 0) {
            stats.avgPerceiveMs = sumPerceive / (double)sumCount;
            stats.avgCaptureMs = sumCapture / (double)sumCount;
            stats.avgUiaMs = sumUia / (double)sumCount;
            stats.avgOcrMs = sumOcr / (double)sumCount;
            stats.avgCvMs = sumCv / (double)sumCount;
        }
    }
};

// ============================================================
// Lifecycle
// ============================================================
VisionEngine::VisionEngine() : impl_(new Impl) {}

VisionEngine::~VisionEngine() {
    shutdown();
}

bool VisionEngine::initialize(const VisionConfig& config) {
    config_ = config;
    if (!config_.enabled) {
        PC_LOGW(kTag, "vision engine disabled by config");
        return false;
    }

    platform::enableDpiAwareness();

    // ---- capture ----
    capture_.reset(new ScreenCapture());
    CaptureConfig ccfg;
    ccfg.backend = config_.dxgi ? CaptureBackend::Auto : CaptureBackend::Gdi;
    ccfg.outputIndex = config_.outputIndex;
    ccfg.includeCursor = config_.includeCursor;
    if (!capture_->initialize(ccfg)) {
        PC_LOGE(kTag, "capture init failed: %s", capture_->lastError().c_str());
    } else {
        impl_->stats.captureBackend = capture_->stats().backendName;
        PC_LOGI(kTag, "capture ready: %s %dx%d", impl_->stats.captureBackend.c_str(),
                capture_->desktopBounds().w, capture_->desktopBounds().h);
    }

    // ---- UIA ----
    uia_.reset(new UiaModel());
    impl_->uiaAvailable = UiaModel::available() && config_.enableUia && uia_->initialize();
    if (impl_->uiaAvailable) {
        // No blocking calibration here: the first foreground refresh may cost
        // seconds while Windows activates the cross-process accessibility bridge
        // (measured 0.4-4.4s on a cold desktop). That cost is paid once, inside
        // the first perceive() call - which callers run on a worker thread.
        PC_LOGI(kTag, "uia ready (cold-start activation deferred to first perceive)");
    }
    impl_->stats.uiaAvailable = impl_->uiaAvailable;

    // ---- OCR (lazy when configured) ----
    ocr_.reset(new OcrEngine());
    impl_->ocrAvailable = false;
    impl_->ocrInitTried = false;
    if (config_.enableOcr && !config_.ocrOnDemand) {
        impl_->ocrInitTried = true;
        impl_->ocrAvailable = ocr_->initialize();
        impl_->stats.ocrAvailable = impl_->ocrAvailable;
        impl_->stats.ocrBackend = ocr_->backendName();
        PC_LOGI(kTag, "ocr %s backend=%s lang=%s", impl_->ocrAvailable ? "ready" : "unavailable",
                ocr_->backendName().c_str(), ocr_->language().c_str());
    } else {
        PC_LOGI(kTag, "ocr deferred (on-demand=%d, enabled=%d)", (int)config_.ocrOnDemand,
                (int)config_.enableOcr);
    }

    // ---- memory ----
    memory_.reset(new Memory());
    if (!memory_->initialize(resolveAppPath("UserData/paperclip.db")))
        PC_LOGW(kTag, "memory db unavailable, grounding memory disabled");
    resolver_.attachMemory(memory_.get());

    // ---- recorder ----
    recorder_.reset(new Recorder());

    impl_->workerThreads = std::max(1, config_.workerThreads);
    ready_ = capture_ && capture_->ready();
    if (!ready_) PC_LOGW(kTag, "vision engine initialized without capture backend");
    return ready_;
}

void VisionEngine::shutdown() {
    if (!impl_) return;
    ready_ = false;
    if (recorder_) recorder_->stop();
    if (memory_) memory_->shutdown();
    if (ocr_) ocr_->shutdown();
    if (uia_) uia_->shutdown();
    if (capture_) capture_->shutdown();
    PC_LOGI(kTag, "vision engine shutdown");
}

int VisionEngine::workerThreads() const { return impl_ ? impl_->workerThreads : 1; }

// ============================================================
// Perception
// ============================================================
Snapshot VisionEngine::perceive(const PerceiveOptions& options) {
    Snapshot snapshot;
    if (!ready_ || !capture_) return snapshot;

    std::lock_guard<std::recursive_mutex> lock(impl_->perceiveMutex);
    const double tStart = nowMs();

    // ---- 1. capture ----
    Frame frame;
    if (options.scopedFrame) {
        if (!options.scopedHwnd || platform::foregroundWindow().hwnd != options.scopedHwnd)
            return snapshot;
        frame = *options.scopedFrame;
    } else if (options.wantFrame || impl_->lastSnapshot.frame.empty()) {
        const double t0 = nowMs();
        bool got = false;
        if (!options.roi.empty()) {
            got = capture_->grabRegion(frame, options.roi, options.timeoutMs);
        } else {
            got = capture_->grab(frame, options.timeoutMs);
        }
        snapshot.captureMs = nowMs() - t0;
        if (!got) {
            PC_LOGW(kTag, "capture failed: %s", capture_->lastError().c_str());
        }
    } else {
        frame = Frame{};
        frame.image = impl_->lastSnapshot.frame;
        frame.screenOrigin = impl_->lastSnapshot.screenOrigin;
        frame.cursor = impl_->lastSnapshot.cursor;
        frame.cursorVisible = impl_->lastSnapshot.cursorVisible;
    }

    if (frame.image.empty() && !options.scopedFrame) {
        snapshot.totalMs = nowMs() - tStart;
        return snapshot;
    }

    snapshot.frame = frame.image;
    snapshot.screenOrigin = frame.screenOrigin;
    snapshot.screenW = frame.image.width();
    snapshot.screenH = frame.image.height();
    snapshot.cursor = frame.cursor;
    snapshot.cursorVisible = frame.cursorVisible;
    snapshot.screenSeq = frame.seq;
    snapshot.timestampMs = frame.timestampMs;

    // ---- 2. foreground window metadata ----
    platform::WindowInfo fg = platform::foregroundWindow();
    if (options.scopedFrame && fg.hwnd != options.scopedHwnd) return {};
    if (!options.scopedFrame && impl_->selfExcludedHwnd && fg.hwnd == impl_->selfExcludedHwnd) {
        // We are on screen ourselves: look through to the real application.
        if (impl_->hasLastRealForeground && impl_->lastRealForeground.hwnd) {
            fg = impl_->lastRealForeground;
        } else {
            for (const auto& w : platform::listWindows()) {
                if (w.hwnd == impl_->selfExcludedHwnd || !w.visible || w.title.empty()) continue;
                fg = w;
                break;
            }
        }
    } else if (fg.hwnd && fg.hwnd != impl_->selfExcludedHwnd) {
        impl_->lastRealForeground = fg;
        impl_->hasLastRealForeground = true;
    }
    snapshot.foregroundTitle = fg.title;
    snapshot.foregroundClass = fg.className;
    snapshot.foregroundProcess = fg.processName;
    snapshot.foregroundWindow = fg.bounds;
    if (fg.bounds.contains(frame.cursor)) {
        // keep as-is: bounds are desktop coordinates
    }

    const bool wantOcr = !frame.image.empty() && options.wantOcr && config_.enableOcr && !options.quick;
    const bool wantUia = options.wantUia && impl_->uiaAvailable;
    const bool wantCv = !frame.image.empty() && options.wantCv && config_.enableCv && !options.quick;

    // ---- 2b. Launch the slow branches (OCR / CV) on worker threads while this
    // thread walks the accessibility tree. The three sources are independent and
    // together they dominate perception latency; running them in parallel takes
    // perceive() from ~sum(UIA+OCR+CV) down to ~max(UIA, OCR).
    const bool frameUnchanged = !options.scopedFrame && impl_->hasCachedFrame && frame.seq == impl_->cachedFrameSeq;

    struct CvAsyncResult {
        std::vector<cv::RectCandidate> rects;
        std::vector<cv::TextLine> lines;
        double scaleBack = 1.0;
        double ms = 0;
    };
    std::future<std::vector<OcrLine>> ocrFuture;
    Image ocrInput;
    RectI ocrCrop;
    double ocrBackScale = 1.0;
    bool ocrAsync = false;
    std::future<CvAsyncResult> cvFuture;

    if (wantOcr) {
        bool available = impl_->ocrAvailable;
        if (!available && config_.ocrOnDemand && !impl_->ocrInitTried && ocr_) {
            impl_->ocrInitTried = true;
            available = ocr_->initialize();
            impl_->ocrAvailable = available;
            impl_->stats.ocrAvailable = available;
            impl_->stats.ocrBackend = ocr_->backendName();
            if (available) PC_LOGI(kTag, "ocr lazily initialised backend=%s", ocr_->backendName().c_str());
        }
        const bool ocrCacheValid = available && frameUnchanged && !impl_->cachedOcr.empty() &&
                                   (nowMs() - impl_->cachedOcrAtMs) < 1000.0;
        if (ocrCacheValid) {
            snapshot.ocrLines = impl_->cachedOcr;
            snapshot.ocrMs = 0;
            PC_LOGD(kTag, "ocr cache hit (frame unchanged) n=%zu", snapshot.ocrLines.size());
        } else if (available) {
            OcrOptions oopt;
            oopt.maxWidth = std::max(1280, config_.ocrMaxWidth);
            // OCR quality trick: recognise the foreground window (not the whole
            // desktop) and upscale it. Windows OCR needs ~12px glyph height and
            // UI text is usually 11-14px, so a 2x crop is a big accuracy win.
            ocrInput = snapshot.frame;
            if (!snapshot.foregroundWindow.empty()) {
                RectI fw(snapshot.foregroundWindow.x - snapshot.screenOrigin.x,
                         snapshot.foregroundWindow.y - snapshot.screenOrigin.y,
                         snapshot.foregroundWindow.w, snapshot.foregroundWindow.h);
                ocrCrop = fw.intersect(snapshot.frame.bounds());
                if (ocrCrop.area() > snapshot.frame.bounds().area() / 20) {
                    ocrInput = snapshot.frame.crop(ocrCrop);
                } else {
                    ocrCrop = RectI();
                }
            }
            if (ocrInput.width() < 1400) {
                const int targetW = std::min(1920, ocrInput.width() * 2);
                ocrInput = ocrInput.scaledToWidth(targetW);
                ocrBackScale = (double)targetW /
                               (double)(ocrCrop.empty() ? snapshot.frame.width() : ocrCrop.w);
            } else {
                ocrBackScale = (double)ocrInput.width() /
                               (double)(ocrCrop.empty() ? snapshot.frame.width() : ocrCrop.w);
            }
            OcrEngine* ocr = ocr_.get();
            Image inputCopy = ocrInput;
            ocrFuture = std::async(std::launch::async, [ocr, inputCopy, oopt]() mutable {
                return ocr->recognize(inputCopy, oopt);
            });
            ocrAsync = true;
        }
    }

    if (wantCv) {
        Image frameCopy = snapshot.frame;
        RectI roi = options.roi;
        cvFuture = std::async(std::launch::async, [frameCopy, roi]() {
            CvAsyncResult res;
            const double t0 = nowMs();
            Image gray = frameCopy.toGray();
            if (!gray.empty()) {
                const int detectWidth = std::min(gray.width(), 1280);
                res.scaleBack = (double)gray.width() / detectWidth;
                Image det = detectWidth < gray.width() ? gray.scaledToWidth(detectWidth) : gray;
                RectI detRoi;
                if (!roi.empty()) {
                    detRoi = RectI((int)(roi.x / res.scaleBack), (int)(roi.y / res.scaleBack),
                                   (int)(roi.w / res.scaleBack), (int)(roi.h / res.scaleBack));
                }
                res.rects = cv::detectRectangles(det, detRoi, 8, 2000);
                res.lines = cv::detectTextLines(det, detRoi, 8, 80);
            }
            res.ms = nowMs() - t0;
            return res;
        });
    }

    // ---- 3. UIA (authoritative elements, bound first so ids stay stable) ----
    const bool uiaCacheValid = impl_->uiaAvailable && frameUnchanged && !impl_->cachedUia.empty() &&
                               (nowMs() - impl_->cachedUiaAtMs) < 1000.0;
    if (wantUia && uiaCacheValid) {
        snapshot.elements = impl_->cachedUia;
        snapshot.uiaMs = 0;
        PC_LOGD(kTag, "uia cache hit (frame unchanged) n=%zu", snapshot.elements.size());
    } else if (wantUia) {
        const double t0 = nowMs();
        UiaOptions uopt;
        // Foreground subtree only: whole-desktop FindAll costs ~230ms and is
        // rarely needed (measured in spikes/uia). Full desktop scan can be
        // requested through config later.
        uopt.fullDesktop = false;
        uopt.foregroundOnly = true;
        uopt.includeOffscreen = false;
        uopt.maxElements = 2500;
        uopt.targetHwnd = fg.hwnd;
        uopt.bypassSnapshotCache = options.scopedFrame != nullptr;
        int n = uia_->refresh(uopt);
        snapshot.uiaMs = nowMs() - t0;
        const auto& uiaElems = uia_->elements();
        snapshot.elements.reserve(uiaElems.size() + 64);
        for (const auto& e : uiaElems) {
            Element copy = e;
            copy.parent = -1;
            snapshot.elements.push_back(std::move(copy));
        }
        PC_LOGD(kTag, "uia refresh n=%d in %.1fms", n, snapshot.uiaMs);
        // Degrade only when UIA is *consistently* slow: the very first call pays
        // the one-time cross-process accessibility activation cost.
        if (snapshot.uiaMs > 2500.0) {
            if (++impl_->slowUiaRefreshes >= 3 && impl_->uiaAvailable) {
                impl_->uiaAvailable = false;
                PC_LOGW(kTag, "uia disabled after %d slow refreshes (%0.0fms last)",
                        impl_->slowUiaRefreshes, snapshot.uiaMs);
            } else if (!impl_->uiaWarnedSlow) {
                impl_->uiaWarnedSlow = true;
                PC_LOGW(kTag, "uia refresh slow (%.0fms) - first call is usually the cold activation",
                        snapshot.uiaMs);
            }
        } else {
            impl_->slowUiaRefreshes = 0;
        }
        if (!options.scopedFrame) {
            impl_->cachedUia = snapshot.elements;
            impl_->cachedUiaAtMs = nowMs();
        } else {
            // The UIA model has replaced its live element IDs; invalidate the old cache.
            impl_->cachedUia.clear();
        }
    }

    // ---- 3b. Win32 child windows: exact + near free, fills in when UIA is
    // unavailable or slow. Skipped where UIA already provided the same element.
    {
        const double t0 = nowMs();
        std::vector<Element> win32Elems;
        appendWin32Elements(snapshot, win32Elems);
        int added = 0;
        for (auto& e : win32Elems) {
            if (overlapsAny(e.screenBounds, snapshot.elements, 0.75)) continue;
            snapshot.elements.push_back(std::move(e));
            added++;
        }
        PC_LOGD(kTag, "win32 children: %zu added=%d in %.1fms", win32Elems.size(), added,
                nowMs() - t0);
    }

    // ---- 4. OCR: collect the worker result and map coordinates back ----
    if (ocrAsync) {
        std::vector<OcrLine> lines = ocrFuture.get();
        if (!lines.empty()) {
            const int originX = ocrCrop.empty() ? 0 : ocrCrop.x;
            const int originY = ocrCrop.empty() ? 0 : ocrCrop.y;
            for (auto& line : lines) {
                line.bounds = RectI((int)std::lround(line.bounds.x / ocrBackScale) + originX,
                                    (int)std::lround(line.bounds.y / ocrBackScale) + originY,
                                    (int)std::lround(line.bounds.w / ocrBackScale),
                                    (int)std::lround(line.bounds.h / ocrBackScale));
                for (auto& w : line.words) {
                    w.bounds = RectI((int)std::lround(w.bounds.x / ocrBackScale) + originX,
                                     (int)std::lround(w.bounds.y / ocrBackScale) + originY,
                                     (int)std::lround(w.bounds.w / ocrBackScale),
                                     (int)std::lround(w.bounds.h / ocrBackScale));
                }
            }
            snapshot.ocrLines = std::move(lines);
            if (!options.scopedFrame) {
                impl_->cachedOcr = snapshot.ocrLines;
                impl_->cachedOcrAtMs = nowMs();
            }
        }
        snapshot.ocrMs = ocr_->lastRecognizeMs();
        PC_LOGD(kTag, "ocr lines=%zu in %.1fms (crop=%d)", snapshot.ocrLines.size(), snapshot.ocrMs,
                (int)!ocrCrop.empty());
    }

    // ---- 4b. Normalise UIA/Win32 coordinates into frame space ----
    // This MUST run before the CV de-duplication below: overlapsAny() compares a CV box in
    // frame pixels against element bounds, and UIA/Win32 elements still carry desktop pixels
    // at this point. On the primary monitor the origin is (0,0) so the mismatch was invisible;
    // on a secondary monitor or inside a ROI every control looked disjoint from its own
    // contour, so CV boxes stacked on top of real controls and the resolver margin collapsed.
    for (auto& e : snapshot.elements) {
        if (e.source == ElementSource::Uia || e.source == ElementSource::Win32) {
            e.bounds = RectI(e.screenBounds.x - snapshot.screenOrigin.x,
                             e.screenBounds.y - snapshot.screenOrigin.y, e.screenBounds.w,
                             e.screenBounds.h);
        } else if (e.screenBounds.empty()) {
            e.screenBounds = RectI(e.bounds.x + snapshot.screenOrigin.x,
                                   e.bounds.y + snapshot.screenOrigin.y, e.bounds.w, e.bounds.h);
        }
    }

    // ---- 5. CV: collect the worker result (rectangles + text lines) ----
    if (cvFuture.valid()) {
        CvAsyncResult cvRes = cvFuture.get();
        snapshot.cvMs = cvRes.ms;
        const double scaleBack = cvRes.scaleBack;
        for (const auto& rc : cvRes.rects) {
            if (rc.score < 0.30f) continue;
            RectI box((int)std::lround(rc.box.x * scaleBack), (int)std::lround(rc.box.y * scaleBack),
                      (int)std::lround(rc.box.w * scaleBack), (int)std::lround(rc.box.h * scaleBack));
            if (box.empty() || box.area() < 64) continue;
            if (overlapsAny(box, snapshot.elements, 0.62)) continue;  // UIA wins
            Element e;
            e.source = ElementSource::Cv;
            e.role = guessCvRole(box, rc.score, snapshot.frame.bounds());
            e.bounds = box;
            e.screenBounds = RectI(box.x + snapshot.screenOrigin.x, box.y + snapshot.screenOrigin.y,
                                   box.w, box.h);
            e.sourceConfidence = rc.score;
            e.enabled = true;
            e.visible = true;
            e.context = snapshot.foregroundTitle;
            snapshot.elements.push_back(std::move(e));
        }
        for (const auto& tl : cvRes.lines) {
            if (tl.confidence < 0.30f) continue;
            RectI box((int)std::lround(tl.box.x * scaleBack), (int)std::lround(tl.box.y * scaleBack),
                      (int)std::lround(tl.box.w * scaleBack), (int)std::lround(tl.box.h * scaleBack));
            if (box.empty()) continue;
            if (overlapsAny(box, snapshot.elements, 0.55)) continue;
            Element e;
            e.source = ElementSource::Cv;
            e.role = Role::Text;
            e.bounds = box;
            e.screenBounds = RectI(box.x + snapshot.screenOrigin.x, box.y + snapshot.screenOrigin.y,
                                   box.w, box.h);
            e.sourceConfidence = tl.confidence;
            e.context = snapshot.foregroundTitle;
            snapshot.elements.push_back(std::move(e));
        }
    }

    // ---- 6. ids ----
    // Coordinates were already normalised in 4b; reindex() only fixes screenBounds and ids.
    snapshot.reindex();

    // ---- 8. bookkeeping ----
    snapshot.totalMs = nowMs() - tStart;
    if (!options.scopedFrame) {
        impl_->cachedFrameSeq = frame.seq;
        impl_->hasCachedFrame = true;
        std::lock_guard<std::mutex> lk(impl_->snapshotMutex);
        impl_->lastSnapshot = snapshot;
        impl_->recordTimings(snapshot);
    }
    PC_LOGD(kTag, "perceive %.1fms elements=%zu ocr=%zu (cap %.1f uia %.1f cv %.1f ocr %.1f)",
            snapshot.totalMs, snapshot.elements.size(), snapshot.ocrLines.size(), snapshot.captureMs,
            snapshot.uiaMs, snapshot.cvMs, snapshot.ocrMs);
    return snapshot;
}

Snapshot VisionEngine::perceiveQuick() {
    PerceiveOptions opt;
    opt.quick = true;
    opt.wantOcr = false;
    opt.wantCv = false;
    return perceive(opt);
}

Snapshot VisionEngine::lastSnapshot() const {
    std::lock_guard<std::mutex> lk(impl_->snapshotMutex);
    return impl_->lastSnapshot;
}

// ============================================================
// Grounding
// ============================================================
GroundResult VisionEngine::findIn(const Snapshot& snapshot, const std::string& query,
                                  const GroundOptions& options) const {
    GroundResult result = resolver_.ground(snapshot, query, options);
    // OCR/CV candidates may only carry frame-local bounds; the action layer needs
    // desktop coordinates, so fill screenBounds before it is handed out.
    auto fixScreenBounds = [&snapshot](Candidate& c) {
        if (c.element.screenBounds.empty() && !c.element.bounds.empty()) {
            c.element.screenBounds = RectI(c.element.bounds.x + snapshot.screenOrigin.x,
                                           c.element.bounds.y + snapshot.screenOrigin.y,
                                           c.element.bounds.w, c.element.bounds.h);
        }
    };
    fixScreenBounds(result.best);
    for (auto& c : result.candidates) fixScreenBounds(c);
    return result;
}

GroundResult VisionEngine::find(const std::string& query, const GroundOptions& options) {
    // Full perception here: grounding must be able to see OCR text and CV
    // rectangles, not only the accessibility tree.
    Snapshot snapshot = perceive();
    return findIn(snapshot, query, options);
}

// ============================================================
// Action helpers
// ============================================================
namespace {

void fillObservation(ActionResult& result, const std::string& target, const Element* element) {
    char buf[512];
    if (element) {
        snprintf(buf, sizeof(buf), "%s -> #%d %s \"%s\" @(%d,%d %dx%d)", target.c_str(), element->id,
                 roleName(element->role), element->text.substr(0, 48).c_str(),
                 element->screenBounds.x, element->screenBounds.y, element->screenBounds.w,
                 element->screenBounds.h);
    } else {
        snprintf(buf, sizeof(buf), "%s -> (no element)", target.c_str());
    }
    result.observation = buf;
}

std::string candidatesHint(const GroundResult& gr) {
    std::string out = "候选: ";
    int shown = 0;
    for (const auto& c : gr.candidates) {
        if (shown >= 4) break;
        char buf[160];
        snprintf(buf, sizeof(buf), "#%d %s \"%s\"(%.2f) ", c.element.id, roleName(c.element.role),
                 c.element.text.substr(0, 20).c_str(), c.score);
        out += buf;
        shown++;
    }
    if (shown == 0) out += "(none)";
    return out;
}

}  // namespace

// Click an element from an existing snapshot.
ActionResult VisionEngine::clickElement(const Snapshot& snapshot, int elementId,
                                        const PointI* preferPoint) {
    ActionResult result;
    const Element* element = snapshot.element(elementId);
    if (!element) {
        result.ok = false;
        result.error = "element not found";
        result.observation = "元素 #" + std::to_string(elementId) + " 不存在";
        return result;
    }
    // Injected input goes to the WINDOW that owns the point, while UIA can read elements
    // through an overlapping popup. If the preferred point belongs to another window
    // (typical: the app's own search overlay covers the row we want), the press is
    // swallowed. Pick a point inside the element that really belongs to the perceived
    // foreground window, or keep the original when none qualifies.
    const auto pointOwner = [](PointI p) -> HWND {
        POINT q{p.x, p.y};
        HWND hit = WindowFromPoint(q);
        return hit ? static_cast<HWND>(platform::rootWindow(hit)) : nullptr;
    };
    const HWND fgRoot = static_cast<HWND>(platform::rootWindow(GetForegroundWindow()));
    PointI chosen = preferPoint ? *preferPoint : elementClickPoint(*element);
    // Focus drift is normal on a busy desktop (another app pops up while the agent thinks).
    // Make sure the element's own window is in front before pressing, otherwise the press
    // goes to whoever grabbed the foreground.
    if (!platform::InputGuard::dryRun() && element->pid > 0) {
        DWORD fgPid = 0;
        if (fgRoot) GetWindowThreadProcessId(fgRoot, &fgPid);
        if (static_cast<int>(fgPid) != element->pid) {
            const auto windows = platform::listWindows();
            const platform::WindowInfo* targetWindow = nullptr;
            for (const auto& w : windows) {
                if (w.pid != element->pid || !w.visible) continue;
                if (w.bounds.contains(chosen)) {
                    targetWindow = &w;
                    break;
                }
                if (!targetWindow || w.bounds.w * w.bounds.h > targetWindow->bounds.w * targetWindow->bounds.h)
                    targetWindow = &w;
            }
            if (targetWindow) {
                PC_LOGI(kTag, "[click] activating window \"%s\" (%p) before press, pid=%d",
                        targetWindow->title.c_str(), targetWindow->hwnd, element->pid);
                platform::activateWindow(targetWindow->hwnd);
                sleepMs(220);
            }
        }
    }
    {
        const RectI b = element->screenBounds;
        // A point is only usable when it belongs to a window of the ELEMENT's own
        // process. Anything else means some other app covers the control there and the
        // press would go to that app (this actually happened: QQ rows were "clicked"
        // while an Edge window sat on top).
        const auto ownedByElement = [&](PointI p) {
            const HWND owner = pointOwner(p);
            if (!owner) return false;
            if (element->pid <= 0) {
                DWORD ownerPid = 0, fgPid = 0;
                GetWindowThreadProcessId(owner, &ownerPid);
                if (fgRoot) GetWindowThreadProcessId(fgRoot, &fgPid);
                return ownerPid != 0 && ownerPid == fgPid;
            }
            DWORD pid = 0;
            GetWindowThreadProcessId(owner, &pid);
            return static_cast<int>(pid) == element->pid;
        };
        if (!b.empty() && !ownedByElement(chosen)) {
            const int inset = std::min(6, std::max(1, b.w / 8));
            // A tall/wide control can be covered only near its centre (a floating layer
            // anchored at one side), so probe a small grid instead of a fixed handful.
            std::vector<PointI> candidates = {PointI(b.x + inset, b.y + b.h / 2),
                                              PointI(b.right() - inset, b.y + b.h / 2),
                                              PointI(b.x + b.w / 2, b.y + inset),
                                              PointI(b.x + inset, b.y + inset),
                                              PointI(b.x + b.w / 2, b.y + b.h - inset),
                                              PointI(b.right() - inset, b.y + b.h - inset),
                                              PointI(b.x + b.w / 4, b.y + b.h / 2),
                                              PointI(b.x + b.w * 3 / 4, b.y + b.h / 2),
                                              PointI(b.x + b.w / 2, b.y + b.h * 3 / 4)};
            bool found = false;
            for (const PointI candidate : candidates) {
                if (ownedByElement(candidate)) {
                    chosen = candidate;
                    found = true;
                    break;
                }
            }
            if (!found) {
                const HWND owner = pointOwner(chosen);
                DWORD ownerPid = 0;
                if (owner) GetWindowThreadProcessId(owner, &ownerPid);
                result.ok = false;
                result.error = "target_window_covered";
                result.observation =
                    "目标控件 #" + std::to_string(elementId) + " \"" +
                    (element->text.empty() ? element->value : element->text) +
                    "\" 当前被其它窗口盖住（落点 (" + std::to_string(chosen.x) + "," +
                    std::to_string(chosen.y) + ") 属于进程 " + std::to_string((int)ownerPid) +
                    "，控件属于进程 " + std::to_string(element->pid) +
                    "），未点击。请先 <activate title=\"…\"/> 把它的窗口提到最前，再重新观察后点击。";
                result.action = ActionRecord{};
                result.verified = false;
                return result;
            }
        }
    }
    ActionRecord rec;
    rec.kind = ActionRecord::Click;
    rec.elementId = elementId;
    rec.region = element->screenBounds;
    rec.screenPoint = chosen;
    rec.startedMs = nowMs();

    const bool dryRun = platform::InputGuard::dryRun();

    std::lock_guard<std::recursive_mutex> lock(impl_->perceiveMutex);
    impl_->lastBefore = snapshot;
    impl_->lastElementId = elementId;
    impl_->lastActionDone = true;

    bool executed = false;
    // Move keyboard focus to the element first: an Electron surface ignores injected
    // clicks/keys for a control that does not own focus (QQ search rows did exactly
    // that — the click was dispatched and nothing reacted).
    if (!dryRun && impl_->uiaAvailable && element->source == ElementSource::Uia) uia_->setFocus(elementId);
    if (!dryRun) {
        // Prefer the accessibility pattern: no coordinates, cannot miss.
        if (impl_->uiaAvailable && element->source == ElementSource::Uia &&
            (element->caps & CapInvoke)) {
            executed = uia_->invoke(elementId);
            if (!executed) {
                PC_LOGW(kTag, "uia invoke failed for #%d, falling back to coordinates", elementId);
            }
        }
        if (!executed) {
            PointI c = rec.screenPoint;
            PC_LOGI(kTag, "[click] element=#%d point=(%d,%d) owner=%p fgRoot=%p", elementId, c.x, c.y,
                    (void*)pointOwner(c), (void*)fgRoot);
            platform::mouseClickSmooth(c.x, c.y, platform::MouseButton::Left, 1, 40);
            executed = true;
        }
    } else {
        PC_LOGI(kTag, "[dryRun] click #%d \"%s\" @(%d,%d)", elementId, element->text.c_str(),
                rec.screenPoint.x, rec.screenPoint.y);
        executed = true;
    }
    rec.durationMs = nowMs() - rec.startedMs;

    result.ok = executed;
    result.action = rec;
    fillObservation(result, "点击", element);
    if (dryRun) result.observation += " [dryRun]";

    // ---- verification ----
    if (config_.enableCv || config_.enableUia) {
        sleepMs(dryRun ? 0 : 220);
        Snapshot after = perceiveQuick();
        ActionExpectation exp;
        exp.targetElementId = elementId;
        exp.watchRegion = element->screenBounds.expanded(6);
        exp.expectAnyChange = true;
        result.verification = verifier_.verify(snapshot, after, exp);
        result.verified = result.verification.ok();
        result.observation += " | 验证:" + std::string(verifyStatusName(result.verification.status));
        if (!result.verification.summary.empty())
            result.observation += "(" + result.verification.summary + ")";
        impl_->stats.actions++;
        if (result.verified) impl_->stats.verifiedOk++;
        else impl_->stats.verifiedFail++;
    }
    impl_->lastAction = rec;
    return result;
}

ActionResult VisionEngine::click(const std::string& target, int count, Role roleHint) {
    ActionResult result;
    GroundOptions gopt;
    gopt.roleHint = roleHint;
    gopt.maxResults = 6;
    Snapshot snapshot = perceive();
    GroundResult gr = findIn(snapshot, target, gopt);
    if (!gr.found && gr.candidates.empty()) {
        result.ok = false;
        result.error = "not_found";
        result.observation = "未找到目标 \"" + target + "\"" + (gr.explanation.empty() ? "" : (" | " + gr.explanation));
        return result;
    }

    const int attempts = std::max(1, config_.enableUia ? 3 : 2);
    const int maxTries = std::min((int)gr.candidates.size(), attempts);
    for (int i = 0; i < maxTries; i++) {
        Candidate cand = gr.candidates[i];
        // Candidates may come from the resolver's OCR-line view, which has no
        // matching entry in the snapshot element list; click by geometry then.
        ActionResult r;
        const Element* element = snapshot.element(cand.element.id);
        if (element) {
            r = clickElement(snapshot, cand.element.id);
        } else {
            // Geometry click (OCR text target, CV box, memory hint...).
            ActionResult geo;
            geo.action.kind = ActionRecord::Click;
            geo.action.elementId = cand.element.id;
            geo.action.region = cand.element.screenBounds;
            geo.action.screenPoint = elementClickPoint(cand.element);
            geo.action.startedMs = nowMs();
            const Element target = cand.element;
            {
                std::lock_guard<std::recursive_mutex> lock(impl_->perceiveMutex);
                impl_->lastBefore = snapshot;
                impl_->lastElementId = target.id;
                impl_->lastActionDone = true;
                if (!platform::InputGuard::dryRun()) {
                    // Electron windows (QQ, VS Code, Teams) drop synthesized clicks and
                    // keys unless the element itself holds focus; UIA SetFocus is the
                    // documented way to move focus without touching the mouse.
                    if (impl_->uiaAvailable && target.source == ElementSource::Uia) uia_->setFocus(target.id);
                    if (impl_->uiaAvailable && target.source == ElementSource::Uia &&
                        (target.caps & CapInvoke)) {
                        if (!uia_->invoke(target.id)) {
                            const PointI c = elementClickPoint(target);
                            platform::mouseClickSmooth(c.x, c.y, platform::MouseButton::Left, 1, 40);
                        }
                    } else {
                        const PointI c = elementClickPoint(target);
                        platform::mouseClickSmooth(c.x, c.y, platform::MouseButton::Left, 1, 40);
                    }
                } else {
                    PC_LOGI(kTag, "[dryRun] click candidate #%d @(%d,%d)", target.id,
                            elementClickPoint(target).x, elementClickPoint(target).y);
                }
                geo.action.durationMs = nowMs() - geo.action.startedMs;
                geo.ok = true;
                geo.action = geo.action;
                char buf[256];
                snprintf(buf, sizeof(buf), "点击 #%d %s \"%s\" @(%d,%d)", target.id,
                         roleName(target.role), target.text.substr(0, 32).c_str(),
                         target.screenBounds.x, target.screenBounds.y);
                geo.observation = buf;
                if (!platform::InputGuard::dryRun()) {
                    sleepMs(220);
                    Snapshot after = perceiveQuick();
                    ActionExpectation exp;
                    exp.targetElementId = target.id;
                    exp.watchRegion = target.screenBounds.expanded(6);
                    exp.expectAnyChange = true;
                    geo.verification = verifier_.verify(snapshot, after, exp);
                    geo.verified = geo.verification.ok();
                    geo.observation += " | 验证:" + std::string(verifyStatusName(geo.verification.status));
                    impl_->stats.actions++;
                    if (geo.verified) impl_->stats.verifiedOk++;
                    else impl_->stats.verifiedFail++;
                }
                impl_->lastAction = geo.action;
            }
            r = geo;
        }
        r.used = cand;
        if (result.observation.empty()) result = r;
        if (r.verified) {
            result = r;
            result.ok = true;
            result.observation = "已点击 \"" + target + "\" " + r.observation;
            impl_->lastTarget = target;
            const std::string ctx = snapshot.foregroundTitle + "|" + snapshot.foregroundProcess;
            memory_->feedback(ctx, target, cand.element, true);
            return result;
        }
        PC_LOGW(kTag, "candidate #%d (%s) failed verification (%s), trying next", cand.element.id,
                cand.element.text.c_str(), verifyStatusName(r.verification.status));
    }

    // Nothing verified: report the best attempt but mark it failed and teach memory.
    result.ok = false;
    result.error = "unverified";
    result.observation = "点击 \"" + target + "\" 未通过验证 | 候选: " +
                         (gr.candidates.empty() ? std::string("(none)") : gr.candidates[0].element.describe());
    if (!gr.candidates.empty())
        memory_->feedback(snapshot.foregroundTitle + "|" + snapshot.foregroundProcess, target,
                          gr.candidates[0].element, false);
    return result;
}

ActionResult VisionEngine::clickPoint(const PointI& screenPoint, int count) {
    ActionResult result;
    ActionRecord rec;
    rec.kind = ActionRecord::Click;
    rec.screenPoint = screenPoint;
    rec.region = RectI(screenPoint.x - 2, screenPoint.y - 2, 4, 4);
    rec.startedMs = nowMs();
    const bool dryRun = platform::InputGuard::dryRun();
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->perceiveMutex);
        impl_->lastBefore = perceiveQuick();
        impl_->lastElementId = -1;
    }
    if (dryRun) {
        PC_LOGI(kTag, "[dryRun] click point (%d,%d)", screenPoint.x, screenPoint.y);
    } else {
        // Field diagnostics: prove where the press really goes. A click that lands on a
        // different window than the one we perceive is the difference between "UI ignored
        // me" and "we clicked somebody else's window".
        {
            POINT probe{screenPoint.x, screenPoint.y};
            HWND owner = WindowFromPoint(probe);
            HWND ownerRoot = owner ? static_cast<HWND>(platform::rootWindow(owner)) : nullptr;
            PC_LOGI(kTag, "[click] point=(%d,%d) owner=%p ownerRoot=%p fg=%p", screenPoint.x,
                    screenPoint.y, (void*)owner, (void*)ownerRoot,
                    (void*)platform::rootWindow(GetForegroundWindow()));
        }
        platform::mouseClickSmooth(screenPoint.x, screenPoint.y, platform::MouseButton::Left, count, 40);
    }
    rec.durationMs = nowMs() - rec.startedMs;
    result.ok = true;
    result.action = rec;
    char buf[128];
    snprintf(buf, sizeof(buf), "已点击坐标 (%d,%d)%s", screenPoint.x, screenPoint.y, dryRun ? " [dryRun]" : "");
    result.observation = buf;
    if (!dryRun) {
        sleepMs(220);
        Snapshot after = perceiveQuick();
        ActionExpectation exp;
        exp.watchRegion = rec.region.expanded(120);
        result.verification = verifier_.verify(impl_->lastBefore, after, exp);
        result.verified = result.verification.ok();
        result.observation += " | 验证:";
        result.observation += verifyStatusName(result.verification.status);
    }
    return result;
}

ActionResult VisionEngine::doubleClick(const std::string& target) {
    ActionResult r = click(target, 1);
    if (!r.ok) return r;
    const bool dryRun = platform::InputGuard::dryRun();
    if (!dryRun) {
        platform::mouseDoubleClick(platform::MouseButton::Left);
        sleepMs(60);
    }
    r.observation = "已双击 \"" + target + "\" " + r.observation;
    return r;
}

ActionResult VisionEngine::rightClick(const std::string& target) {
    GroundResult gr = find(target);
    if (gr.candidates.empty()) {
        ActionResult r;
        r.ok = false;
        r.observation = "未找到目标 \"" + target + "\"";
        return r;
    }
    const Element& e = gr.candidates[0].element;
    const bool dryRun = platform::InputGuard::dryRun();
    PointI c = elementClickPoint(e);
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->perceiveMutex);
        impl_->lastBefore = perceiveQuick();
        impl_->lastElementId = e.id;
    }
    if (!dryRun) platform::mouseClickSmooth(c.x, c.y, platform::MouseButton::Right, 1, 40);
    ActionResult r;
    r.ok = true;
    r.used = gr.candidates[0];
    r.observation = "已右键 \"" + target + "\" @(" + std::to_string(c.x) + "," + std::to_string(c.y) + ")" +
                    (dryRun ? " [dryRun]" : "");
    return r;
}

ActionResult VisionEngine::typeText(const std::string& target, const std::string& utf8, bool clearFirst) {
    ActionResult result;
    Snapshot snapshot = perceive();
    GroundOptions gopt;
    gopt.wantTextInput = true;
    GroundResult gr = target.empty()
                          ? GroundResult{}
                          : findIn(snapshot, target, gopt);
    // Only fall back to the focused element when the caller passed no target at
    // all. With an explicit target, typing into whatever happens to be focused
    // would silently write into a different application (real bug we hit).
    const Element* targetElement = nullptr;
    if (!target.empty() && !gr.candidates.empty()) {
        // Prefer an actual text field: typing is only meaningful there. The old code took
        // candidates[0] unconditionally, so an ambiguous match (gr.found == false, margin
        // below the resolver threshold) or a STATIC label next to the field became the click
        // target and the keystrokes landed wherever focus happened to be.
        for (const auto& cand : gr.candidates) {
            if (cand.element.textInput() && !cand.element.screenBounds.empty()) {
                targetElement = &cand.element;
                break;
            }
        }
        if (!targetElement && gr.found && !gr.candidates.front().element.screenBounds.empty())
            targetElement = &gr.candidates.front().element;
    } else if (target.empty()) {
        for (const auto& e : snapshot.elements) {
            if (e.focused && e.textInput()) {
                targetElement = &e;
                break;
            }
        }
    }
    if (!target.empty() && !targetElement) {
        ActionResult r;
        r.ok = false;
        r.error = "未找到目标输入框: " + target;
        std::string hint = "没有在当前前台窗口里找到可输入的「" + target + "」";
        if (!gr.candidates.empty()) {
            const auto& best = gr.candidates.front();
            hint += "（最接近的是 " + (best.element.text.empty() ? best.element.value
                                                                 : best.element.text) +
                    "，但不确定或不可输入）";
        }
        r.observation = hint + "；为安全起见没有向当前焦点窗口输入任何字符。";
        return r;
    }

    // Robust path: set the value through the accessibility pattern. It works even
    // when the window is not focused and cannot leak keystrokes into other apps.
    // Exception: ValuePattern.SetValue REPLACES the whole box, so a document editor
    // (Notepad's multi-line edit, a chat composer) would lose everything typed before.
    // Those targets are typed at the cursor instead.
    const bool documentEditor = targetElement && targetElement->textInput() &&
                                targetElement->screenBounds.h >= 60;
    // Electron/Chromium surfaces (QQ NT, VS Code, WeChat 4) keep their own DOM state:
    // ValuePattern.SetValue updates the accessibility value but NOT what the page
    // renders or submits, so the text silently never appears. Those must be typed.
    const auto fgInfo = platform::foregroundWindow();
    std::string fgProc = fgInfo.processName;
    for (auto& ch : fgProc) ch = (char)tolower((unsigned char)ch);
    static const char* kElectronProcs[] = {"qq.exe",  "wechat.exe", "weixin.exe", "code.exe", "msedge.exe",
                                          "chrome.exe", "telegram.exe", "slack.exe", "discord.exe"};
    bool electronProc = false;
    for (const char* name : kElectronProcs)
        if (fgProc == name) { electronProc = true; break; }
    // The foreground window may belong to something else entirely while the target
    // element lives in an Electron app — judge by the element's own process too.
    if (!electronProc && targetElement && targetElement->pid > 0) {
        std::string targetProc = platform::processNameOfPid((uint32_t)targetElement->pid);
        for (auto& ch : targetProc) ch = (char)tolower((unsigned char)ch);
        for (const char* name : kElectronProcs)
            if (targetProc == name) { electronProc = true; break; }
    }
    const bool electronSurface =
        electronProc || fgInfo.className.find("Chrome_WidgetWin") != std::string::npos ||
        fgInfo.className.find("Electron") != std::string::npos ||
        (targetElement && targetElement->className.find("Chrome_WidgetWin") != std::string::npos);
    const bool dryRunNow = platform::InputGuard::dryRun();
    if (!dryRunNow && targetElement && impl_->uiaAvailable && !electronSurface &&
        targetElement->source == ElementSource::Uia && (targetElement->caps & CapSetValue) &&
        !utf8.empty() && utf8.size() < 2000 && !documentEditor) {
        if (uia_->setValue(targetElement->id, utf8)) {
            std::string current;
            ActionResult r;
            r.ok = true;
            r.used = gr.candidates[0];
            const bool masked = targetElement->password;
            if (uia_->getValue(targetElement->id, current)) {
                if (masked && current.empty()) {
                    // A password box reports nothing back; emptiness is expected and
                    // must not be reported as a failed verification.
                    r.observation = "已通过 UIA 设置输入框值（密码框不回读明文，按设置成功处理，不必重复输入）";
                    r.verified = true;
                    r.verification.status = VerifyStatus::Success;
                    r.verification.summary = r.observation;
                } else {
                    r.observation = "已通过 UIA 设置输入框值（回读长度 " + std::to_string(current.size()) + "）";
                    r.verified = current.find(utf8) != std::string::npos;
                    if (r.verified) r.verification.status = VerifyStatus::Success;
                    r.verification.summary = r.observation;
                }
            } else {
                r.observation = "已通过 UIA 设置输入框值";
                r.verified = true;
                r.verification.status = VerifyStatus::Success;
            }
            {
                std::lock_guard<std::recursive_mutex> lock(impl_->perceiveMutex);
                impl_->lastBefore = snapshot;
                impl_->lastElementId = targetElement->id;
            }
            impl_->stats.actions++;
            if (r.verified) impl_->stats.verifiedOk++;
            else impl_->stats.verifiedFail++;
            return r;
        }
    }

    const bool dryRun = platform::InputGuard::dryRun();
    // Real keystrokes land in whatever window owns the focus. If the target control's
    // own window is not in front, our click and the characters would go to a different
    // application (we really did type into Explorer's search box once). Bring the right
    // window forward, and refuse rather than guess when that is impossible.
    if (!dryRun && targetElement && targetElement->pid > 0) {
        const auto fg = platform::foregroundWindow();
        DWORD fgPid = 0;
        if (fg.hwnd) GetWindowThreadProcessId(static_cast<HWND>(fg.hwnd), &fgPid);
        if (!fg.hwnd || (int)fgPid != targetElement->pid) {
            const PointI want = elementClickPoint(*targetElement);
            POINT pt{want.x, want.y};
            HWND hit = WindowFromPoint(pt);
            HWND hitRoot = hit ? static_cast<HWND>(platform::rootWindow(hit)) : nullptr;
            DWORD hitPid = 0;
            if (hitRoot) GetWindowThreadProcessId(hitRoot, &hitPid);
            if (!hitRoot || (int)hitPid != targetElement->pid) {
                hitRoot = nullptr;
                const platform::WindowInfo* bestWin = nullptr;
                for (const auto& w : platform::listWindows()) {
                    if (!w.visible || w.pid != targetElement->pid) continue;
                    if (w.bounds.contains(want) || !bestWin ||
                        w.bounds.w * w.bounds.h > bestWin->bounds.w * bestWin->bounds.h)
                        bestWin = &w;
                }
                if (bestWin) hitRoot = static_cast<HWND>(bestWin->hwnd);
            }
            if (hitRoot) {
                platform::activateWindow(hitRoot);
                sleepMs(240);
                const auto fg2 = platform::foregroundWindow();
                DWORD fg2Pid = 0;
                if (fg2.hwnd) GetWindowThreadProcessId(static_cast<HWND>(fg2.hwnd), &fg2Pid);
                if (fg2.hwnd && (int)fg2Pid != targetElement->pid) hitRoot = nullptr;
            }
            if (!hitRoot) {
                ActionResult r;
                r.ok = false;
                r.error = "target_window_not_foreground";
                r.observation = "目标输入框所在窗口当前不在前台（前台是别的程序），"
                                "为安全起见没有输入任何字符。请先 <activate title=\"…\"/> 把目标窗口提到最前。";
                return r;
            }
        }
    }

    {
        std::lock_guard<std::recursive_mutex> lock(impl_->perceiveMutex);
        impl_->lastBefore = snapshot;
        impl_->lastElementId = targetElement ? targetElement->id : -1;
    }

    bool ok = true;
    if (targetElement) {
        // 1) focus / clear through accessibility if possible
        if (impl_->uiaAvailable && targetElement->source == ElementSource::Uia) {
            if (!dryRun && (targetElement->caps & CapFocus)) uia_->setFocus(targetElement->id);
            if (clearFirst && !dryRun && (targetElement->caps & CapSetValue)) {
                // clearing via pattern first
                uia_->setValue(targetElement->id, "");
            } else if (!dryRun) {
                const PointI focusAt = elementClickPoint(*targetElement);
                platform::mouseClickSmooth(focusAt.x, focusAt.y, platform::MouseButton::Left, 1, 30);
            }
        } else if (!dryRun) {
            const PointI focusAt = elementClickPoint(*targetElement);
            platform::mouseClickSmooth(focusAt.x, focusAt.y, platform::MouseButton::Left, 1, 30);
        }
        if (clearFirst && !dryRun) {
            platform::keyPressCombo("ctrl+a");
            sleepMs(30);
            platform::keyPressCombo("delete");
            sleepMs(20);
        }
    }

    if (!dryRun) {
        platform::typeUnicode(utf8, 4);
    } else {
        PC_LOGI(kTag, "[dryRun] type \"%s\" into %s", utf8.c_str(),
                targetElement ? targetElement->describe().c_str() : "(focused element)");
    }

    // Verification: read back the value from UIA after a short settle.
    sleepMs(dryRun ? 0 : 250);
    Snapshot after = perceiveQuick();
    ActionExpectation exp;
    exp.expectValueChange = true;
    exp.expectedTextContains = utf8.size() <= 60 ? utf8 : std::string();
    if (targetElement) {
        exp.targetElementId = targetElement->id;
        exp.watchRegion = targetElement->screenBounds.expanded(4);
    }
    result.verification = verifier_.verify(snapshot, after, exp);
    result.verified = result.verification.ok();
    // Definitive check: read the value back through the accessibility pattern.
    // Pixel/OCR verification is unreliable for password boxes and scrolled edits.
    if (!dryRun && impl_->uiaAvailable && targetElement &&
        targetElement->source == ElementSource::Uia && !utf8.empty()) {
        std::string current;
        if (uia_->getValue(targetElement->id, current) && !current.empty() &&
            current.find(utf8) != std::string::npos) {
            result.verified = true;
            result.verification.status = VerifyStatus::Success;
            result.verification.summary = "UIA 值回读确认（长度 " + std::to_string(current.size()) + "）";
        }
    }
    result.ok = ok;
    fillObservation(result, "输入文字", targetElement);
    result.observation += (dryRun ? " [dryRun]" : "");
    result.observation += " | 验证:" + std::string(verifyStatusName(result.verification.status));
    if (result.verified) impl_->stats.verifiedOk++;
    else impl_->stats.verifiedFail++;
    impl_->stats.actions++;
    return result;
}

ActionResult VisionEngine::setValue(const std::string& target, const std::string& utf8) {
    GroundResult gr = find(target);
    if (gr.candidates.empty()) {
        ActionResult r;
        r.ok = false;
        r.observation = "未找到目标 \"" + target + "\"";
        return r;
    }
    const Element& e = gr.candidates[0].element;
    if (impl_->uiaAvailable && e.source == ElementSource::Uia && (e.caps & CapSetValue) &&
        !platform::InputGuard::dryRun()) {
        bool ok = uia_->setValue(e.id, utf8);
        ActionResult r;
        r.ok = ok;
        r.used = gr.candidates[0];
        r.observation = ok ? ("已设置 \"" + target + "\" 的值") : "UIA setValue 失败";
        return r;
    }
    return typeText(target, utf8, true);
}

ActionResult VisionEngine::keyPress(const std::string& combo) {
    ActionResult result;
    const bool dryRun = platform::InputGuard::dryRun();
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->perceiveMutex);
        impl_->lastBefore = perceiveQuick();
        impl_->lastElementId = -1;
    }
    if (!dryRun) platform::keyPressCombo(combo);
    result.ok = true;
    result.observation = "已按键 " + combo + (dryRun ? " [dryRun]" : "");
    if (!dryRun) {
        sleepMs(200);
        Snapshot after = perceiveQuick();
        ActionExpectation exp;
        exp.expectAnyChange = true;
        result.verification = verifier_.verify(impl_->lastBefore, after, exp);
        result.verified = result.verification.ok();
        result.observation += " | 验证:" + std::string(verifyStatusName(result.verification.status));
    }
    return result;
}

ActionResult VisionEngine::scroll(const std::string& target, int verticalTicks) {
    ActionResult result;
    const bool dryRun = platform::InputGuard::dryRun();
    const Element* element = nullptr;
    Snapshot snapshot;
    GroundResult gr;
    if (!target.empty()) {
        snapshot = perceiveQuick();
        gr = findIn(snapshot, target);
        if (!gr.candidates.empty()) element = &gr.candidates[0].element;
    }
    PointI at = element ? elementClickPoint(*element) : PointI(snapshot.screenW / 2, snapshot.screenH / 2);
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->perceiveMutex);
        if (impl_->lastBefore.frame.empty()) impl_->lastBefore = snapshot;
        impl_->lastElementId = element ? element->id : -1;
    }
    if (!dryRun) {
        if (element && element->source == ElementSource::Uia && (element->caps & CapScroll) &&
            impl_->uiaAvailable && uia_->scroll(element->id, 0, verticalTicks)) {
            // handled by the pattern
        } else {
            platform::mouseMoveAbs(at.x, at.y);
            sleepMs(20);
            platform::mouseScroll(verticalTicks);
        }
    }
    result.ok = true;
    result.observation = "已滚动 " + std::to_string(verticalTicks) + " 格" + (dryRun ? " [dryRun]" : "");
    return result;
}

ActionResult VisionEngine::hover(const std::string& target) {
    ActionResult result;
    GroundResult gr = find(target);
    if (gr.candidates.empty()) {
        result.ok = false;
        result.observation = "未找到目标 \"" + target + "\"";
        return result;
    }
    const Element& e = gr.candidates[0].element;
    PointI c = elementClickPoint(e);
    if (!platform::InputGuard::dryRun()) platform::mouseMoveAbs(c.x, c.y);
    result.ok = true;
    result.used = gr.candidates[0];
    result.observation = "已悬停 \"" + target + "\" @(" + std::to_string(c.x) + "," + std::to_string(c.y) + ")";
    return result;
}

ActionResult VisionEngine::perform(const std::string& intent) {
    // Very light intent router; the agent normally calls typed tools directly.
    std::string lower = toLower(intent);
    const size_t colon = intent.find(':');
    std::string target = colon == std::string::npos ? intent : trim(intent.substr(0, colon));
    std::string payload = colon == std::string::npos ? "" : trim(intent.substr(colon + 1));

    if (lower.find("输入") != std::string::npos || lower.find("type") != std::string::npos) {
        return typeText(target, payload, true);
    }
    if (lower.find("右键") != std::string::npos) return rightClick(target);
    if (lower.find("双击") != std::string::npos) return doubleClick(target);
    if (lower.find("悬停") != std::string::npos || lower.find("hover") != std::string::npos)
        return hover(target);
    if (lower.find("滚动") != std::string::npos) {
        int ticks = -3;
        try { ticks = std::stoi(payload); } catch (...) {}
        return scroll(target, ticks);
    }
    return click(target);
}

// ============================================================
// Verification / learning
// ============================================================
VerifyResult VisionEngine::verifyLast(const ActionExpectation& expectation) {
    std::lock_guard<std::recursive_mutex> lock(impl_->perceiveMutex);
    Snapshot after = perceiveQuick();
    return verifier_.verify(impl_->lastBefore, after, expectation);
}

void VisionEngine::feedback(bool success) {
    if (!memory_ || !impl_->lastActionDone) return;
    Snapshot snapshot = lastSnapshot();
    const Element* element = snapshot.element(impl_->lastElementId);
    if (!element) return;
    memory_->feedback(snapshot.foregroundTitle + "|" + snapshot.foregroundProcess, impl_->lastTarget,
                      *element, success);
}

// ============================================================
// Serial tasks / games
// ============================================================

namespace {

struct ColorBucket {
    uint32_t color = 0;
    std::string name;
    int count = 0;
};

std::string colorName(uint8_t r, uint8_t g, uint8_t b) {
    const double rf = r / 255.0, gf = g / 255.0, bf = b / 255.0;
    const double maxc = std::max({rf, gf, bf});
    const double minc = std::min({rf, gf, bf});
    const double v = maxc;
    const double sat = maxc <= 0.0 ? 0.0 : (maxc - minc) / maxc;
    if (sat < 0.16) {
        if (v < 0.18) return "黑";
        if (v < 0.42) return "深灰";
        if (v < 0.72) return "灰";
        if (v < 0.9) return "浅灰";
        return "白";
    }
    double h = 0.0;
    const double d = maxc - minc;
    if (maxc == rf) h = 60.0 * std::fmod((gf - bf) / d, 6.0);
    else if (maxc == gf) h = 60.0 * ((bf - rf) / d + 2.0);
    else h = 60.0 * ((rf - gf) / d + 4.0);
    if (h < 0) h += 360.0;
    if (h < 18 || h >= 342) return "红";
    if (h < 42) return "橙";
    if (h < 70) return "黄";
    if (h < 165) return "绿";
    if (h < 200) return "青";
    if (h < 258) return "蓝";
    if (h < 292) return "紫";
    return "粉";
}

}  // namespace

VisualDescription VisionEngine::describe(const RectI& region, bool includeMotion) {
    VisualDescription out;
    out.region = region;
    if (!ready_ || !capture_) {
        out.error = "视觉引擎未就绪";
        return out;
    }
    Frame frame;
    const bool got = region.empty() ? capture_->grab(frame, 0) : capture_->grabRegion(frame, region, 0);
    if (!got || frame.image.empty()) {
        out.error = "采集失败";
        return out;
    }
    const Image& img = frame.image;
    out.width = img.width();
    out.height = img.height();
    out.region = RectI(frame.screenOrigin.x, frame.screenOrigin.y, img.width(), img.height());
    if (img.empty()) {
        out.error = "画面为空";
        return out;
    }

    // ---- brightness + dominant colour bucket sampling ----
    const int cols = 24, rows = 14;
    std::map<std::string, ColorBucket> buckets;
    double lumaSum = 0;
    int samples = 0;
    for (int ry = 0; ry < rows; ry++) {
        const int y = std::min(img.height() - 1, (ry * img.height() + img.height() / (rows * 2)) / rows);
        const uint8_t* row = img.row(y);
        for (int rx = 0; rx < cols; rx++) {
            const int x = std::min(img.width() - 1, (rx * img.width() + img.width() / (cols * 2)) / cols);
            const int bpp = bytesPerPixel(img.format());
            if (bpp < 1) continue;
            uint8_t r = 0, g = 0, b = 0;
            if (img.format() == PixelFormat::BGRA8) {
                b = row[x * bpp + 0]; g = row[x * bpp + 1]; r = row[x * bpp + 2];
            } else if (img.format() == PixelFormat::RGBA8) {
                r = row[x * bpp + 0]; g = row[x * bpp + 1]; b = row[x * bpp + 2];
            } else {
                r = g = b = row[x * bpp];
            }
            lumaSum += 0.299 * r + 0.587 * g + 0.114 * b;
            const std::string name = colorName(r, g, b);
            auto& bucket = buckets[name];
            bucket.name = name;
            bucket.color = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            bucket.count++;
            samples++;
        }
    }
    out.brightness = samples > 0 ? lumaSum / (255.0 * samples) : 0.0;
    std::vector<ColorBucket> sorted;
    for (auto& kv : buckets) sorted.push_back(kv.second);
    std::sort(sorted.begin(), sorted.end(),
              [](const ColorBucket& a, const ColorBucket& b) { return a.count > b.count; });
    const double total = samples > 0 ? (double)samples : 1.0;
    for (int i = 0; i < 3; i++) {
        if (i < (int)sorted.size()) {
            out.dominantName[i] = sorted[i].name;
            out.dominantColor[i] = sorted[i].color;
            out.dominantShare[i] = sorted[i].count / total;
        }
    }

    // ---- complexity (edge density) ----
    {
        Image gray = img.toGray();
        if (!gray.empty()) {
            Image small = gray.width() > 480 ? gray.scaledToWidth(480) : gray;
            Image edges = cv::canny(small, 40.0, 100.0);
            if (!edges.empty()) {
                long long on = 0;
                for (int y = 0; y < edges.height(); y++) {
                    const uint8_t* row = edges.row(y);
                    for (int x = 0; x < edges.width(); x++)
                        if (row[x]) ++on;
                }
                out.edgeDensity = (double)on / (double)(edges.width() * edges.height());
            }
        }
    }

    // ---- motion over a short interval ----
    if (includeMotion) {
        Frame second;
        sleepMs(120);
        const bool got2 = region.empty() ? capture_->grab(second, 0) : capture_->grabRegion(second, region, 0);
        if (got2 && !second.image.empty() && second.image.width() == img.width() &&
            second.image.height() == img.height()) {
            cv::DiffResult diff = cv::frameDiff(img, second.image, 24);
            out.changedRatio = diff.changedRatio;
        }
    }

    out.flat = out.edgeDensity < 0.008;
    std::ostringstream os;
    os << "画面 " << out.width << "x" << out.height << "（屏幕 " << out.region.x << "," << out.region.y
       << "）：";
    if (!out.dominantName[0].empty()) {
        os << "主色" << out.dominantName[0] << "占" << (int)(out.dominantShare[0] * 100) << "%";
        if (!out.dominantName[1].empty())
            os << "，" << out.dominantName[1] << (int)(out.dominantShare[1] * 100) << "%";
        if (!out.dominantName[2].empty())
            os << "，" << out.dominantName[2] << (int)(out.dominantShare[2] * 100) << "%";
        os << "；";
    }
    os << "亮度" << (int)(out.brightness * 100) << "% 细节密度" << (int)(out.edgeDensity * 1000) / 10.0
       << "%";
    if (out.flat) os << "（界面较平坦，可能是纯色背景/加载中）";
    if (includeMotion) os << " 120ms 内变化" << (int)(out.changedRatio * 1000) / 10.0 << "%";
    os << "。";
    out.text = os.str();
    out.ok = true;
    return out;
}

WatchResult VisionEngine::watch(double seconds, double fps, const RectI& region) {
    WatchResult out;
    if (!ready_ || !capture_) {
        out.error = "视觉引擎未就绪";
        return out;
    }
    if (seconds <= 0) seconds = 2.0;
    if (seconds > 30.0) seconds = 30.0;
    if (fps <= 0) fps = 15.0;
    if (fps > 60.0) fps = 60.0;

    motion::MotionAnalyzer analyzer;
    const double frameBudgetMs = 1000.0 / fps;
    const double startMs = nowMs();
    const double deadline = startMs + seconds * 1000.0;
    int frames = 0;
    while (true) {
        const double loopStart = nowMs();
        if (loopStart >= deadline) break;
        Frame frame;
        bool got = region.empty() ? capture_->grab(frame, 0) : capture_->grabRegion(frame, region, 0);
        if (got && !frame.image.empty()) {
            analyzer.analyze(frame.image, loopStart - startMs);
            frames++;
        }
        const double spent = nowMs() - loopStart;
        if (spent < frameBudgetMs) sleepMs((int)(frameBudgetMs - spent));
    }
    motion::MotionTimeline tl = analyzer.timeline();
    out.ok = frames > 0;
    out.frames = frames;
    out.durationMs = tl.durationMs;
    out.avgChangedRatio = tl.avgChangedRatio;
    out.peakChangedRatio = tl.peakChangedRatio;
    out.sceneChanges = tl.sceneChanges;
    out.tracks = tl.tracks;
    out.summary = tl.summary();
    if (!out.ok) out.error = "采集失败（没有拿到帧）";
    return out;
}
bool VisionEngine::runVisionLoop(const RectI& region, double fps, int maxFrames,
                                 const std::function<bool(const Frame&, int)>& tick) {
    if (!ready_ || !capture_ || !tick) return false;
    const double frameBudgetMs = fps > 0 ? 1000.0 / fps : 0.0;
    for (int i = 0; i < maxFrames; i++) {
        const double t0 = nowMs();
        Frame frame;
        bool got = region.empty() ? capture_->grab(frame, 0) : capture_->grabRegion(frame, region, 0);
        if (!got || frame.image.empty()) {
            sleepMs(5);
            continue;
        }
        if (!tick(frame, i)) return false;
        const double spent = nowMs() - t0;
        if (frameBudgetMs > spent) sleepMs((int)(frameBudgetMs - spent));
    }
    return true;
}

// ============================================================
// Screenshots for the remote model
// ============================================================
std::vector<uint8_t> VisionEngine::screenshotPng(int maxWidth) {
    Frame frame;
    Image image;
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->perceiveMutex);
        if (capture_ && capture_->ready() && capture_->grab(frame, 0) && !frame.image.empty())
            image = frame.image;
        else
            image = impl_->lastSnapshot.frame;
    }
    if (image.empty()) return {};
    int width = maxWidth > 0 ? maxWidth : config_.agentShotWidth;
    if (width > 0 && image.width() > width) image = image.scaledToWidth(width);
    return image.encodePng();
}

std::string VisionEngine::screenshotBase64Png(int maxWidth) {
    return base64Encode(screenshotPng(maxWidth));
}

std::string VisionEngine::screenshotBase64Jpeg(int maxWidth, int quality) {
    Frame frame;
    Image image;
    {
        std::lock_guard<std::recursive_mutex> lock(impl_->perceiveMutex);
        if (capture_ && capture_->ready() && capture_->grab(frame, 0) && !frame.image.empty())
            image = frame.image;
        else
            image = impl_->lastSnapshot.frame;
    }
    if (image.empty()) return {};
    int width = maxWidth > 0 ? maxWidth : config_.agentShotWidth;
    if (width > 0 && image.width() > width) image = image.scaledToWidth(width);
    return base64Encode(image.encodeJpeg(quality));
}

void VisionEngine::setSelfExcludedHwnd(void* hwnd) {
    impl_->selfExcludedHwnd = hwnd;
    impl_->hasLastRealForeground = false;
    impl_->cachedUia.clear();
    impl_->hasCachedFrame = false;   // force a fresh UIA scan for the new target
    PC_LOGI(kTag, "self-excluded hwnd set to %p", hwnd);
}

void* VisionEngine::selfExcludedHwnd() const { return impl_->selfExcludedHwnd; }

EngineStats VisionEngine::stats() const {
    std::lock_guard<std::mutex> lk(impl_->snapshotMutex);
    EngineStats s = impl_->stats;
    if (capture_) s.captureBackend = capture_->stats().backendName;
    if (ocr_) s.ocrBackend = ocr_->backendName();
    s.uiaAvailable = impl_->uiaAvailable;
    s.ocrAvailable = impl_->ocrAvailable;
    return s;
}

}  // namespace pc
