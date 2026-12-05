// paperclip/src/platform/win/window_pointer.cpp
#include "paperclip/platform/window_pointer.h"

#include <windows.h>
#include <dwmapi.h>

#include <system_error>
#include <thread>

namespace pc::platform {
namespace {

constexpr UINT kDispatchTimeoutMs = 200;
constexpr int kMaxChildDepth = 32;
constexpr int kMaxSiblings = 1024;

struct ScopedHandle {
    HANDLE value;
    ~ScopedHandle() { if (value) CloseHandle(value); }
};

struct InputDesktop {
    HDESK value = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    ~InputDesktop() { if (value) CloseDesktop(value); }
};

struct PhysicalPixels {
    DPI_AWARENESS_CONTEXT previous =
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    ~PhysicalPixels() { if (previous) SetThreadDpiAwarenessContext(previous); }
};

bool objectNameIs(HANDLE object, const wchar_t* expected) {
    wchar_t name[64]{};
    return object && GetUserObjectInformationW(object, UOI_NAME, name, sizeof(name), nullptr) &&
           CompareStringOrdinal(name, -1, expected, -1, TRUE) == CSTR_EQUAL;
}

bool onNormalInputDesktop(DWORD targetThread) {
    if (!objectNameIs(GetProcessWindowStation(), L"WinSta0") ||
        !objectNameIs(GetThreadDesktop(GetCurrentThreadId()), L"Default") ||
        !objectNameIs(GetThreadDesktop(targetThread), L"Default")) return false;
    InputDesktop desktop;
    return objectNameIs(desktop.value, L"Default");
}

bool queryIntegrity(HANDLE process, DWORD& level) {
    ScopedHandle token{nullptr};
    if (!OpenProcessToken(process, TOKEN_QUERY, &token.value)) return false;
    alignas(TOKEN_MANDATORY_LABEL) unsigned char storage[256]{};
    DWORD size = 0;
    if (!GetTokenInformation(token.value, TokenIntegrityLevel, storage, sizeof(storage), &size))
        return false;
    PSID sid = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(storage)->Label.Sid;
    if (!IsValidSid(sid)) return false;
    const BYTE count = *GetSidSubAuthorityCount(sid);
    if (!count) return false;
    level = *GetSidSubAuthority(sid, count - 1);
    return true;
}

bool isOrdinaryProcess(HANDLE process) {
    PROCESS_PROTECTION_LEVEL_INFORMATION protection{};
    if (!GetProcessInformation(process, ProcessProtectionLevelInfo, &protection,
                               sizeof(protection)) || protection.ProtectionLevel != PROTECTION_LEVEL_NONE)
        return false;
    DWORD targetIntegrity = 0, callerIntegrity = 0;
    return queryIntegrity(process, targetIntegrity) &&
           queryIntegrity(GetCurrentProcess(), callerIntegrity) &&
           targetIntegrity >= SECURITY_MANDATORY_LOW_RID &&
           targetIntegrity <= SECURITY_MANDATORY_MEDIUM_PLUS_RID &&
           targetIntegrity <= callerIntegrity;
}

bool isOrdinaryRoot(HWND root) {
    if (!IsWindowVisible(root) || !IsWindowEnabled(root) || IsIconic(root) ||
        root == GetDesktopWindow() || root == GetShellWindow() ||
        (GetWindowLongPtrW(root, GWL_EXSTYLE) & (WS_EX_LAYERED | WS_EX_TRANSPARENT))) return false;
    DWORD cloaked = 0;
    if (FAILED(DwmGetWindowAttribute(root, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) || cloaked)
        return false;
    // Layered roots are already refused; GetWindowDisplayAffinity is not
    // guaranteed to succeed for an ordinary (nonlayered) root.
    DWORD affinity = 0;
    return !GetWindowDisplayAffinity(root, &affinity) || affinity == WDA_NONE;
}

bool isPushButton(HWND hwnd) {
    wchar_t name[16]{};
    if (!GetClassNameW(hwnd, name, sizeof(name) / sizeof(*name)) ||
        lstrcmpiW(name, L"Button") != 0 ||
        !RealGetWindowClassW(hwnd, name, sizeof(name) / sizeof(*name)) ||
        lstrcmpiW(name, L"Button") != 0) return false;
    const auto style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const auto type = style & BS_TYPEMASK;
    return (style & WS_CHILD) && (type == BS_PUSHBUTTON || type == BS_DEFPUSHBUTTON);
}

bool isLiveWindow(HWND hwnd, DWORD tid, DWORD expectedPid) {
    DWORD pid = 0;
    return hwnd && GetWindowThreadProcessId(hwnd, &pid) == tid && pid == expectedPid;
}

bool pointInClient(HWND hwnd, PointI screen, POINT& client) {
    client = {screen.x, screen.y};
    SetLastError(ERROR_SUCCESS);
    if (!MapWindowPoints(HWND_DESKTOP, hwnd, &client, 1) && GetLastError() != ERROR_SUCCESS)
        return false;
    RECT bounds{};
    return GetClientRect(hwnd, &bounds) && PtInRect(&bounds, client);
}

bool hitsExactChild(HWND root, HWND control, DWORD tid, DWORD pid, PointI screen) {
    if (!MonitorFromPoint({screen.x, screen.y}, MONITOR_DEFAULTTONULL)) return false;
    HWND hit = root;
    for (int i = 0; i < kMaxChildDepth; ++i) {
        if (!isLiveWindow(hit, tid, pid) || !IsWindowVisible(hit) || !IsWindowEnabled(hit) ||
            (GetWindowLongPtrW(hit, GWL_EXSTYLE) & (WS_EX_LAYERED | WS_EX_TRANSPARENT))) return false;
        POINT client{};
        if (!pointInClient(hit, screen, client)) return false;
        // Do not skip disabled or transparent siblings: they block this hit.
        HWND next = ChildWindowFromPointEx(hit, client, CWP_SKIPINVISIBLE);
        if (next == hit) return hit == control;
        if (!next || GetAncestor(next, GA_PARENT) != hit) return false;
        hit = next;
    }
    return false;
}

bool hasUniqueCommandId(HWND parent, HWND control, int id) {
    if (id <= 0 || id >= 0xffff || GetDlgItem(parent, id) != control) return false;
    HWND sibling = GetWindow(parent, GW_CHILD);
    for (int i = 0; sibling && i < kMaxSiblings; ++i) {
        if (GetAncestor(sibling, GA_PARENT) != parent ||
            (sibling != control && GetDlgCtrlID(sibling) == id)) return false;
        sibling = GetWindow(sibling, GW_HWNDNEXT);
    }
    return !sibling;
}

WindowPointerResult windowPointerAction(const WindowPointerTarget& target, PointI point, bool click) {
    using Status = WindowPointerStatus;
    const HWND root = static_cast<HWND>(target.rootHwnd);
    const HWND control = static_cast<HWND>(target.controlHwnd);
    if (!root || !control || control == root || !target.processId) return {Status::InvalidTarget};

    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(root, &pid);
    if (!tid || pid != target.processId || !isLiveWindow(control, tid, pid) ||
        GetAncestor(root, GA_ROOT) != root || GetAncestor(control, GA_ROOT) != root)
        return {Status::InvalidTarget};
    const HWND parent = GetAncestor(control, GA_PARENT);
    if (!isLiveWindow(parent, tid, pid) || GetAncestor(parent, GA_ROOT) != root)
        return {Status::InvalidTarget};
    if (!onNormalInputDesktop(tid)) return {Status::DesktopUnavailable};
    PhysicalPixels pixels;
    if (!pixels.previous) return {Status::DesktopUnavailable};

    // Keep the process object alive across validation/dispatch and don't try
    // alternate access paths if inspection is denied.
    ScopedHandle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
    const int id = GetDlgCtrlID(control);
    if (!process.value || !isOrdinaryProcess(process.value) || !isOrdinaryRoot(root) ||
        !isPushButton(control) || !IsWindowVisible(control) || !IsWindowEnabled(control) ||
        !hasUniqueCommandId(parent, control, id)) return {Status::IneligibleTarget};
    if (!hitsExactChild(root, control, tid, pid, point)) return {Status::PointMismatch};

    // HWND lookups are snapshots, not a transactional lock. Revalidate the
    // selected handles/parent and active desktop immediately before dispatch.
    if (click && !onNormalInputDesktop(tid)) return {Status::DesktopUnavailable};
    if (click && (!isLiveWindow(root, tid, pid) || !isLiveWindow(parent, tid, pid) ||
                  !isLiveWindow(control, tid, pid) || GetAncestor(root, GA_ROOT) != root ||
                  GetAncestor(parent, GA_ROOT) != root || GetAncestor(control, GA_PARENT) != parent ||
                  GetDlgCtrlID(control) != id || GetDlgItem(parent, id) != control))
        return {Status::InvalidTarget};
    if (click) {
        // BM_CLICK synthesizes mouse down/up inside the button and can focus
        // or capture. Deliver just the native notification to its own parent.
        if (!SendMessageTimeoutW(parent, WM_COMMAND, MAKEWPARAM(id, BN_CLICKED),
                                 reinterpret_cast<LPARAM>(control),
                                 SMTO_BLOCK | SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT,
                                 kDispatchTimeoutMs, nullptr))
            return {Status::DispatchUnconfirmed};
    }
    return {Status::Accepted, point};
}

}  // namespace

bool windowPointerRootEligible(void* rootHwnd, uint32_t processId) {
    const HWND root = static_cast<HWND>(rootHwnd);
    if (!root || !processId) return false;
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(root, &pid);
    if (!tid || pid != processId || GetAncestor(root, GA_ROOT) != root ||
        !onNormalInputDesktop(tid)) return false;
    ScopedHandle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
    return process.value && isOrdinaryProcess(process.value) && isOrdinaryRoot(root) &&
           isLiveWindow(root, tid, pid);
}

WindowPointerResult windowPointerMove(const WindowPointerTarget& target, PointI screenPoint) {
    return windowPointerAction(target, screenPoint, false);
}

WindowPointerResult windowPointerClick(const WindowPointerTarget& target, PointI screenPoint) {
    const DWORD caller = GetCurrentThreadId();
    if (!onNormalInputDesktop(caller)) return {WindowPointerStatus::DesktopUnavailable};
    if (target.rootHwnd && GetWindowThreadProcessId(static_cast<HWND>(target.rootHwnd), nullptr) == caller)
        return {WindowPointerStatus::IneligibleTarget};

    // A fresh thread has a private input queue so SendMessageTimeout cannot
    // dispatch inline. Do not drop a caller impersonation token by doing so.
    ScopedHandle token{nullptr};
    if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token.value) ||
        GetLastError() != ERROR_NO_TOKEN) return {WindowPointerStatus::IneligibleTarget};
    WindowPointerResult result{WindowPointerStatus::DispatchUnconfirmed};
    try {
        std::thread dispatch([&] { result = windowPointerAction(target, screenPoint, true); });
        dispatch.join();
    } catch (const std::system_error&) {
        return {WindowPointerStatus::DispatchUnconfirmed};
    }
    return result;
}

}  // namespace pc::platform
