// paperclip/include/paperclip/platform/window_pointer.h
#pragma once

#include <cstdint>

#include "paperclip/vision/image.h"  // PointI

namespace pc::platform {

struct WindowPointerTarget {
    void* rootHwnd = nullptr;
    uint32_t processId = 0;
    void* controlHwnd = nullptr;  // exact, live, caller-selected native child
};

enum class WindowPointerStatus {
    Accepted,
    InvalidTarget,
    DesktopUnavailable,
    IneligibleTarget,
    PointMismatch,
    DispatchUnconfirmed,
};

struct WindowPointerResult {
    WindowPointerStatus status = WindowPointerStatus::InvalidTarget;
    PointI screenPoint{};  // physical desktop pixels; defined only when accepted()
    bool accepted() const { return status == WindowPointerStatus::Accepted; }
};

// Read-only eligibility check for a caller-pinned root on the ordinary input desktop.
bool windowPointerRootEligible(void* rootHwnd, uint32_t processId);

// The caller must authorize the selected root/PID and exact child for this
// action, verify any UIA identity live, and apply its input guards. This is
// target-local hit testing: unrelated windows above the selected root do not
// change the hit. A successful move resolves a marker position only; it emits
// no hover messages and does not move the Windows cursor.
WindowPointerResult windowPointerMove(const WindowPointerTarget& target, PointI screenPoint);

// Only ordinary, enabled Win32 momentary push buttons are supported. Click
// delivers their native BN_CLICKED notification, not a mouse event. Acceptance
// means the verified parent returned from dispatch, not that the app honored
// it. DispatchUnconfirmed may mean the handler ran: do not retry or fall back.
// Call from outside the target's UI thread. The primitive never activates a
// window or changes cursor/focus itself; the receiving application remains
// free to react to its own button action.
WindowPointerResult windowPointerClick(const WindowPointerTarget& target, PointI screenPoint);

}  // namespace pc::platform
