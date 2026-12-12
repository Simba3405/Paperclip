// paperclip/src/platform/win/input.cpp
// SendInput based mouse/keyboard/text injection with dry-run + emergency-stop
// guards. Absolute coordinates are mapped over the *virtual desktop* so they are
// correct on multi-monitor setups with negative origins and on high DPI screens
// (after enableDpiAwareness()).

#include "paperclip/platform/input.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "paperclip/core/log.h"
#include "paperclip/core/util.h"

namespace pc {
namespace platform {
namespace {

std::atomic<bool> g_dryRun{false};
std::atomic<bool> g_emergencyStop{false};

// ------------------------------------------------------------------ guards
// Returns true when a real injection should happen. Logging happens here so
// every public entry point gets identical dry-run / emergency behaviour.
bool injectAllowed(const char* what) {
    if (g_emergencyStop.load(std::memory_order_relaxed)) {
        PC_LOGW("input", "injection refused (emergency stop): %s", what);
        return false;
    }
    if (g_dryRun.load(std::memory_order_relaxed)) {
        PC_LOGI("input", "[dry-run] %s", what);
        return false;
    }
    return true;
}

bool inject(const std::vector<INPUT>& inputs, const char* what) {
    if (inputs.empty()) return false;
    UINT sent = SendInput((UINT)inputs.size(), const_cast<INPUT*>(inputs.data()), sizeof(INPUT));
    if (sent != inputs.size()) {
        PC_LOGW("input", "SendInput(%s) partial: %u/%u err=%lu", what, (unsigned)sent,
                (unsigned)inputs.size(), (unsigned long)GetLastError());
    }
    return sent == inputs.size();
}

bool foregroundStillFocused(void* expected, HWND* focus = nullptr) {
    if (!expected) return true;
    HWND hwnd = static_cast<HWND>(expected);
    const DWORD thread = GetWindowThreadProcessId(hwnd, nullptr);
    GUITHREADINFO info{};
    info.cbSize = sizeof(info);
    if (!thread || !GetGUIThreadInfo(thread, &info) || !info.hwndFocus ||
        GetAncestor(info.hwndFocus, GA_ROOT) != hwnd || GetForegroundWindow() != hwnd)
        return false;
    if (focus) {
        if (*focus && *focus != info.hwndFocus) return false;
        *focus = info.hwndFocus;
    }
    return true;
}

INPUT mouseInput(DWORD flags, LONG dx = 0, LONG dy = 0, DWORD data = 0) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = dx;
    in.mi.dy = dy;
    in.mi.mouseData = data;
    in.mi.dwFlags = flags;
    return in;
}

bool isExtendedVk(int vk) {
    switch (vk) {
        case VK_LEFT:
        case VK_RIGHT:
        case VK_UP:
        case VK_DOWN:
        case VK_HOME:
        case VK_END:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_INSERT:
        case VK_DELETE:
        case VK_DIVIDE:
        case VK_NUMLOCK:
        case VK_RCONTROL:
        case VK_RMENU:
        case VK_LWIN:
        case VK_RWIN:
        case VK_APPS:
        case VK_SNAPSHOT:
            return true;
        default:
            return false;
    }
}

INPUT keyInput(WORD vk, bool up) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
    if (isExtendedVk(vk)) in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    return in;
}

INPUT unicodeInput(WORD scanCode, bool up) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = 0;
    in.ki.wScan = scanCode;
    in.ki.dwFlags = KEYEVENTF_UNICODE | (up ? KEYEVENTF_KEYUP : 0);
    return in;
}

// Absolute move over the virtual desktop (SM_XVIRTUALSCREEN .. +width). This is
// the *only* correct mapping: (0,0) is not necessarily the top-left pixel when a
// secondary monitor sits left/above the primary one.
void injectAbsoluteMove(int screenX, int screenY) {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    // A stale element box (cached UIA, monitor unplugged, window moved) can point outside the
    // virtual desktop. The normalisation below would silently squash it onto an edge pixel, which
    // looks exactly like "the agent clicked the wrong thing"; clamp deliberately and say so.
    if (vw > 0 && vh > 0 &&
        (screenX < vx || screenX > vx + vw - 1 || screenY < vy || screenY > vy + vh - 1)) {
        const int cx = screenX < vx ? vx : (screenX > vx + vw - 1 ? vx + vw - 1 : screenX);
        const int cy = screenY < vy ? vy : (screenY > vy + vh - 1 ? vy + vh - 1 : screenY);
        PC_LOGW("input", "pointer target (%d,%d) outside virtual desktop (%d,%d %dx%d) -> clamped to (%d,%d)",
                screenX, screenY, vx, vy, vw, vh, cx, cy);
        screenX = cx;
        screenY = cy;
    }
    const double spanX = vw > 1 ? (double)(vw - 1) : 1.0;
    const double spanY = vh > 1 ? (double)(vh - 1) : 1.0;
    long nx = (long)llround(((double)(screenX - vx) / spanX) * 65535.0);
    long ny = (long)llround(((double)(screenY - vy) / spanY) * 65535.0);
    if (nx < 0) nx = 0;
    if (nx > 65535) nx = 65535;
    if (ny < 0) ny = 0;
    if (ny > 65535) ny = 65535;
    std::vector<INPUT> in;
    in.push_back(mouseInput(
        MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK, (LONG)nx, (LONG)ny));
    inject(in, "mouseMoveAbs");
}

DWORD buttonDownFlag(MouseButton b) {
    switch (b) {
        case MouseButton::Right:
            return MOUSEEVENTF_RIGHTDOWN;
        case MouseButton::Middle:
            return MOUSEEVENTF_MIDDLEDOWN;
        case MouseButton::Left:
        default:
            return MOUSEEVENTF_LEFTDOWN;
    }
}

DWORD buttonUpFlag(MouseButton b) {
    switch (b) {
        case MouseButton::Right:
            return MOUSEEVENTF_RIGHTUP;
        case MouseButton::Middle:
            return MOUSEEVENTF_MIDDLEUP;
        case MouseButton::Left:
        default:
            return MOUSEEVENTF_LEFTUP;
    }
}

void injectButton(MouseButton button, bool down) {
    std::vector<INPUT> in;
    in.push_back(mouseInput(down ? buttonDownFlag(button) : buttonUpFlag(button)));
    inject(in, down ? "mouseDown" : "mouseUp");
}

// --- UTF-8 -> codepoints (lenient: invalid bytes become U+FFFD) ---
std::vector<uint32_t> utf8ToCodepoints(const std::string& s) {
    std::vector<uint32_t> out;
    out.reserve(s.size());
    size_t i = 0, n = s.size();
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            out.push_back(c);
            i++;
            continue;
        }
        int extra = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) {
            extra = 1;
            cp = c & 0x1Fu;
        } else if ((c & 0xF0) == 0xE0) {
            extra = 2;
            cp = c & 0x0Fu;
        } else if ((c & 0xF8) == 0xF0) {
            extra = 3;
            cp = c & 0x07u;
        } else {
            out.push_back(0xFFFD);
            i++;
            continue;
        }
        if (i + (size_t)extra >= n) {
            out.push_back(0xFFFD);
            break;
        }
        bool valid = true;
        for (int k = 1; k <= extra; k++) {
            unsigned char cc = (unsigned char)s[i + (size_t)k];
            if ((cc & 0xC0) != 0x80) {
                valid = false;
                break;
            }
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        if (!valid || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            out.push_back(0xFFFD);
            i++;   // resync on the next byte
            continue;
        }
        out.push_back(cp);
        i += (size_t)extra + 1;
    }
    return out;
}

// Clipboard helpers -------------------------------------------------------
bool openClipboardRetry() {
    for (int attempt = 0; attempt < 3; attempt++) {
        if (OpenClipboard(nullptr)) return true;
        Sleep(10 + attempt * 15);   // 10 / 25 / 40 ms
    }
    PC_LOGW("input", "OpenClipboard failed after 3 attempts err=%lu",
            (unsigned long)GetLastError());
    return false;
}

std::string ansiToUtf8(const char* bytes) {
    if (!bytes) return std::string();
    int n = MultiByteToWideChar(CP_ACP, 0, bytes, -1, nullptr, 0);
    if (n <= 0) return std::string();
    std::wstring wide((size_t)n, L'\0');
    MultiByteToWideChar(CP_ACP, 0, bytes, -1, &wide[0], n);
    if (!wide.empty() && wide.back() == L'\0') wide.pop_back();
    return wideToUtf8(wide);
}

// Key tables --------------------------------------------------------------
struct KeyNameEntry {
    int vk;
    const char* name;
};

const KeyNameEntry kKeyNames[] = {
    {VK_RETURN, "enter"},     {VK_RETURN, "return"},    {VK_ESCAPE, "esc"},
    {VK_ESCAPE, "escape"},    {VK_TAB, "tab"},          {VK_SPACE, "space"},
    {VK_BACK, "backspace"},   {VK_BACK, "back"},        {VK_DELETE, "delete"},
    {VK_DELETE, "del"},       {VK_INSERT, "insert"},    {VK_INSERT, "ins"},
    {VK_HOME, "home"},        {VK_END, "end"},          {VK_PRIOR, "pageup"},
    {VK_PRIOR, "pgup"},       {VK_NEXT, "pagedown"},    {VK_NEXT, "pgdn"},
    {VK_UP, "up"},            {VK_UP, "arrowup"},       {VK_DOWN, "down"},
    {VK_DOWN, "arrowdown"},   {VK_LEFT, "left"},        {VK_LEFT, "arrowleft"},
    {VK_RIGHT, "right"},      {VK_RIGHT, "arrowright"}, {VK_SNAPSHOT, "printscreen"},
    {VK_SNAPSHOT, "prtsc"},   {VK_PAUSE, "pause"},      {VK_CAPITAL, "capslock"},
    {VK_NUMLOCK, "numlock"},  {VK_SCROLL, "scrolllock"}, {VK_APPS, "apps"},
    {VK_LWIN, "win"},         {VK_LWIN, "super"},       {VK_LWIN, "lwin"},
    {VK_RWIN, "rwin"},        {VK_CONTROL, "ctrl"},     {VK_CONTROL, "control"},
    {VK_CONTROL, "ctl"},      {VK_SHIFT, "shift"},      {VK_MENU, "alt"},
    {VK_MENU, "menu"},        {VK_NUMPAD0, "numpad0"},  {VK_NUMPAD1, "numpad1"},
    {VK_NUMPAD2, "numpad2"},  {VK_NUMPAD3, "numpad3"},  {VK_NUMPAD4, "numpad4"},
    {VK_NUMPAD5, "numpad5"},  {VK_NUMPAD6, "numpad6"},  {VK_NUMPAD7, "numpad7"},
    {VK_NUMPAD8, "numpad8"},  {VK_NUMPAD9, "numpad9"},  {VK_MULTIPLY, "numpadmul"},
    {VK_ADD, "numpadadd"},    {VK_SUBTRACT, "numpadsub"}, {VK_DECIMAL, "numpaddot"},
    {VK_OEM_PLUS, "+"},       {VK_OEM_MINUS, "-"},      {VK_OEM_COMMA, ","},
    {VK_OEM_PERIOD, "."},     {VK_OEM_1, ";"},          {VK_OEM_2, "/"},
    {VK_OEM_3, "`"},          {VK_OEM_4, "["},          {VK_OEM_5, "\\"},
    {VK_OEM_6, "]"},          {VK_OEM_7, "'"},          {VK_OEM_102, "<"},
};

const char* const kFunctionNames[24] = {
    "f1",  "f2",  "f3",  "f4",  "f5",  "f6",  "f7",  "f8",
    "f9",  "f10", "f11", "f12", "f13", "f14", "f15", "f16",
    "f17", "f18", "f19", "f20", "f21", "f22", "f23", "f24",
};

const char* const kAlphaNames = "abcdefghijklmnopqrstuvwxyz";

bool isModifierVk(int vk) {
    switch (vk) {
        case VK_CONTROL:
        case VK_LCONTROL:
        case VK_RCONTROL:
        case VK_SHIFT:
        case VK_LSHIFT:
        case VK_RSHIFT:
        case VK_MENU:
        case VK_LMENU:
        case VK_RMENU:
        case VK_LWIN:
        case VK_RWIN:
            return true;
        default:
            return false;
    }
}

}  // namespace

// ===========================================================================
void InputGuard::setDryRun(bool dryRun) {
    g_dryRun.store(dryRun, std::memory_order_relaxed);
    PC_LOGI("input", "dry run %s", dryRun ? "ENABLED" : "disabled");
}

bool InputGuard::dryRun() { return g_dryRun.load(std::memory_order_relaxed); }

void InputGuard::setEmergencyStop(bool stop) {
    g_emergencyStop.store(stop, std::memory_order_relaxed);
    PC_LOGW("input", "emergency stop %s", stop ? "ENABLED" : "cleared");
}

bool InputGuard::emergencyStop() { return g_emergencyStop.load(std::memory_order_relaxed); }

// ------------------------------------------------------------------- mouse
void mouseMoveAbs(int screenX, int screenY) {
    char what[96];
    snprintf(what, sizeof(what), "mouseMoveAbs(%d,%d)", screenX, screenY);
    if (!injectAllowed(what)) return;
    injectAbsoluteMove(screenX, screenY);
}

void mouseMoveRelative(int dx, int dy) {
    char what[96];
    snprintf(what, sizeof(what), "mouseMoveRelative(%d,%d)", dx, dy);
    if (!injectAllowed(what)) return;
    std::vector<INPUT> in;
    in.push_back(mouseInput(MOUSEEVENTF_MOVE, (LONG)dx, (LONG)dy));
    inject(in, "mouseMoveRelative");
}

void mouseDown(MouseButton button) {
    char what[64];
    snprintf(what, sizeof(what), "mouseDown(btn=%d)", (int)button);
    if (!injectAllowed(what)) return;
    injectButton(button, true);
}

void mouseUp(MouseButton button) {
    char what[64];
    snprintf(what, sizeof(what), "mouseUp(btn=%d)", (int)button);
    if (!injectAllowed(what)) return;
    injectButton(button, false);
}

void mouseClick(MouseButton button, int count) {
    if (count < 1) count = 1;
    char what[96];
    snprintf(what, sizeof(what), "mouseClick(btn=%d,count=%d)", (int)button, count);
    if (!injectAllowed(what)) return;
    for (int i = 0; i < count; i++) {
        injectButton(button, true);
        Sleep(2);
        injectButton(button, false);
        if (i + 1 < count) Sleep(10);
    }
}

void mouseDoubleClick(MouseButton button) {
    char what[64];
    snprintf(what, sizeof(what), "mouseDoubleClick(btn=%d)", (int)button);
    if (!injectAllowed(what)) return;
    mouseClick(button, 2);
}

void mouseScroll(int verticalClicks) {
    char what[96];
    snprintf(what, sizeof(what), "mouseScroll(%d)", verticalClicks);
    if (!injectAllowed(what)) return;
    std::vector<INPUT> in;
    in.push_back(mouseInput(MOUSEEVENTF_WHEEL, 0, 0,
                            (DWORD)((LONG)verticalClicks * WHEEL_DELTA)));
    inject(in, "mouseScroll");
}

void mouseScrollHorizontal(int clicks) {
    char what[96];
    snprintf(what, sizeof(what), "mouseScrollHorizontal(%d)", clicks);
    if (!injectAllowed(what)) return;
    std::vector<INPUT> in;
    in.push_back(mouseInput(MOUSEEVENTF_HWHEEL, 0, 0, (DWORD)((LONG)clicks * WHEEL_DELTA)));
    inject(in, "mouseScrollHorizontal");
}

void mouseClickSmooth(int screenX, int screenY, MouseButton button, int count, int moveMs) {
    if (count < 1) count = 1;
    if (moveMs < 0) moveMs = 0;
    char what[160];
    snprintf(what, sizeof(what), "mouseClickSmooth(%d,%d,btn=%d,count=%d,moveMs=%d)", screenX,
             screenY, (int)button, count, moveMs);
    if (!injectAllowed(what)) return;

    PointI start = getCursorPos();
    // 8..12 intermediate points, 4..8 ms apart (smoothstep easing) so games and
    // anti-jitter UI frameworks register the move as human before the click.
    int points = moveMs > 0 ? (moveMs / 6) : 0;
    if (points < 8) points = 8;
    if (points > 12) points = 12;
    int interval = points > 1 ? moveMs / (points - 1) : moveMs;
    if (interval < 4) interval = 4;
    if (interval > 8) interval = 8;

    for (int i = 1; i <= points; i++) {
        const double t = (double)i / (double)points;
        const double e = t * t * (3.0 - 2.0 * t);   // smoothstep
        const int px = start.x + (int)llround((double)(screenX - start.x) * e);
        const int py = start.y + (int)llround((double)(screenY - start.y) * e);
        injectAbsoluteMove(px, py);
        if (i < points) Sleep(interval);
    }
    injectAbsoluteMove(screenX, screenY);
    Sleep(interval);

    for (int i = 0; i < count; i++) {
        injectButton(button, true);
        Sleep(6);
        injectButton(button, false);
        if (i + 1 < count) Sleep(28);
    }
}

PointI getCursorPos() {
    POINT p{};
    if (GetCursorPos(&p)) return PointI((int)p.x, (int)p.y);
    return PointI();
}

RectI getCursorRect() {
    PointI p = getCursorPos();
    int cw = GetSystemMetrics(SM_CXCURSOR);
    int ch = GetSystemMetrics(SM_CYCURSOR);
    if (cw <= 0) cw = 32;
    if (ch <= 0) ch = 32;
    return RectI(p.x - cw / 2, p.y - ch / 2, cw, ch);
}

// ---------------------------------------------------------------- keyboard
void keyDownVirtual(int vkCode) {
    char what[64];
    snprintf(what, sizeof(what), "keyDownVirtual(%d)", vkCode);
    if (!injectAllowed(what)) return;
    std::vector<INPUT> in;
    in.push_back(keyInput((WORD)vkCode, false));
    inject(in, "keyDownVirtual");
}

void keyUpVirtual(int vkCode) {
    char what[64];
    snprintf(what, sizeof(what), "keyUpVirtual(%d)", vkCode);
    if (!injectAllowed(what)) return;
    std::vector<INPUT> in;
    in.push_back(keyInput((WORD)vkCode, true));
    inject(in, "keyUpVirtual");
}

bool keyPressCombo(const std::string& combo, void* expectedForeground) {
    if (combo.empty()) return false;
    char what[256];
    snprintf(what, sizeof(what), "keyPressCombo(\"%s\")", combo.c_str());
    if (!injectAllowed(what)) return false;

    // "ctrl+shift+s", "enter", "f5". A trailing empty token means the key
    // itself is '+' (e.g. "ctrl++").
    std::vector<std::string> tokens;
    {
        std::string cur;
        for (char c : combo) {
            if (c == '+') {
                tokens.push_back(cur);
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
        tokens.push_back(cur);
    }
    std::vector<std::string> cleaned;
    for (auto& t : tokens) {
        std::string s = toLower(trim(t));
        cleaned.push_back(s);
    }
    if (cleaned.size() >= 2 && cleaned.back().empty()) cleaned.back() = "+";

    std::vector<int> modifiers;
    int keyVk = -1;
    for (size_t i = 0; i < cleaned.size(); i++) {
        const std::string& token = cleaned[i];
        if (token.empty()) continue;
        int vk = vkFromName(token);
        if (vk < 0) {
            PC_LOGW("input", "keyPressCombo: unknown key '%s' in \"%s\"", token.c_str(),
                    combo.c_str());
            return false;
        }
        const bool isLast = (i + 1 == cleaned.size());
        if (!isLast && isModifierVk(vk)) {
            modifiers.push_back(vk);
        } else {
            keyVk = vk;
        }
    }
    if (keyVk < 0) {
        // Combo was only modifiers: tap the last one.
        if (modifiers.empty()) return false;
        keyVk = modifiers.back();
        modifiers.pop_back();
    }

    if (expectedForeground) {
        std::vector<INPUT> batch;
        for (int vk : modifiers) batch.push_back(keyInput((WORD)vk, false));
        batch.push_back(keyInput((WORD)keyVk, false));
        batch.push_back(keyInput((WORD)keyVk, true));
        for (auto it = modifiers.rbegin(); it != modifiers.rend(); ++it)
            batch.push_back(keyInput((WORD)*it, true));
        return foregroundStillFocused(expectedForeground) && inject(batch, "scoped key");
    }
    bool ok = true;
    for (int vk : modifiers) {
        std::vector<INPUT> in;
        in.push_back(keyInput((WORD)vk, false));
        ok = inject(in, "keyPressCombo/mod") && ok;
        Sleep(6);
    }
    {
        std::vector<INPUT> in;
        in.push_back(keyInput((WORD)keyVk, false));
        ok = inject(in, "keyPressCombo/keydown") && ok;
    }
    Sleep(14);
    {
        std::vector<INPUT> in;
        in.push_back(keyInput((WORD)keyVk, true));
        ok = inject(in, "keyPressCombo/keyup") && ok;
    }
    Sleep(4);
    for (auto it = modifiers.rbegin(); it != modifiers.rend(); ++it) {
        std::vector<INPUT> in;
        in.push_back(keyInput((WORD)*it, true));
        ok = inject(in, "keyPressCombo/modup") && ok;
    }
    return ok;
}

bool typeUnicode(const std::string& utf8, int perCharDelayMs, void* expectedForeground) {
    if (utf8.empty()) return false;
    if (!injectAllowed("typeUnicode")) return false;
    HWND focus = nullptr;
    if (!foregroundStillFocused(expectedForeground, &focus)) return false;
    if (perCharDelayMs < 0) perCharDelayMs = 0;

    std::vector<uint32_t> cps = utf8ToCodepoints(utf8);
    for (size_t ci = 0; ci < cps.size(); ci++) {
        const uint32_t cp = cps[ci];
        // A line break cannot travel as a unicode code point: an EDIT control only
        // starts a new line on a real VK_RETURN key event. Same for TAB.
        WORD vk = 0;
        if (cp == '\n') {
            vk = VK_RETURN;
        } else if (cp == '\r') {
            if (ci + 1 < cps.size() && cps[ci + 1] == '\n') continue;  // CRLF is one Enter
            vk = VK_RETURN;
        } else if (cp == '\t') {
            vk = VK_TAB;
        }
        std::vector<INPUT> in;
        if (vk) {
            in.push_back(keyInput(vk, false));
            in.push_back(keyInput(vk, true));
        } else if (cp <= 0xFFFF) {
            WORD unit = (WORD)cp;
            in.push_back(unicodeInput(unit, false));
            in.push_back(unicodeInput(unit, true));
        } else {
            // Surrogate pair must be sent together: down/down then up/up.
            const uint32_t rest = cp - 0x10000;
            WORD hi = (WORD)(0xD800 + (rest >> 10));
            WORD lo = (WORD)(0xDC00 + (rest & 0x3FF));
            in.push_back(unicodeInput(hi, false));
            in.push_back(unicodeInput(lo, false));
            in.push_back(unicodeInput(hi, true));
            in.push_back(unicodeInput(lo, true));
        }
        if (expectedForeground && (!injectAllowed("typeUnicode") || !foregroundStillFocused(expectedForeground, &focus))) return false;
        if (!inject(in, "typeUnicode")) return false;
        if (perCharDelayMs > 0) Sleep(perCharDelayMs);
    }
    return !cps.empty();
}

void typeAsciiFast(const std::string& ascii) {
    if (ascii.empty()) return;
    char what[128];
    snprintf(what, sizeof(what), "typeAsciiFast(%d bytes)", (int)ascii.size());
    if (!injectAllowed(what)) return;

    std::vector<INPUT> batch;
    batch.reserve(256);
    for (unsigned char c : ascii) {
        if (c >= 0x80) {
            // Not ASCII: fall back to the full UTF-8 path with zero delay.
            typeUnicode(ascii, 0);
            return;
        }
        batch.push_back(unicodeInput((WORD)c, false));
        batch.push_back(unicodeInput((WORD)c, true));
        if (batch.size() >= 192) {
            inject(batch, "typeAsciiFast");
            batch.clear();
        }
    }
    inject(batch, "typeAsciiFast");
}

// --------------------------------------------------------------- clipboard
bool setClipboardText(const std::string& utf8) {
    char what[96];
    snprintf(what, sizeof(what), "setClipboardText(%d bytes)", (int)utf8.size());
    if (!injectAllowed(what)) return true;   // pretend success in dry-run/stop
    std::wstring wide = utf8ToWide(utf8);
    if (!openClipboardRetry()) return false;
    bool ok = false;
    if (EmptyClipboard()) {
        const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (mem) {
            void* locked = GlobalLock(mem);
            if (locked) {
                memcpy(locked, wide.c_str(), bytes);
                GlobalUnlock(mem);
            }
            if (SetClipboardData(CF_UNICODETEXT, mem)) {
                ok = true;   // ownership transferred to the clipboard
                mem = nullptr;
            }
            if (mem) GlobalFree(mem);
        }
    }
    CloseClipboard();
    if (!ok) PC_LOGW("input", "setClipboardText failed err=%lu", (unsigned long)GetLastError());
    return ok;
}

std::string getClipboardText() {
    if (!openClipboardRetry()) return std::string();
    std::string out;
    if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        HANDLE data = GetClipboardData(CF_UNICODETEXT);
        if (data) {
            const wchar_t* p = (const wchar_t*)GlobalLock(data);
            if (p) {
                out = wideToUtf8(std::wstring(p));
                GlobalUnlock(data);
            }
        }
    } else if (IsClipboardFormatAvailable(CF_TEXT)) {
        HANDLE data = GetClipboardData(CF_TEXT);
        if (data) {
            const char* p = (const char*)GlobalLock(data);
            if (p) {
                out = ansiToUtf8(p);
                GlobalUnlock(data);
            }
        }
    }
    CloseClipboard();
    return out;
}

// ------------------------------------------------------------------- state
bool isKeyDown(int vkCode) { return (GetAsyncKeyState(vkCode) & 0x8000) != 0; }

int vkFromName(const std::string& name) {
    std::string n = toLower(trim(name));
    if (n.empty()) return -1;
    if (n.size() == 1) {
        const char c = n[0];
        if (c >= 'a' && c <= 'z') return (int)(c - 'a' + 'A');
        if (c >= '0' && c <= '9') return (int)c;
        const SHORT scanned = VkKeyScanW((wchar_t)n[0]);
        if (scanned != -1) return scanned & 0xFF;
        return -1;
    }
    for (const auto& entry : kKeyNames) {
        if (n == entry.name) return entry.vk;
    }
    if (n[0] == 'f' && n.size() <= 3) {
        const int num = atoi(n.c_str() + 1);
        if (num >= 1 && num <= 24) return VK_F1 + num - 1;
    }
    return -1;
}

const char* vkName(int vkCode) {
    if (vkCode >= 'A' && vkCode <= 'Z') {
        static char upper[2] = {0, 0};
        upper[0] = (char)('a' + (vkCode - 'A'));
        return upper;
    }
    if (vkCode >= '0' && vkCode <= '9') {
        static char digit[2] = {0, 0};
        digit[0] = (char)vkCode;
        return digit;
    }
    if (vkCode >= VK_F1 && vkCode <= VK_F24) {
        return kFunctionNames[vkCode - VK_F1];
    }
    for (const auto& entry : kKeyNames) {
        if (entry.vk == vkCode) return entry.name;
    }
    return nullptr;
}

}  // namespace platform
}  // namespace pc
