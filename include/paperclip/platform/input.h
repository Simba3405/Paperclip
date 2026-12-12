// paperclip/include/paperclip/platform/input.h
// Human-like input injection (SendInput based) + safe guards.
#pragma once

#include <string>

#include "paperclip/vision/image.h"  // PointI

namespace pc {
namespace platform {

enum class MouseButton { Left = 0, Right = 1, Middle = 2 };

struct InputGuard {
    // When true every injection is only logged, never sent (dry run / tests).
    static void setDryRun(bool dryRun);
    static bool dryRun();
    // Emergency stop: when set, injections are refused.
    static void setEmergencyStop(bool stop);
    static bool emergencyStop();
};

// --- mouse ---
void mouseMoveAbs(int screenX, int screenY);
void mouseMoveRelative(int dx, int dy);
void mouseDown(MouseButton button);
void mouseUp(MouseButton button);
void mouseClick(MouseButton button, int count = 1);
void mouseDoubleClick(MouseButton button);
void mouseScroll(int verticalClicks);     // positive = up
void mouseScrollHorizontal(int clicks);
// Human-like: move with a short easing path then click (more reliable in games).
void mouseClickSmooth(int screenX, int screenY, MouseButton button = MouseButton::Left,
                      int count = 1, int moveMs = 60);
PointI getCursorPos();                    // desktop physical pixels
RectI getCursorRect();                    // small rect around the cursor for highlighting

// --- keyboard ---
bool keyPressCombo(const std::string& combo, void* expectedForeground = nullptr);
void keyDownVirtual(int vkCode);
void keyUpVirtual(int vkCode);
bool typeUnicode(const std::string& utf8, int perCharDelayMs = 8, void* expectedForeground = nullptr);
void typeAsciiFast(const std::string& ascii);

// --- text/clipboard ---
bool setClipboardText(const std::string& utf8);
std::string getClipboardText();

// --- state ---
bool isKeyDown(int vkCode);
int vkFromName(const std::string& name);               // -1 when unknown
const char* vkName(int vkCode);

}  // namespace platform
}  // namespace pc
