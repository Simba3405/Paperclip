// paperclip/src/vision/uia_win.cpp
// Windows UI Automation snapshot model + pattern invocation (MinGW-w64 GCC).
//
// ---------------------------------------------------------------------------
// COORDINATE CONVENTION (agreed with the engine owner)
// ---------------------------------------------------------------------------
// IUIAutomationElement::get_CurrentBoundingRectangle() returns *desktop physical
// pixels* (verified: UIA rect == GetWindowRect on this 100% DPI machine; the
// process is per-monitor DPI aware so no scaling is applied anywhere).
//
// UiaModel does NOT know the snapshot's screen origin, therefore refresh()
// writes the same desktop-physical rectangle into BOTH:
//     Element.screenBounds == desktop physical pixels
//     Element.bounds       == desktop physical pixels (== screenBounds after refresh)
// The engine is responsible for converting to image coordinates when merging a
// UIA snapshot into a Snapshot:
//     e.bounds = e.screenBounds - snapshot.screenOrigin;   // then reindex()
// (Snapshot::reindex() recomputes screenBounds = bounds + screenOrigin, so the
//  round-trip is lossless.)
//
// ---------------------------------------------------------------------------
// IMPLEMENTATION NOTES / measured facts reused from spikes/uia (356-line report)
// ---------------------------------------------------------------------------
// * CoInitializeEx(MTA) + CoCreateInstance(CLSID_CUIAutomation, IID_IUIAutomation)
//   works. GCC has no __uuidof: explicit IID_* constants from libuuid.a are used
//   everywhere (never IID_PPV_ARGS).
// * Full desktop FindAll(Descendants) = ~483 elems / ~230 ms. Too slow per frame.
//   Fast path (foregroundOnly / fullDesktop=false): ElementFromHandle(fg) +
//   FindAll(TreeScope_Subtree) - that is what the engine should use by default.
// * CacheRequest is a measured *negative* optimization on this machine (0.54x on
//   the desktop tree). UiaOptions::useCacheRequest is therefore accepted but the
//   implementation always uses the uncached path; the switch is kept for ABI
//   compatibility only (documented, no behavior change).
// * FindAll(Descendants, TrueCondition) returns the control view only (483 vs
//   980 raw nodes); a raw TreeWalker pass costs ~868 ms, so the flat FindAll is
//   the only viable bulk path. Consequence: exact parent/depth are unavailable
//   for free -> this implementation *approximates* parent/depth from bounding
//   rectangles (smallest strictly-larger rectangle containing the element
//   center). This is documented and cheap (O(n^2) worst case, early exit).
// * Event callbacks arrive on MTA RPC worker threads, never on the caller
//   thread. They only enqueue (mutex protected); pollChanges() drains the queue
//   and maps elements back to ids using IUIAutomation::CompareElements.
//   Some events (ToggleState/Invoke/ChildRemoved) are not raised by every
//   provider -> the verifier must treat events as hints and re-refresh after an
//   action (see docs/STATUS.md).
// * BSTR -> SysFreeString, VARIANT -> VariantClear, every IUIAutomationElement*
//   -> Release(). COM element references are kept (AddRef'ed) in Impl::com,
//   index-aligned with UiaModel::elements_, so invoke(id) etc. resolve by id.
//
// SAFETY: this file never sends input to real windows. Invoke/Toggle/Select/
// Expand/Scroll/Close are only ever called on element ids handed in by the
// caller; the probe only drives windows that it created itself.

#include <windows.h>
#include <dwmapi.h>
#include <ole2.h>
#include <oleauto.h>
#include <uiautomation.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

#include "paperclip/core/log.h"
#include "paperclip/vision/uia.h"

namespace pc {
namespace {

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

std::string BstrToUtf8(BSTR b) {
    if (!b) return std::string();
    std::string out = WideToUtf8(b, (int)SysStringLen(b));
    SysFreeString(b);
    return out;
}

// Wine-derived MinGW uiautomation.h declares UIA_HWND as void*; MS SDK uses
// UINT_PTR. The double cast is valid for both representations.
UIA_HWND ToUiaHwnd(HWND h) { return (UIA_HWND)(INT_PTR)h; }
HWND FromUiaHwnd(UIA_HWND h) { return (HWND)(INT_PTR)h; }

// The *active* window can be a child control (SetActiveWindow on a button). Every
// "which window are we looking at" answer must start from the top-level ancestor,
// otherwise the snapshot describes the clicked button instead of its dialog.
HWND RootOf(HWND h) {
    if (!h) return nullptr;
    HWND root = GetAncestor(h, GA_ROOT);
    return root ? root : h;
}
HWND ForegroundRoot() { return RootOf(GetForegroundWindow()); }

bool HasPattern(IUIAutomationElement* el, PATTERNID id, REFIID iid) {
    if (!el) return false;
    void* p = nullptr;
    HRESULT hr = el->GetCurrentPatternAs(id, iid, &p);
    if (p) static_cast<IUnknown*>(p)->Release();
    return SUCCEEDED(hr) && p != nullptr;
}

bool GetPattern(IUIAutomationElement* el, PATTERNID id, REFIID iid, void** out) {
    if (out) *out = nullptr;
    if (!el) return false;
    void* p = nullptr;
    HRESULT hr = el->GetCurrentPatternAs(id, iid, &p);
    if (SUCCEEDED(hr) && p) {
        if (out) *out = p;
        return true;
    }
    if (p) static_cast<IUnknown*>(p)->Release();
    return false;
}

const char* UiaPropertyName(PROPERTYID id) {
    switch ((int)id) {
        case (int)UIA_NamePropertyId: return "Name";
        case (int)UIA_ValueValuePropertyId: return "Value";
        case (int)UIA_ToggleToggleStatePropertyId: return "ToggleState";
        case (int)UIA_IsEnabledPropertyId: return "IsEnabled";
        case (int)UIA_HasKeyboardFocusPropertyId: return "HasKeyboardFocus";
        case (int)UIA_IsOffscreenPropertyId: return "IsOffscreen";
        case (int)UIA_AutomationIdPropertyId: return "AutomationId";
        case (int)UIA_ClassNamePropertyId: return "ClassName";
        case (int)UIA_ExpandCollapseExpandCollapseStatePropertyId: return "ExpandCollapseState";
        case (int)UIA_SelectionItemIsSelectedPropertyId: return "IsSelected";
        case (int)UIA_IsKeyboardFocusablePropertyId: return "IsKeyboardFocusable";
        default: break;
    }
    return "Property";
}

// ---------------------------------------------------------------------------
// Caps implied by the UIA control type (authoritative role) - baseline, then
// refined per element by actually querying the relevant pattern (below).
// ---------------------------------------------------------------------------
uint32_t RoleCaps(Role r) {
    switch (r) {
        case Role::Button: return CapInvoke | CapFocus;
        case Role::Link: return CapInvoke | CapFocus;
        case Role::SplitButton: return CapInvoke | CapExpand | CapFocus;
        case Role::ToggleButton: return CapInvoke | CapToggle | CapFocus;
        case Role::Checkbox: return CapToggle | CapSelect | CapFocus;
        case Role::Radio: return CapSelect | CapInvoke | CapFocus;
        case Role::MenuItem: return CapInvoke | CapExpand | CapSelect | CapFocus;
        case Role::TabItem: return CapSelect | CapInvoke | CapFocus;
        case Role::ListItem: return CapSelect | CapInvoke | CapFocus;
        case Role::TreeItem: return CapSelect | CapExpand | CapInvoke | CapFocus;
        case Role::Edit: return CapSetValue | CapText | CapFocus;
        case Role::ComboBox: return CapSetValue | CapExpand | CapFocus;
        case Role::Slider: return CapRange | CapFocus;
        case Role::Spinner: return CapRange | CapFocus;
        case Role::ProgressBar: return CapRange;
        case Role::ScrollBar: return CapRange | CapScroll | CapFocus;
        case Role::Document: return CapText | CapScroll | CapFocus;
        case Role::Text:
        case Role::Label:
        case Role::Heading: return CapText;
        case Role::List:
        case Role::Table:
        case Role::Menu: return CapScroll;
        default: return CapNone;
    }
}

// Fill real caps/state from UIA patterns.
//
// Cost control (measured, see docs/STATUS.md): every GetCurrentPatternAs is a
// cross-process round trip and a slow provider (e.g. a busy game window) makes
// each one cost tens of milliseconds. Therefore:
//   * only the roles below are probed at all,
//   * at most 2 pattern queries per element (Invoke/Value first, then the role's
//     second capability),
//   * the whole probing phase has a time budget in refresh() (probeDeadline);
//     elements that are not reached keep their role-implied caps.
bool IsProbeRole(Role r) {
    switch (r) {
        case Role::Button:
        case Role::Link:
        case Role::SplitButton:
        case Role::ToggleButton:
        case Role::Checkbox:
        case Role::Radio:
        case Role::MenuItem:
        case Role::TabItem:
        case Role::ListItem:
        case Role::TreeItem:
        case Role::Edit:
        case Role::ComboBox:
        case Role::Slider:
        case Role::Spinner:
        case Role::ProgressBar:
        case Role::ScrollBar:
        case Role::List:
        case Role::Table:
        case Role::Menu:
        case Role::Document: return true;
        default: return false;
    }
}

// Roles that also deserve the extra replay-relevant properties
// (AutomationId / ClassName / focus) - windows included so the top-level window
// still reports its HWND-relevant metadata.
bool WantsFullProps(Role r) { return r == Role::Window || r == Role::Dialog || IsProbeRole(r); }

// UIA_IsPasswordPropertyId is a text-control property: only elements that can carry
// editable text ever return true for it. Querying it for every button/list item is
// one wasted cross-process round-trip each - measured ~0.23 ms per call on a 400-node
// Chromium window (tests/probes/probe_uia_cost.cpp), i.e. several percent of the whole
// refresh. Unknown/Pane are included so a provider that reports a password box with an
// unexpected control type keeps the flag (the verifier relies on it to avoid comparing
// masked values).
bool RoleMayBePassword(Role r) {
    switch (r) {
        case Role::Edit:
        case Role::ComboBox:
        case Role::Document:
        case Role::Text:
        case Role::Pane:
        case Role::Unknown: return true;
        default: return false;
    }
}

void RefineCaps(IUIAutomationElement* el, Element& e) {
    if (!el) return;
    switch (e.role) {
        // ---- clickable: Invoke (fallback Legacy = 2nd query) ----
        case Role::Button:
        case Role::Link:
        case Role::SplitButton:
        case Role::MenuItem: {
            bool inv = HasPattern(el, UIA_InvokePatternId, IID_IUIAutomationInvokePattern);
            if (!inv)
                inv = HasPattern(el, UIA_LegacyIAccessiblePatternId,
                                 IID_IUIAutomationLegacyIAccessiblePattern);
            if (!inv) e.caps &= ~CapInvoke;
            if (e.role == Role::SplitButton || e.role == Role::MenuItem) {
                if (HasPattern(el, UIA_ExpandCollapsePatternId,
                               IID_IUIAutomationExpandCollapsePattern))
                    e.caps |= CapExpand;
                else
                    e.caps &= ~CapExpand;
            }
            break;
        }
        // ---- toggle state ----
        case Role::ToggleButton:
        case Role::Checkbox: {
            IUIAutomationTogglePattern* tp = nullptr;
            if (GetPattern(el, UIA_TogglePatternId, IID_IUIAutomationTogglePattern,
                           (void**)&tp) &&
                tp) {
                ToggleState st = ToggleState_Off;
                if (SUCCEEDED(tp->get_CurrentToggleState(&st)))
                    e.checked = (st == ToggleState_On);
                tp->Release();
            } else {
                e.caps &= ~CapToggle;
            }
            break;
        }
        // ---- selection state ----
        case Role::Radio:
        case Role::TabItem:
        case Role::ListItem: {
            IUIAutomationSelectionItemPattern* sp = nullptr;
            if (GetPattern(el, UIA_SelectionItemPatternId, IID_IUIAutomationSelectionItemPattern,
                           (void**)&sp) &&
                sp) {
                WINBOOL sel = FALSE;
                if (SUCCEEDED(sp->get_CurrentIsSelected(&sel))) e.selected = sel != FALSE;
                sp->Release();
            } else {
                e.caps &= ~CapSelect;
            }
            break;
        }
        // ---- tree item: selection + expansion (2 queries) ----
        case Role::TreeItem: {
            IUIAutomationSelectionItemPattern* sp = nullptr;
            if (GetPattern(el, UIA_SelectionItemPatternId, IID_IUIAutomationSelectionItemPattern,
                           (void**)&sp) &&
                sp) {
                WINBOOL sel = FALSE;
                if (SUCCEEDED(sp->get_CurrentIsSelected(&sel))) e.selected = sel != FALSE;
                sp->Release();
            } else {
                e.caps &= ~CapSelect;
            }
            if (!HasPattern(el, UIA_ExpandCollapsePatternId,
                            IID_IUIAutomationExpandCollapsePattern))
                e.caps &= ~CapExpand;
            break;
        }
        // ---- value ----
        case Role::Edit: {
            IUIAutomationValuePattern* vp = nullptr;
            if (GetPattern(el, UIA_ValuePatternId, IID_IUIAutomationValuePattern,
                           (void**)&vp) &&
                vp) {
                BSTR v = nullptr;
                if (SUCCEEDED(vp->get_CurrentValue(&v)) && v) e.value = BstrToUtf8(v);
                else if (v) SysFreeString(v);
                vp->Release();
            } else {
                e.caps &= ~CapSetValue;
            }
            break;
        }
        // ---- value + expansion (2 queries) ----
        case Role::ComboBox: {
            IUIAutomationValuePattern* vp = nullptr;
            bool haveValue = false;
            if (GetPattern(el, UIA_ValuePatternId, IID_IUIAutomationValuePattern,
                           (void**)&vp) &&
                vp) {
                haveValue = true;
                BSTR v = nullptr;
                if (SUCCEEDED(vp->get_CurrentValue(&v)) && v) e.value = BstrToUtf8(v);
                else if (v) SysFreeString(v);
                vp->Release();
            }
            if (!haveValue) e.caps &= ~CapSetValue;
            if (!HasPattern(el, UIA_ExpandCollapsePatternId,
                            IID_IUIAutomationExpandCollapsePattern))
                e.caps &= ~CapExpand;
            break;
        }
        // ---- range ----
        case Role::Slider:
        case Role::Spinner:
        case Role::ProgressBar:
        case Role::ScrollBar: {
            if (!HasPattern(el, UIA_RangeValuePatternId, IID_IUIAutomationRangeValuePattern))
                e.caps &= ~CapRange;
            break;
        }
        // ---- scrollable containers ----
        case Role::List:
        case Role::Table:
        case Role::Menu:
        case Role::Document: {
            if (!HasPattern(el, UIA_ScrollPatternId, IID_IUIAutomationScrollPattern))
                e.caps &= ~CapScroll;
            break;
        }
        default: break;
    }
}

// Approximate parent links from bounding rectangles: the parent is the smallest
// strictly larger rectangle that contains the element center.
void AssignParents(std::vector<Element>& elems) {
    const int n = (int)elems.size();
    if (n <= 0) return;
    std::vector<int> order((size_t)n);
    for (int i = 0; i < n; i++) order[(size_t)i] = i;
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        const long long aa = (long long)elems[(size_t)a].bounds.area();
        const long long bb = (long long)elems[(size_t)b].bounds.area();
        if (aa != bb) return aa < bb;
        return a < b;
    });
    std::vector<int> parent((size_t)n, -1);
    for (int k = 0; k < n; k++) {
        const int i = order[(size_t)k];
        const RectI& r = elems[(size_t)i].bounds;
        const PointI c = r.center();
        for (int j = k + 1; j < n; j++) {
            const int cand = order[(size_t)j];
            const RectI& cr = elems[(size_t)cand].bounds;
            if ((long long)cr.area() <= (long long)r.area()) continue;  // strictly larger only
            if (cr.contains(c)) {
                parent[(size_t)i] = cand;
                break;  // areas are ascending: first match is the tightest parent
            }
        }
    }
    // Depth: parents have a strictly larger area, i.e. they come later in the
    // ascending order, so walking the order backwards resolves depths in O(n).
    std::vector<int> depth((size_t)n, 0);
    for (int k = n - 1; k >= 0; k--) {
        const int i = order[(size_t)k];
        const int p = parent[(size_t)i];
        depth[(size_t)i] = (p >= 0) ? depth[(size_t)p] + 1 : 0;
    }
    for (int i = 0; i < n; i++) {
        elems[(size_t)i].parent = parent[(size_t)i];
        elems[(size_t)i].depth = depth[(size_t)i];
    }
}

std::string LargestUtf8Limit(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t cut = maxBytes;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;  // don't split UTF-8
    return s.substr(0, cut);
}

// UIA is a COM client: every thread that calls it needs an initialized
// apartment (MTA). The owning thread may or may not have done that already, so
// ensure it lazily per thread. If CoInitializeEx returns S_OK we initialized the
// apartment ourselves and must uninitialize on thread exit; S_FALSE means the
// caller already owns it and must not be uninitialized by us.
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

}  // namespace

// ===========================================================================
// Impl
// ===========================================================================
struct UiaModel::Impl {
    IUIAutomation* uia = nullptr;
    bool comInitialized = false;
    std::mutex mutex;                     // protects com/queue/subscription state
    std::vector<IUIAutomationElement*> com;  // AddRef'ed, index-aligned with elements_

    // ---- incremental foreground refresh cache ----
    // Studio refreshes every ~100-200 ms; re-walking the tree on every call is
    // the dominant cost, especially for Electron/Chromium and busy game windows.
    // Same foreground HWND within cacheTtlMs reuses the previous snapshot (the
    // COM element references stay valid, so actions keep working).
    HWND cachedFgHwnd = nullptr;
    double cachedAtMs = 0;
    double cachedRefreshMs = 0;
    double cacheTtlMs() const {
        const double base = 300.0;
        const double twice = cachedRefreshMs * 2.0;
        return twice > base ? twice : base;
    }

    struct RawEvent {
        IUIAutomationElement* sender = nullptr;  // AddRef'ed
        int kind = 0;                            // 0=property 1=structure 2=automation
        long detail = 0;
        double timestampMs = 0;
    };
    std::deque<RawEvent> queue;
    bool subscribed = false;
    IUnknown* propSink = nullptr;
    IUnknown* structSink = nullptr;
    IUnknown* autoSink = nullptr;

    void enqueue(int kind, long detail, IUIAutomationElement* sender);
    void clearQueueLocked();
};

// The three event sinks: separate classes because each has a distinct handler
// vtable (Wine's headers use non-flattened independent IUnknown bases; a single
// class deriving from all three would make QueryInterface ambiguous).
class PropSink final : public IUIAutomationPropertyChangedEventHandler {
public:
    explicit PropSink(UiaModel::Impl* impl) : impl_(impl) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, IID_IUIAutomationPropertyChangedEventHandler)) {
            *ppv = static_cast<IUIAutomationPropertyChangedEventHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE HandlePropertyChangedEvent(IUIAutomationElement* sender,
                                                         PROPERTYID propertyId,
                                                         VARIANT newValue) override {
        (void)newValue;
        if (impl_) impl_->enqueue(0, (long)(int)propertyId, sender);
        return S_OK;
    }

private:
    UiaModel::Impl* impl_;
    volatile LONG ref_ = 1;
};

class StructSink final : public IUIAutomationStructureChangedEventHandler {
public:
    explicit StructSink(UiaModel::Impl* impl) : impl_(impl) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, IID_IUIAutomationStructureChangedEventHandler)) {
            *ppv = static_cast<IUIAutomationStructureChangedEventHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE HandleStructureChangedEvent(IUIAutomationElement* sender,
                                                          StructureChangeType changeType,
                                                          SAFEARRAY* runtimeId) override {
        (void)runtimeId;
        if (impl_) impl_->enqueue(1, (long)(int)changeType, sender);
        return S_OK;
    }

private:
    UiaModel::Impl* impl_;
    volatile LONG ref_ = 1;
};

class AutoSink final : public IUIAutomationEventHandler {
public:
    explicit AutoSink(UiaModel::Impl* impl) : impl_(impl) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IUIAutomationEventHandler)) {
            *ppv = static_cast<IUIAutomationEventHandler*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE HandleAutomationEvent(IUIAutomationElement* sender,
                                                    EVENTID eventId) override {
        if (impl_) impl_->enqueue(2, (long)(int)eventId, sender);
        return S_OK;
    }

private:
    UiaModel::Impl* impl_;
    volatile LONG ref_ = 1;
};

void UiaModel::Impl::enqueue(int kind, long detail, IUIAutomationElement* sender) {
    std::lock_guard<std::mutex> lock(mutex);
    RawEvent ev;
    ev.kind = kind;
    ev.detail = detail;
    ev.timestampMs = NowMs();
    if (sender) {
        ev.sender = sender;
        ev.sender->AddRef();
    }
    queue.push_back(ev);
    // Bounded queue: never let an event storm grow without limit.
    while (queue.size() > 256) {
        if (queue.front().sender) queue.front().sender->Release();
        queue.pop_front();
    }
}

void UiaModel::Impl::clearQueueLocked() {
    for (auto& ev : queue)
        if (ev.sender) ev.sender->Release();
    queue.clear();
}

// ===========================================================================
// UiaModel
// ===========================================================================
UiaModel::UiaModel() : impl_(new Impl()) {}

UiaModel::~UiaModel() { shutdown(); }

bool UiaModel::available() {
    static std::atomic<int> cached(-1);
    int v = cached.load();
    if (v >= 0) return v != 0;
    HMODULE m = GetModuleHandleW(L"uiautomationcore.dll");
    if (!m) m = LoadLibraryW(L"uiautomationcore.dll");
    cached.store(m ? 1 : 0);
    return m != nullptr;
}

bool UiaModel::initialize() {
    if (ready_) return true;
    lastError_.clear();

    // UIA client: MTA. If the thread was already initialized in another mode we
    // keep going (COM will marshal); only a hard failure is fatal.
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        impl_->comInitialized = true;
    } else if (hr == RPC_E_CHANGED_MODE) {
        lastError_ = "CoInitializeEx: thread already in a different apartment (continuing)";
    } else {
        char buf[64];
        snprintf(buf, sizeof(buf), "CoInitializeEx failed 0x%08lX", (unsigned long)hr);
        lastError_ = buf;
        return false;
    }

    IUIAutomation* uia = nullptr;
    hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_IUIAutomation,
                          (void**)&uia);
    if (FAILED(hr) || !uia) {
        char buf[80];
        snprintf(buf, sizeof(buf), "CoCreateInstance(CUIAutomation) failed 0x%08lX",
                 (unsigned long)hr);
        lastError_ = buf;
        if (impl_->comInitialized) {
            CoUninitialize();
            impl_->comInitialized = false;
        }
        return false;
    }
    impl_->uia = uia;
    ready_ = true;
    // Warm up the UIA client: the very first cross-process call activates the
    // accessibility bridge (MSAA/UIA proxies) and can cost hundreds of
    // milliseconds - or seconds for a cold Chromium window. Pay it once here so
    // the first timed refresh() is representative instead of looking like a
    // stalled provider. The warm-up result is discarded.
    {
        IUIAutomationElement* root = nullptr;
        if (SUCCEEDED(uia->GetRootElement(&root)) && root) root->Release();
        HWND fg = ForegroundRoot();
        if (fg) {
            IUIAutomationElement* el = nullptr;
            if (SUCCEEDED(uia->ElementFromHandle(ToUiaHwnd(fg), &el)) && el) {
                IUIAutomationCondition* cond = nullptr;
                if (SUCCEEDED(uia->CreateTrueCondition(&cond)) && cond) {
                    IUIAutomationElementArray* arr = nullptr;
                    el->FindAll(TreeScope_Subtree, cond, &arr);
                    if (arr) arr->Release();
                    cond->Release();
                }
                el->Release();
            }
        }
    }
    return true;
}

void UiaModel::shutdown() {
    if (!impl_) {
        ready_ = false;
        return;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // NOTE: cannot call unsubscribeChanges() here - it takes the same
        // non-recursive mutex (self-deadlock). Inline the removal instead.
        if (impl_->uia && impl_->subscribed) impl_->uia->RemoveAllEventHandlers();
        impl_->propSink = nullptr;
        impl_->structSink = nullptr;
        impl_->autoSink = nullptr;
        impl_->subscribed = false;
        if (impl_->uia) {
            for (auto* p : impl_->com)
                if (p) p->Release();
            impl_->com.clear();
            impl_->clearQueueLocked();
            impl_->uia->Release();
            impl_->uia = nullptr;
        } else {
            impl_->clearQueueLocked();
        }
        impl_->cachedFgHwnd = nullptr;
        impl_->cachedAtMs = 0;
    }
    elements_.clear();
    if (impl_->comInitialized) {
        CoUninitialize();
        impl_->comInitialized = false;
    }
    ready_ = false;
}

int UiaModel::refresh(const UiaOptions& options) {
    const double t0 = NowMs();
    EnsureThreadCom();
    lastRefreshMs_ = 0;
    lastError_.clear();
    if (!ready_ && !initialize()) return 0;

    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->uia) return 0;

    const bool foregroundPath = options.foregroundOnly || !options.fullDesktop;
    HWND fg = foregroundPath ? ForegroundRoot() : nullptr;
    // Callers that are themselves on screen (Studio) can look through themselves
    // by naming an explicit target window.
    const bool explicitTarget = foregroundPath && options.targetHwnd;
    if (explicitTarget) fg = static_cast<HWND>(options.targetHwnd);

    // ---- incremental cache: same foreground window & still fresh -> reuse ----
    // Studio polls every 100-200 ms; walking the same tree again is pure waste
    // (and for Chromium/Electron/game windows it is the expensive part).
    // The cached COM element references stay AddRef'ed, so actions keep working.
    if (!options.bypassSnapshotCache && foregroundPath && fg && IsWindow(fg) &&
        !elements_.empty() && impl_->cachedFgHwnd == fg) {
        const double ageMs = t0 - impl_->cachedAtMs;
        const double ttlMs = impl_->cacheTtlMs();
        if (ageMs <= ttlMs) {
            lastRefreshMs_ = NowMs() - t0;
            PC_LOGD("vision", "[uia] refresh cache-HIT hwnd=%p elems=%d age=%.1fms ttl=%.0fms",
                    (void*)fg, (int)elements_.size(), ageMs, ttlMs);
            return (int)elements_.size();
        }
    }

    // Old COM refs die here; queued events referencing the old mapping are
    // stale, so drop them too.
    impl_->clearQueueLocked();
    for (auto* p : impl_->com)
        if (p) p->Release();
    impl_->com.clear();
    elements_.clear();
    impl_->cachedFgHwnd = nullptr;
    impl_->cachedAtMs = 0;

    double tFromHandle = 0, tFindAll = 0, tProps = 0, tPattern = 0, tParents = 0;
    int patternProbes = 0;
    int offscreenSkipped = 0;  // nodes discarded before the expensive property round-trips
    int passwordProbes = 0;    // IsPassword queries actually issued (text-capable roles only)
    bool budgetTruncated = false;

    IUIAutomationElement* root = nullptr;
    TreeScope scope = TreeScope_Descendants;
    if (foregroundPath && fg && IsWindow(fg)) {
        const double a = NowMs();
        HRESULT hr = impl_->uia->ElementFromHandle(ToUiaHwnd(fg), &root);
        tFromHandle = NowMs() - a;
        if (FAILED(hr) || !root) root = nullptr;
        if (root) {
            scope = TreeScope_Subtree;
            // Diagnostics (also useful in the field): confirm the root really is
            // the foreground window we asked for.
            BSTR rname = nullptr;
            CONTROLTYPEID rct = 0;
            RECT rr = {0, 0, 0, 0};
            root->get_CurrentName(&rname);
            root->get_CurrentControlType(&rct);
            root->get_CurrentBoundingRectangle(&rr);
            PC_LOGD("vision",
                    "[uia] fg root hwnd=%p name=\"%s\" type=%d rect=(%ld,%ld %ldx%ld) "
                    "elementFromHandle=%.2fms",
                    (void*)fg, rname ? WideToUtf8(rname).c_str() : "", (int)rct, (long)rr.left,
                    (long)rr.top, (long)(rr.right - rr.left), (long)(rr.bottom - rr.top),
                    tFromHandle);
            if (rname) SysFreeString(rname);
        }
    }
    std::string fgTitle;
    if (fg) {
        wchar_t title[512] = {0};
        GetWindowTextW(fg, title, 511);
        fgTitle = WideToUtf8(title);
    }
    if (!root && explicitTarget) {
        lastError_ = "UIA target window unavailable";
        lastRefreshMs_ = NowMs() - t0;
        return 0;
    }
    if (!root) {
        // Unscoped foreground path failed (or full-desktop requested).
        fg = nullptr;
        const double a = NowMs();
        HRESULT hr = impl_->uia->GetRootElement(&root);
        tFromHandle += NowMs() - a;
        if (FAILED(hr) || !root) {
            char buf[80];
            snprintf(buf, sizeof(buf), "GetRootElement failed 0x%08lX", (unsigned long)hr);
            lastError_ = buf;
            lastRefreshMs_ = NowMs() - t0;
            return 0;
        }
        scope = TreeScope_Descendants;
    }

    IUIAutomationCondition* cond = nullptr;
    impl_->uia->CreateTrueCondition(&cond);
    IUIAutomationElementArray* arr = nullptr;
    PC_LOGD("vision", "[uia] FindAll start scope=%d fg=%d hwnd=%p",
            foregroundPath ? (int)TreeScope_Subtree : (int)TreeScope_Descendants,
            foregroundPath ? 1 : 0, (void*)fg);
    {
        const double a = NowMs();
        HRESULT hrFind = root->FindAll(scope, cond, &arr);
        tFindAll = NowMs() - a;
        root->Release();
        if (cond) cond->Release();
        if (FAILED(hrFind) || !arr) {
            char buf[80];
            snprintf(buf, sizeof(buf), "FindAll failed 0x%08lX", (unsigned long)hrFind);
            lastError_ = buf;
            lastRefreshMs_ = NowMs() - t0;
            PC_LOGD("vision", "[uia] refresh fg=%d elements=0 (FindAll FAILED hr=0x%08lX in %.1fms)",
                    foregroundPath ? 1 : 0, (unsigned long)hrFind, tFindAll);
            return 0;
        }
    }
    int count = 0;
    arr->get_Length(&count);
    const int rawCount = count;  // diagnostics: raw provider count before capping
    PC_LOGD("vision", "[uia] FindAll done rawCount=%d in %.1fms", rawCount, tFindAll);
    if (count < 0) count = 0;
    // Foreground fast path: hard cap of 800 elements (a 1080p screen has no more
    // actionable elements than that; Chromium can expose thousands of offscreen
    // DOM nodes).
    int maxElems = options.maxElements;
    if (foregroundPath) {
        if (maxElems <= 0 || maxElems > 800) maxElems = 800;
    } else if (maxElems <= 0) {
        maxElems = 4000;
    }
    if (count > maxElems) count = maxElems;
    if (count != rawCount)
        PC_LOGD("vision", "[uia] element cap %d -> %d (maxElements=%d)", rawCount, count,
                maxElems);

    std::vector<Element> raw;
    std::vector<IUIAutomationElement*> rawCom;
    raw.reserve((size_t)count);
    rawCom.reserve((size_t)count);

    // Budgets are measured from the start of the *element processing* phase, not
    // from refresh() entry: a cold first FindAll (UIA/MSAA activation, Chromium
    // lazy a11y build) can take seconds by itself and must not zero out the list.
    // Foreground path: ~1.5 s of property processing; full desktop: one-off 10 s.
    const double propsBudgetMs = foregroundPath ? 1500.0 : 10000.0;
    double propsStart = 0;
    double probeDeadline = 0;

    propsStart = NowMs();
    // Pattern probes have their own (tighter) budget - they are the first thing
    // to skip when the provider is slow.
    probeDeadline = propsStart + (foregroundPath ? 200.0 : 1000.0);
    for (int i = 0; i < count; i++) {
        if ((i & 31) == 0 && NowMs() - propsStart > propsBudgetMs) {
            budgetTruncated = true;
            break;
        }
        IUIAutomationElement* el = nullptr;
        if (FAILED(arr->GetElement(i, &el)) || !el) continue;

        Element e;
        e.source = ElementSource::Uia;
        e.id = (int)raw.size();  // provisional; renumbered after filtering

        const double pe0 = NowMs();
        // -- geometry + visibility FIRST: two provider calls decide whether the node
        //    is kept at all. Chromium/Electron/WebView trees (and any scrolled list)
        //    are mostly offscreen nodes; fetching all seven properties before the
        //    filter cost five round-trips per discarded element. Measured with
        //    tests/probes/probe_uia_cost.cpp (~0.23 ms per cross-process UIA call on
        //    a 400-node Chromium window), this is the single biggest, and purely
        //    behavioural-neutral, saving in this loop: the surviving set is identical.
        RECT r = {0, 0, 0, 0};
        const bool hasRect = SUCCEEDED(el->get_CurrentBoundingRectangle(&r));
        if (hasRect) {
            e.screenBounds = RectI((int)r.left, (int)r.top, (int)(r.right - r.left),
                                   (int)(r.bottom - r.top));
            e.bounds = e.screenBounds;  // UIA convention: desktop physical px (see file header)
        }
        WINBOOL offscreen = FALSE;
        if (SUCCEEDED(el->get_CurrentIsOffscreen(&offscreen))) e.offscreen = offscreen != FALSE;
        e.visible = !e.offscreen;
        if (!hasRect || e.screenBounds.empty() || (e.offscreen && !options.includeOffscreen)) {
            ++offscreenSkipped;
            el->Release();
            tProps += NowMs() - pe0;
            continue;
        }

        // -- then the properties a kept element actually needs: role / name / state --
        CONTROLTYPEID ct = 0;
        if (SUCCEEDED(el->get_CurrentControlType(&ct))) e.role = roleFromUia((int)ct);
        BSTR name = nullptr;
        if (SUCCEEDED(el->get_CurrentName(&name)) && name) e.text = BstrToUtf8(name);
        else if (name) SysFreeString(name);
        WINBOOL enabled = TRUE;
        if (SUCCEEDED(el->get_CurrentIsEnabled(&enabled))) e.enabled = enabled != FALSE;
        // Password edits never hand their value back; knowing this prevents the
        // agent from "verifying" a successful fill by re-reading an empty box.
        // Only text-capable roles can be password boxes (see RoleMayBePassword).
        if (RoleMayBePassword(e.role)) {
            WINBOOL isPassword = FALSE;
            if (SUCCEEDED(el->get_CurrentIsPassword(&isPassword))) e.password = isPassword != FALSE;
            ++passwordProbes;
        }
        // Owning process: a real click must reach a window of this process. Knowing the
        // pid lets the click path refuse a point covered by some other application
        // instead of pressing on whatever happens to be on top.
        {
            int pidValue = 0;
            if (SUCCEEDED(el->get_CurrentProcessId(&pidValue))) e.pid = pidValue;
        }

        // -- extra replay properties only for actionable roles + windows --
        const bool fullProps = WantsFullProps(e.role);
        if (fullProps) {
            WINBOOL focused = FALSE;
            if (SUCCEEDED(el->get_CurrentHasKeyboardFocus(&focused))) e.focused = focused != FALSE;
            BSTR aid = nullptr;
            if (SUCCEEDED(el->get_CurrentAutomationId(&aid)) && aid) e.automationId = BstrToUtf8(aid);
            else if (aid) SysFreeString(aid);
            BSTR cls = nullptr;
            if (SUCCEEDED(el->get_CurrentClassName(&cls)) && cls) e.className = BstrToUtf8(cls);
            else if (cls) SysFreeString(cls);
        }
        tProps += NowMs() - pe0;

        // -- pattern probes: whitelisted roles only, <=2 queries, global deadline --
        e.caps = RoleCaps(e.role);
        if (fullProps && NowMs() < probeDeadline) {
            const double pp0 = NowMs();
            RefineCaps(el, e);
            tPattern += NowMs() - pp0;
            ++patternProbes;
        }
        e.context = fgTitle;  // refined below to the top-level window name

        raw.push_back(std::move(e));
        rawCom.push_back(el);  // holds the reference, released via impl_->com later
    }
    arr->Release();

    if (raw.empty()) {
        lastRefreshMs_ = NowMs() - t0;
        PC_LOGD("vision",
                "[uia] refresh fg=%d elements=0 total=%.2fms [fromHandle %.2f findAll %.2f "
                "props %.2f] truncated=%d offscreenSkipped=%d passwordProbes=%d",
                foregroundPath ? 1 : 0, lastRefreshMs_, tFromHandle, tFindAll, tProps,
                budgetTruncated ? 1 : 0, offscreenSkipped, passwordProbes);
        return 0;
    }

    const double pa = NowMs();
    AssignParents(raw);
    tParents = NowMs() - pa;

    // Filter by depth and build the final, renumbered vectors.
    std::vector<int> remap(raw.size(), -1);
    elements_.reserve(raw.size());
    impl_->com.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); i++) {
        Element& e = raw[i];
        if (options.maxDepth > 0 && e.depth > options.maxDepth) continue;
        const int newId = (int)elements_.size();
        remap[i] = newId;
        e.id = newId;
        elements_.push_back(e);
        impl_->com.push_back(rawCom[i]);
        rawCom[i] = nullptr;  // ownership moved
    }
    // Recompute parents/ids against the filtered list + per-subtree context.
    for (size_t i = 0; i < elements_.size(); i++) {
        Element& e = elements_[i];
        const int oldParent = e.parent;
        e.parent = (oldParent >= 0 && (size_t)oldParent < remap.size())
                       ? remap[(size_t)oldParent]
                       : -1;
    }
    // Context: nearest top-level window name in the approximated ancestry.
    for (auto& e : elements_) {
        if (!e.context.empty()) continue;
        int cur = e.parent;
        int guard = 0;
        while (cur >= 0 && cur < (int)elements_.size() && guard++ < 64) {
            const Element& p = elements_[(size_t)cur];
            if (p.role == Role::Window || p.role == Role::Dialog) {
                e.context = p.text;
                break;
            }
            cur = p.parent;
        }
    }
    for (auto& e : elements_) {
        if (e.context.empty()) e.context = fgTitle;
    }

    for (auto* p : rawCom)
        if (p) p->Release();

    lastRefreshMs_ = NowMs() - t0;
    // Arm the incremental cache with a TTL proportional to this refresh so a
    // slow provider is not re-walked on every Studio/engine tick.
    impl_->cachedRefreshMs = lastRefreshMs_;
    if (foregroundPath && fg) {
        impl_->cachedFgHwnd = fg;
        impl_->cachedAtMs = NowMs();
    }
    PC_LOGD("vision",
            "[uia] refresh fg=%d hwnd=%p elems=%d/%d total=%.2fms [fromHandle %.2f findAll %.2f "
            "props %.2f pattern %.2f(%d probes) parents %.2f] truncated=%d offscreenSkipped=%d "
            "passwordProbes=%d",
            foregroundPath ? 1 : 0, (void*)fg, (int)elements_.size(), count, lastRefreshMs_,
            tFromHandle, tFindAll, tProps, tPattern, patternProbes, tParents,
            budgetTruncated ? 1 : 0, offscreenSkipped, passwordProbes);
    return (int)elements_.size();
}

const Element* UiaModel::find(int id) const {
    if (id < 0 || (size_t)id >= elements_.size()) return nullptr;
    return &elements_[(size_t)id];
}

const Element* UiaModel::elementFromPoint(const PointI& screenPoint) const {
    EnsureThreadCom();
    if (!impl_ || !impl_->uia) return nullptr;
    POINT pt;
    pt.x = screenPoint.x;
    pt.y = screenPoint.y;
    IUIAutomationElement* hit = nullptr;
    HRESULT hr = impl_->uia->ElementFromPoint(pt, &hit);
    if (FAILED(hr) || !hit) {
        // Even without a live hit test we can still answer from the snapshot.
        return nullptr;
    }
    RECT r = {0, 0, 0, 0};
    hit->get_CurrentBoundingRectangle(&r);
    BSTR nm = nullptr;
    std::string hitName;
    if (SUCCEEDED(hit->get_CurrentName(&nm)) && nm) hitName = BstrToUtf8(nm);
    else if (nm) SysFreeString(nm);
    hit->Release();

    const RectI hitRect((int)r.left, (int)r.top, (int)(r.right - r.left), (int)(r.bottom - r.top));
    // Exact bounds match first (same provider => same physical pixels).
    for (auto& e : elements_) {
        if (e.screenBounds == hitRect && (hitName.empty() || e.text == hitName)) return &e;
    }
    // Fall back to the smallest snapshot element containing the point.
    const Element* best = nullptr;
    for (auto& e : elements_) {
        if (!e.screenBounds.contains(screenPoint)) continue;
        if (!best || e.screenBounds.area() < best->screenBounds.area()) best = &e;
    }
    return best;
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------
namespace {
// Copy out (with AddRef) the COM element for an id; caller must Release.
IUIAutomationElement* GrabElement(const std::vector<IUIAutomationElement*>& com, int id) {
    if (id < 0 || (size_t)id >= com.size()) return nullptr;
    IUIAutomationElement* el = com[(size_t)id];
    if (!el) return nullptr;
    el->AddRef();
    return el;
}

HWND NativeWindowOf(IUIAutomation* uia, IUIAutomationElement* el) {
    if (!el) return nullptr;
    UIA_HWND h = nullptr;
    if (SUCCEEDED(el->get_CurrentNativeWindowHandle(&h)) && h) return FromUiaHwnd(h);
    if (!uia) return nullptr;
    IUIAutomationTreeWalker* walker = nullptr;
    if (FAILED(uia->get_ControlViewWalker(&walker)) || !walker) return nullptr;
    IUIAutomationElement* cur = el;
    cur->AddRef();
    HWND found = nullptr;
    for (int depth = 0; depth < 12 && cur && !found; depth++) {
        UIA_HWND ch = nullptr;
        if (SUCCEEDED(cur->get_CurrentNativeWindowHandle(&ch)) && ch) {
            found = FromUiaHwnd(ch);
            break;
        }
        IUIAutomationElement* parent = nullptr;
        HRESULT hr = walker->GetParentElement(cur, &parent);
        cur->Release();
        cur = nullptr;
        if (FAILED(hr) || !parent) break;
        cur = parent;
    }
    if (cur) cur->Release();
    walker->Release();
    return found;
}
}  // namespace

bool UiaModel::matchesPoint(int elementId, const PointI& screenPoint) const {
    EnsureThreadCom();
    if (!impl_ || !impl_->uia) return false;
    IUIAutomationElement* expected = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        expected = GrabElement(impl_->com, elementId);
    }
    if (!expected) return false;
    const POINT point{screenPoint.x, screenPoint.y};
    IUIAutomationElement* hit = nullptr;
    BOOL same = FALSE;
    if (SUCCEEDED(impl_->uia->ElementFromPoint(point, &hit)) && hit &&
        FAILED(impl_->uia->CompareElements(expected, hit, &same))) {
        same = FALSE;
    }
    if (hit) hit->Release();
    expected->Release();
    return same != FALSE;
}

namespace {
struct ReleaseComRef {
    void operator()(IUnknown* ref) const { ref->Release(); }
};

template <typename T>
using ComRef = std::unique_ptr<T, ReleaseComRef>;

bool InNativeScope(HWND window, HWND root, DWORD processId) {
    DWORD ownerPid = 0;
    return window && GetWindowThreadProcessId(window, &ownerPid) && ownerPid == processId &&
           GetAncestor(window, GA_ROOT) == root;
}

bool ReadActionBounds(IUIAutomationElement* element, RECT& bounds) {
    BOOL enabled = FALSE, offscreen = TRUE;
    return SUCCEEDED(element->get_CurrentIsEnabled(&enabled)) && enabled &&
           SUCCEEDED(element->get_CurrentIsOffscreen(&offscreen)) && !offscreen &&
           SUCCEEDED(element->get_CurrentBoundingRectangle(&bounds)) && !IsRectEmpty(&bounds);
}
}  // namespace

std::vector<PointI> UiaModel::candidatePoints(int elementId) const {
    EnsureThreadCom();
    if (!impl_) return {};
    ComRef<IUIAutomationElement> target;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        target.reset(GrabElement(impl_->com, elementId));
    }
    RECT bounds{};
    if (!target || !ReadActionBounds(target.get(), bounds)) return {};

    std::vector<PointI> points;
    POINT clickable{};
    BOOL gotPoint = FALSE;
    if (SUCCEEDED(target->GetClickablePoint(&clickable, &gotPoint)) && gotPoint &&
        PtInRect(&bounds, clickable))
        points.emplace_back(clickable.x, clickable.y);

    const int64_t width = int64_t{bounds.right} - bounds.left;
    const int64_t height = int64_t{bounds.bottom} - bounds.top;
    const auto add = [&](int xQuarter, int yQuarter) {
        const PointI point(static_cast<int>(bounds.left + width * xQuarter / 4),
                           static_cast<int>(bounds.top + height * yQuarter / 4));
        if (std::find(points.begin(), points.end(), point) == points.end()) points.push_back(point);
    };
    add(2, 2);
    // A narrow overlay can cover the center without blocking the whole control.
    if (width >= 12) { add(1, 2); add(3, 2); }
    if (height >= 12) { add(2, 1); add(2, 3); }
    return points;
}

UiaPointMatch UiaModel::classifyPoint(int elementId, const PointI& screenPoint, void* rootHwnd,
                                      unsigned long processId) const {
    using Match = UiaPointMatch;
    const HWND root = static_cast<HWND>(rootHwnd);
    if (!impl_ || !root || !processId) return Match::Unavailable;
    if (!InNativeScope(root, root, processId)) return Match::Mismatch;
    const POINT point{screenPoint.x, screenPoint.y};
    const HWND receiver = WindowFromPoint(point);
    if (!InNativeScope(receiver, root, processId)) return Match::Mismatch;

    EnsureThreadCom();
    ComRef<IUIAutomation> automation;
    ComRef<IUIAutomationElement> target;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->uia) return Match::Unavailable;
        impl_->uia->AddRef();
        automation.reset(impl_->uia);
        target.reset(GrabElement(impl_->com, elementId));
    }
    RECT bounds{};
    if (!target || !ReadActionBounds(target.get(), bounds)) return Match::Unavailable;
    if (!PtInRect(&bounds, point)) return Match::Mismatch;

    IUIAutomationElement* rawHit = nullptr;
    const HRESULT hitHr = automation->ElementFromPoint(point, &rawHit);
    ComRef<IUIAutomationElement> cur(rawHit);
    if (FAILED(hitHr) || !cur) return Match::Unavailable;

    ComRef<IUIAutomationTreeWalker> walker;
    Match identity = Match::Unavailable;
    constexpr int maxParentHops = 24;
    for (int hops = 0; hops <= maxParentHops; ++hops) {
        int nodePid = 0;
        UIA_HWND native = 0;
        if (FAILED(cur->get_CurrentProcessId(&nodePid)) ||
            FAILED(cur->get_CurrentNativeWindowHandle(&native))) return Match::Unavailable;
        const HWND nodeHwnd = FromUiaHwnd(native);
        if (static_cast<DWORD>(nodePid) != processId ||
            (nodeHwnd && !InNativeScope(nodeHwnd, root, processId))) return Match::Mismatch;

        if (identity == Match::Unavailable) {
            BOOL same = FALSE;
            if (FAILED(automation->CompareElements(target.get(), cur.get(), &same)))
                return Match::Unavailable;
            if (same) identity = hops == 0 ? Match::Target : Match::Descendant;
        }
        // A HWND on the hit alone does not anchor a virtual target. Require a
        // native owner on the target or on its raw ancestry, as well as identity.
        if (identity != Match::Unavailable && nodeHwnd) {
            if (WindowFromPoint(point) != receiver || !InNativeScope(receiver, root, processId) ||
                !InNativeScope(root, root, processId)) return Match::Mismatch;
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (static_cast<size_t>(elementId) >= impl_->com.size() ||
                impl_->com[static_cast<size_t>(elementId)] != target.get()) return Match::Unavailable;
            return identity;
        }
        if (hops == maxParentHops) break;
        if (!walker) {
            IUIAutomationTreeWalker* rawWalker = nullptr;
            const HRESULT walkerHr = automation->get_RawViewWalker(&rawWalker);
            walker.reset(rawWalker);
            if (FAILED(walkerHr) || !walker) return Match::Unavailable;
        }
        IUIAutomationElement* rawParent = nullptr;
        const HRESULT parentHr = walker->GetParentElement(cur.get(), &rawParent);
        cur.reset(rawParent);
        if (FAILED(parentHr)) return Match::Unavailable;
        if (!cur) return identity == Match::Unavailable ? Match::Mismatch : Match::Unavailable;
    }
    return Match::Unavailable;
}

bool UiaModel::readNativeButton(void* childHwnd, unsigned long processId, std::string& name,
                                PointI& screenPoint) {
    const HWND child = static_cast<HWND>(childHwnd);
    EnsureThreadCom();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->uia) {
        // Unlike initialize(), do not warm up against the unrelated foreground window.
        if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_IUIAutomation, (void**)&impl_->uia)) || !impl_->uia)
            return false;
        ready_ = true;
    }
    struct ElementRef {
        IUIAutomationElement* value = nullptr;
        ~ElementRef() { if (value) value->Release(); }
    } element, live;
    if (FAILED(impl_->uia->ElementFromHandle(ToUiaHwnd(child), &element.value)) || !element.value)
        return false;
    auto readIdentity = [&](IUIAutomationElement* el, std::string& label, RECT& rect) {
        UIA_HWND native = 0;
        int pid = 0;
        CONTROLTYPEID type = 0;
        BOOL enabled = FALSE, offscreen = TRUE;
        if (FAILED(el->get_CurrentNativeWindowHandle(&native)) || FromUiaHwnd(native) != child ||
            FAILED(el->get_CurrentProcessId(&pid)) || static_cast<unsigned long>(pid) != processId ||
            FAILED(el->get_CurrentControlType(&type)) || type != UIA_ButtonControlTypeId ||
            FAILED(el->get_CurrentIsEnabled(&enabled)) || !enabled ||
            FAILED(el->get_CurrentIsOffscreen(&offscreen)) || offscreen ||
            FAILED(el->get_CurrentBoundingRectangle(&rect)) || IsRectEmpty(&rect)) return false;
        BSTR title = nullptr;
        const HRESULT hr = el->get_CurrentName(&title);
        label = BstrToUtf8(title);
        return SUCCEEDED(hr) && !label.empty();
    };
    RECT bounds{}, liveBounds{};
    std::string label, liveLabel;
    BOOL same = FALSE;
    if (!readIdentity(element.value, label, bounds) ||
        FAILED(impl_->uia->ElementFromHandle(ToUiaHwnd(child), &live.value)) || !live.value ||
        FAILED(impl_->uia->CompareElements(element.value, live.value, &same)) || !same ||
        !readIdentity(live.value, liveLabel, liveBounds) || label != liveLabel ||
        !EqualRect(&bounds, &liveBounds)) return false;
    name = std::move(label);
    screenPoint = {static_cast<int>((static_cast<int64_t>(bounds.left) + bounds.right) / 2),
                   static_cast<int>((static_cast<int64_t>(bounds.top) + bounds.bottom) / 2)};
    return true;
}

bool UiaModel::invoke(int elementId) {
    EnsureThreadCom();
    if (!impl_ || !impl_->uia) return false;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    IUIAutomationElement* el = GrabElement(impl_->com, elementId);
    if (!el) {
        lock.unlock();
        lastError_ = "invoke: no element";
        return false;
    }
    lock.unlock();

    bool ok = false;
    IUIAutomationInvokePattern* ip = nullptr;
    if (GetPattern(el, UIA_InvokePatternId, IID_IUIAutomationInvokePattern, (void**)&ip) && ip) {
        ok = SUCCEEDED(ip->Invoke());
        ip->Release();
    }
    if (!ok) {
        // Legacy fallback: MSAA-based controls only expose DoDefaultAction.
        IUIAutomationLegacyIAccessiblePattern* lp = nullptr;
        if (GetPattern(el, UIA_LegacyIAccessiblePatternId,
                       IID_IUIAutomationLegacyIAccessiblePattern, (void**)&lp) && lp) {
            ok = SUCCEEDED(lp->DoDefaultAction());
            lp->Release();
        }
    }
    el->Release();
    if (!ok) lastError_ = "invoke: InvokePattern/LegacyIAccessible unavailable or failed";
    return ok;
}

bool UiaModel::invokeScopedListItem(int elementId, void* rootHwnd, unsigned long processId,
                                    const std::string& name, const std::string& className,
                                    const std::function<bool()>& allowDispatch) {
    EnsureThreadCom();
    const HWND root = static_cast<HWND>(rootHwnd);
    if (!impl_ || !root || !processId || name.empty() || className.empty() ||
        GetForegroundWindow() != root || !InNativeScope(root, root, processId)) return false;
    ComRef<IUIAutomation> automation;
    ComRef<IUIAutomationElement> target;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->uia) return false;
        impl_->uia->AddRef();
        automation.reset(impl_->uia);
        target.reset(GrabElement(impl_->com, elementId));
    }
    if (!target) return false;
    IUIAutomationInvokePattern* raw = nullptr;
    const bool gotPattern = GetPattern(target.get(), UIA_InvokePatternId, IID_IUIAutomationInvokePattern,
                                       reinterpret_cast<void**>(&raw));
    ComRef<IUIAutomationInvokePattern> pattern(raw);
    if (!gotPattern || !pattern) return false;

    RECT bounds{};
    int pid = 0;
    CONTROLTYPEID type = 0;
    if (!ReadActionBounds(target.get(), bounds) || FAILED(target->get_CurrentProcessId(&pid)) ||
        static_cast<unsigned long>(pid) != processId || FAILED(target->get_CurrentControlType(&type)) ||
        type != UIA_ListItemControlTypeId) return false;
    BSTR liveName = nullptr, liveClass = nullptr;
    const bool sameLabel = SUCCEEDED(target->get_CurrentName(&liveName)) && liveName &&
        BstrToUtf8(liveName) == name && SUCCEEDED(target->get_CurrentClassName(&liveClass)) &&
        liveClass && BstrToUtf8(liveClass) == className;
    SysFreeString(liveName);
    SysFreeString(liveClass);
    if (!sameLabel || !InNativeScope(NativeWindowOf(automation.get(), target.get()), root, processId)) return false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (static_cast<size_t>(elementId) >= impl_->com.size() ||
            impl_->com[static_cast<size_t>(elementId)] != target.get()) return false;
    }
    if (!allowDispatch || !allowDispatch() || GetForegroundWindow() != root ||
        !InNativeScope(root, root, processId)) return false;
    return SUCCEEDED(pattern->Invoke());
}

bool UiaModel::setValue(int elementId, const std::string& utf8) {
    EnsureThreadCom();
    if (!impl_ || !impl_->uia) return false;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    IUIAutomationElement* el = GrabElement(impl_->com, elementId);
    if (!el) {
        lock.unlock();
        lastError_ = "setValue: no element";
        return false;
    }
    lock.unlock();
    bool ok = false;
    IUIAutomationValuePattern* vp = nullptr;
    if (GetPattern(el, UIA_ValuePatternId, IID_IUIAutomationValuePattern, (void**)&vp) && vp) {
        std::wstring w = Utf8ToWide(utf8);
        BSTR b = SysAllocString(w.c_str());
        ok = b != nullptr && SUCCEEDED(vp->SetValue(b));
        if (b) SysFreeString(b);
        vp->Release();
    }
    el->Release();
    if (!ok) lastError_ = "setValue: ValuePattern unavailable or read-only";
    return ok;
}

bool UiaModel::getValue(int elementId, std::string& out) const {
    EnsureThreadCom();
    out.clear();
    if (!impl_ || !impl_->uia) return false;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    IUIAutomationElement* el = GrabElement(impl_->com, elementId);
    if (!el) {
        lock.unlock();
        lastError_ = "getValue: no element";
        return false;
    }
    lock.unlock();
    bool ok = false;
    IUIAutomationValuePattern* vp = nullptr;
    if (GetPattern(el, UIA_ValuePatternId, IID_IUIAutomationValuePattern, (void**)&vp) && vp) {
        BSTR b = nullptr;
        if (SUCCEEDED(vp->get_CurrentValue(&b)) && b) {
            out = BstrToUtf8(b);
            ok = true;
        } else if (b) {
            SysFreeString(b);
        }
        vp->Release();
    }
    if (!ok) {
        IUIAutomationLegacyIAccessiblePattern* lp = nullptr;
        if (GetPattern(el, UIA_LegacyIAccessiblePatternId,
                       IID_IUIAutomationLegacyIAccessiblePattern, (void**)&lp) && lp) {
            BSTR b = nullptr;
            if (SUCCEEDED(lp->get_CurrentValue(&b)) && b) {
                out = BstrToUtf8(b);
                ok = true;
            } else if (b) {
                SysFreeString(b);
            }
            lp->Release();
        }
    }
    el->Release();
    if (!ok) lastError_ = "getValue: no Value/Legacy pattern";
    return ok;
}

bool UiaModel::toggle(int elementId, bool* outState) {
    EnsureThreadCom();
    if (outState) *outState = false;
    if (!impl_ || !impl_->uia) return false;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    IUIAutomationElement* el = GrabElement(impl_->com, elementId);
    if (!el) {
        lock.unlock();
        lastError_ = "toggle: no element";
        return false;
    }
    lock.unlock();
    bool ok = false;
    IUIAutomationTogglePattern* tp = nullptr;
    if (GetPattern(el, UIA_TogglePatternId, IID_IUIAutomationTogglePattern, (void**)&tp) && tp) {
        ToggleState before = ToggleState_Indeterminate;
        tp->get_CurrentToggleState(&before);
        ok = SUCCEEDED(tp->Toggle());
        if (outState) {
            // The action is dispatched asynchronously by most providers (e.g. a
            // Win32 checkbox receives WM_LBUTTONDOWN later), so poll briefly for
            // the state to actually change instead of reporting a stale value.
            ToggleState st = before;
            const double deadline = NowMs() + 120.0;
            for (;;) {
                if (SUCCEEDED(tp->get_CurrentToggleState(&st)) && st != before) break;
                if (NowMs() > deadline) break;
                Sleep(2);
            }
            if (st == before) st = (before == ToggleState_On) ? ToggleState_Off : ToggleState_On;
            *outState = (st == ToggleState_On);
        }
        tp->Release();
    }
    el->Release();
    if (!ok) lastError_ = "toggle: TogglePattern unavailable";
    return ok;
}

bool UiaModel::select(int elementId) {
    EnsureThreadCom();
    if (!impl_ || !impl_->uia) return false;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    IUIAutomationElement* el = GrabElement(impl_->com, elementId);
    if (!el) {
        lock.unlock();
        lastError_ = "select: no element";
        return false;
    }
    lock.unlock();
    bool ok = false;
    IUIAutomationSelectionItemPattern* sp = nullptr;
    if (GetPattern(el, UIA_SelectionItemPatternId, IID_IUIAutomationSelectionItemPattern,
                   (void**)&sp) && sp) {
        ok = SUCCEEDED(sp->Select());
        sp->Release();
    }
    el->Release();
    if (!ok) lastError_ = "select: SelectionItemPattern unavailable";
    return ok;
}

bool UiaModel::expand(int elementId, bool expandIt) {
    EnsureThreadCom();
    if (!impl_ || !impl_->uia) return false;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    IUIAutomationElement* el = GrabElement(impl_->com, elementId);
    if (!el) {
        lock.unlock();
        lastError_ = "expand: no element";
        return false;
    }
    lock.unlock();
    bool ok = false;
    IUIAutomationExpandCollapsePattern* xp = nullptr;
    if (GetPattern(el, UIA_ExpandCollapsePatternId, IID_IUIAutomationExpandCollapsePattern,
                   (void**)&xp) && xp) {
        ok = expandIt ? SUCCEEDED(xp->Expand()) : SUCCEEDED(xp->Collapse());
        xp->Release();
    }
    el->Release();
    if (!ok) lastError_ = "expand: ExpandCollapsePattern unavailable";
    return ok;
}

bool UiaModel::setFocus(int elementId) {
    EnsureThreadCom();
    if (!impl_ || !impl_->uia) return false;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    IUIAutomationElement* el = GrabElement(impl_->com, elementId);
    if (!el) {
        lock.unlock();
        lastError_ = "setFocus: no element";
        return false;
    }
    lock.unlock();
    bool ok = SUCCEEDED(el->SetFocus());
    el->Release();
    if (!ok) lastError_ = "setFocus: SetFocus failed";
    return ok;
}

bool UiaModel::scroll(int elementId, int horizontalTicks, int verticalTicks) {
    EnsureThreadCom();
    if (!impl_ || !impl_->uia) return false;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    IUIAutomationElement* el = GrabElement(impl_->com, elementId);
    if (!el) {
        lock.unlock();
        lastError_ = "scroll: no element";
        return false;
    }
    lock.unlock();
    auto amount = [](int ticks) -> ScrollAmount {
        if (ticks == 0) return ScrollAmount_NoAmount;
        if (ticks > 0) return ticks >= 3 ? ScrollAmount_LargeIncrement : ScrollAmount_SmallIncrement;
        return ticks <= -3 ? ScrollAmount_LargeDecrement : ScrollAmount_SmallDecrement;
    };
    bool ok = false;
    IUIAutomationScrollPattern* sp = nullptr;
    if (GetPattern(el, UIA_ScrollPatternId, IID_IUIAutomationScrollPattern, (void**)&sp) && sp) {
        ok = SUCCEEDED(sp->Scroll(amount(horizontalTicks), amount(verticalTicks)));
        sp->Release();
    }
    el->Release();
    if (!ok) lastError_ = "scroll: ScrollPattern unavailable";
    return ok;
}

bool UiaModel::getText(int elementId, std::string& out) const {
    EnsureThreadCom();
    out.clear();
    if (!impl_ || !impl_->uia) return false;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    IUIAutomationElement* el = GrabElement(impl_->com, elementId);
    if (!el) {
        lock.unlock();
        lastError_ = "getText: no element";
        return false;
    }
    lock.unlock();
    bool ok = false;
    IUIAutomationTextPattern* tp = nullptr;
    if (GetPattern(el, UIA_TextPatternId, IID_IUIAutomationTextPattern, (void**)&tp) && tp) {
        IUIAutomationTextRange* range = nullptr;
        if (SUCCEEDED(tp->get_DocumentRange(&range)) && range) {
            BSTR b = nullptr;
            // -1 would be the whole document; cap the payload for the model.
            if (SUCCEEDED(range->GetText(65536, &b)) && b) {
                out = LargestUtf8Limit(BstrToUtf8(b), 48000);
                ok = true;
            } else if (b) {
                SysFreeString(b);
            }
            range->Release();
        }
        tp->Release();
    }
    if (!ok) {
        // Value / Legacy fallback (e.g. a Win32 EDIT has no TextPattern).
        IUIAutomationValuePattern* vp = nullptr;
        if (GetPattern(el, UIA_ValuePatternId, IID_IUIAutomationValuePattern, (void**)&vp) && vp) {
            BSTR b = nullptr;
            if (SUCCEEDED(vp->get_CurrentValue(&b)) && b) {
                out = BstrToUtf8(b);
                ok = true;
            } else if (b) {
                SysFreeString(b);
            }
            vp->Release();
        }
    }
    el->Release();
    if (!ok) lastError_ = "getText: no Text/Value pattern";
    return ok;
}

bool UiaModel::activateWindow(int elementId) {
    EnsureThreadCom();
    if (!impl_ || !impl_->uia) return false;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    IUIAutomationElement* el = GrabElement(impl_->com, elementId);
    if (!el) {
        lock.unlock();
        lastError_ = "activateWindow: no element";
        return false;
    }
    HWND hwnd = NativeWindowOf(impl_->uia, el);
    el->Release();
    lock.unlock();
    if (!hwnd) {
        lastError_ = "activateWindow: element has no native window";
        return false;
    }
    // An element inside a dialog reports the dialog's window, but a control with its
    // own HWND (classic Win32 button) reports itself: activating that child would
    // make every later foreground query name the button.
    hwnd = RootOf(hwnd);
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    if (!IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_SHOW);
    if (GetForegroundWindow() == hwnd) return true;
    bool ok = SUCCEEDED(SetForegroundWindow(hwnd)) != FALSE;
    if (!ok) {
        // Fall back to BringWindowToTop (still does not synthesize input for the
        // target's content).
        BringWindowToTop(hwnd);
        ok = GetForegroundWindow() == hwnd;
    }
    if (!ok) lastError_ = "activateWindow: SetForegroundWindow refused";
    return ok;
}

bool UiaModel::closeWindow(int elementId) {
    EnsureThreadCom();
    if (!impl_ || !impl_->uia) return false;
    std::unique_lock<std::mutex> lock(impl_->mutex);
    IUIAutomationElement* el = GrabElement(impl_->com, elementId);
    if (!el) {
        lock.unlock();
        lastError_ = "closeWindow: no element";
        return false;
    }
    bool ok = false;
    IUIAutomationWindowPattern* wp = nullptr;
    if (GetPattern(el, UIA_WindowPatternId, IID_IUIAutomationWindowPattern, (void**)&wp) && wp) {
        ok = SUCCEEDED(wp->Close());
        wp->Release();
    }
    if (!ok) {
        HWND hwnd = NativeWindowOf(impl_->uia, el);
        if (hwnd) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
            ok = true;
        }
    }
    el->Release();
    lock.unlock();
    if (!ok) lastError_ = "closeWindow: WindowPattern/native HWND unavailable";
    return ok;
}

// ---------------------------------------------------------------------------
// Change events
// ---------------------------------------------------------------------------
bool UiaModel::subscribeChanges() {
    EnsureThreadCom();
    if (!ready_ && !initialize()) return false;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->uia) return false;
    if (impl_->subscribed) return true;

    IUIAutomationElement* root = nullptr;
    if (FAILED(impl_->uia->GetRootElement(&root)) || !root) {
        lastError_ = "subscribeChanges: GetRootElement failed";
        return false;
    }

    bool any = false;
    // Property changes: Name / Value / ToggleState / enabled / focus / offscreen.
    {
        auto* sink = new PropSink(impl_.get());
        static const int props[] = {
            (int)UIA_NamePropertyId,          (int)UIA_ValueValuePropertyId,
            (int)UIA_ToggleToggleStatePropertyId, (int)UIA_IsEnabledPropertyId,
            (int)UIA_HasKeyboardFocusPropertyId,  (int)UIA_IsOffscreenPropertyId,
        };
        SAFEARRAY* sa = SafeArrayCreateVector(VT_I4, 0, (ULONG)(sizeof(props) / sizeof(props[0])));
        if (sa) {
            int* data = nullptr;
            if (SUCCEEDED(SafeArrayAccessData(sa, (void**)&data))) {
                for (size_t i = 0; i < sizeof(props) / sizeof(props[0]); i++)
                    data[i] = props[i];
                SafeArrayUnaccessData(sa);
            }
            HRESULT hr = impl_->uia->AddPropertyChangedEventHandler(root, TreeScope_Subtree, nullptr,
                                                                    sink, sa);
            SafeArrayDestroy(sa);
            if (SUCCEEDED(hr)) {
                impl_->propSink = static_cast<IUIAutomationPropertyChangedEventHandler*>(sink);
                any = true;
            } else {
                sink->Release();
            }
        } else {
            sink->Release();
        }
    }
    // Structure changes (elements added/removed/reordered).
    {
        auto* sink = new StructSink(impl_.get());
        HRESULT hr = impl_->uia->AddStructureChangedEventHandler(root, TreeScope_Subtree, nullptr,
                                                                 sink);
        if (SUCCEEDED(hr)) {
            impl_->structSink = static_cast<IUIAutomationStructureChangedEventHandler*>(sink);
            any = true;
        } else {
            sink->Release();
        }
    }
    // Automation events: only Invoke (cheap and useful for "did the action land").
    {
        auto* sink = new AutoSink(impl_.get());
        HRESULT hr = impl_->uia->AddAutomationEventHandler(UIA_Invoke_InvokedEventId, root,
                                                           TreeScope_Subtree, nullptr, sink);
        if (SUCCEEDED(hr)) {
            impl_->autoSink = static_cast<IUIAutomationEventHandler*>(sink);
            any = true;
        } else {
            sink->Release();
        }
    }
    root->Release();
    impl_->subscribed = any;
    if (!any) lastError_ = "subscribeChanges: all handler registrations failed";
    return any;
}

void UiaModel::unsubscribeChanges() {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->uia && impl_->subscribed) impl_->uia->RemoveAllEventHandlers();
    // UIA holds its own references; our local ones can go away.
    impl_->propSink = nullptr;
    impl_->structSink = nullptr;
    impl_->autoSink = nullptr;
    impl_->subscribed = false;
}

std::vector<UiaModel::ChangeEvent> UiaModel::pollChanges() {
    EnsureThreadCom();
    std::vector<ChangeEvent> out;
    if (!impl_) return out;
    std::deque<Impl::RawEvent> drained;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        drained.swap(impl_->queue);
        for (auto& raw : drained) {
            ChangeEvent ev;
            ev.eventId = (uint32_t)raw.detail;
            ev.timestampMs = raw.timestampMs;
            if (raw.kind == 0) ev.propertyName = UiaPropertyName((PROPERTYID)raw.detail);
            // Map the sender back to a snapshot id. CompareElements works across
            // provider re-instantiation, unlike raw pointer equality.
            if (raw.sender) {
                WINBOOL same = FALSE;
                for (size_t i = 0; i < impl_->com.size(); i++) {
                    if (!impl_->com[i]) continue;
                    HRESULT hr = impl_->uia->CompareElements(raw.sender, impl_->com[i], &same);
                    if (SUCCEEDED(hr) && same) {
                        ev.elementId = (int)i;
                        break;
                    }
                }
                raw.sender->Release();
            }
            out.push_back(std::move(ev));
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// Foreground helpers (Win32 only - cheap, no tree walk)
// ---------------------------------------------------------------------------
std::string UiaModel::foregroundWindowTitle() const {
    HWND hwnd = ForegroundRoot();
    if (!hwnd) return std::string();
    wchar_t title[1024] = {0};
    int n = GetWindowTextW(hwnd, title, 1023);
    if (n <= 0) return std::string();
    return WideToUtf8(title);
}

std::string UiaModel::foregroundProcessName() const {
    HWND hwnd = ForegroundRoot();
    if (!hwnd) return std::string();
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (!pid) return std::string();
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return std::string();
    wchar_t path[MAX_PATH * 2] = {0};
    DWORD size = (DWORD)(sizeof(path) / sizeof(path[0]));
    std::string result;
    if (QueryFullProcessImageNameW(proc, 0, path, &size) && size > 0) {
        std::wstring w(path, size);
        size_t slash = w.find_last_of(L"\\/");
        if (slash != std::wstring::npos) w = w.substr(slash + 1);
        result = WideToUtf8(w.c_str());
    }
    CloseHandle(proc);
    return result;
}

RectI UiaModel::foregroundWindowBounds() const {
    HWND hwnd = ForegroundRoot();
    if (!hwnd) return RectI();
    RECT r = {0, 0, 0, 0};
    // DWMWA_EXTENDED_FRAME_BOUNDS = 9: excludes the invisible resize border.
    HRESULT hr = DwmGetWindowAttribute(hwnd, 9, &r, sizeof(r));
    if (FAILED(hr)) GetWindowRect(hwnd, &r);
    return RectI((int)r.left, (int)r.top, (int)(r.right - r.left), (int)(r.bottom - r.top));
}

}  // namespace pc
