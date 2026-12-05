// Standalone Windows regression probe; run on an unlocked desktop with the
// native Qt Windows plugin. Links with src/qt_studio/run_overlay.cpp, Qt6
// Widgets, Gui, Core, user32, gdi32 and dwmapi. No input is generated.
#include "run_overlay.h"

#include <QApplication>
#include <QEventLoop>
#include <QScreen>
#include <QTimer>

#include <windows.h>
#include <dwmapi.h>

#include <cstdio>
#include <cstdlib>

namespace {
constexpr COLORREF kCyan = RGB(45, 230, 238);

void settle(int ms = 100) {
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
    DwmFlush();
}

COLORREF desktopPixel(POINT p) {
    HDC screen = GetDC(nullptr);
    if (!screen) return CLR_INVALID;
    // CAPTUREBLT is needed to include layered windows in a desktop capture.
    HDC buffer = CreateCompatibleDC(screen);
    HBITMAP bitmap = buffer ? CreateCompatibleBitmap(screen, 1, 1) : nullptr;
    HGDIOBJ previous = bitmap ? SelectObject(buffer, bitmap) : nullptr;
    const auto color = previous && BitBlt(buffer, 0, 0, 1, 1, screen, p.x, p.y,
                                          SRCCOPY | CAPTUREBLT)
                     ? GetPixel(buffer, 0, 0) : CLR_INVALID;
    if (previous) SelectObject(buffer, previous);
    if (bitmap) DeleteObject(bitmap);
    if (buffer) DeleteDC(buffer);
    ReleaseDC(nullptr, screen);
    return color;
}

POINT markerPixel(pc::qtstudio::RunOverlay& overlay, QPoint offset = {}) {
    auto* widget = overlay.markerWidget();
    const auto local = widget->mapFromGlobal(overlay.markerLogicalCenter()) + offset;
    POINT p{qRound(local.x() * widget->devicePixelRatioF()),
            qRound(local.y() * widget->devicePixelRatioF())};
    ClientToScreen(reinterpret_cast<HWND>(widget->winId()), &p);
    return p;
}

bool check(bool condition, const char* message) {
    if (!condition) std::fprintf(stderr, "FAIL: %s\n", message);
    return condition;
}
} // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    if (app.platformName() != QStringLiteral("windows")) {
        std::fprintf(stderr, "Requires the native Windows Qt platform.\n");
        return 2;
    }

    const QRect workArea = app.primaryScreen()->availableGeometry();
    QWidget fixture(nullptr, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint |
                             Qt::WindowDoesNotAcceptFocus);
    fixture.setAttribute(Qt::WA_ShowWithoutActivating);
    fixture.setStyleSheet(QStringLiteral("background: #292929;"));
    fixture.setGeometry(QRect(workArea.topLeft() + QPoint(40, 60), QSize(320, 260)));
    fixture.show();
    settle();
    const HWND fixtureHandle = reinterpret_cast<HWND>(fixture.winId());
    const HWND foreground = GetForegroundWindow();
    POINT originalCursor{};
    if (!check(GetCursorPos(&originalCursor), "read physical cursor")) return 1;

    pc::qtstudio::RunOverlay overlay;
    using Cursor = pc::qtstudio::RunOverlay::Cursor;
    overlay.startRun(-1, Cursor::Visible);
    if (!check(overlay.isMarkerParked() && overlay.markerIsClickThrough(), "parked before any action")) return 1;
    const POINT idle = markerPixel(overlay, {10, 14});
    settle(1050);
    if (!check(desktopPixel(idle) == kCyan, "parked cursor painted on desktop and persists")) return 1;
    overlay.setAskPrompt(QStringLiteral("First line of the fixture prompt\nSecond line\nThird line"));
    const POINT withPrompt = markerPixel(overlay, {10, 14});
    settle();
    if (!check(withPrompt.y < idle.y && desktopPixel(withPrompt) == kCyan,
               "parked cursor stays above the expanded HUD")) return 1;
    overlay.clearAsk();

    POINT target{55, 75};
    ClientToScreen(fixtureHandle, &target);
    overlay.showPointerMarker(QPoint(target.x, target.y));
    const POINT action = markerPixel(overlay, {10, 14});
    const POINT tip = markerPixel(overlay);
    settle();
    if (!check(!overlay.isMarkerParked(), "moved out of parked state") ||
        !check(desktopPixel(action) == kCyan, "action cursor painted over fixture") ||
        !check(GetAncestor(WindowFromPoint(action), GA_ROOT) == fixtureHandle,
               "native hit-testing reaches fixture, including opaque part of cursor") ||
        !check(std::abs(tip.x - target.x) <= 1 && std::abs(tip.y - target.y) <= 1,
               "marker tip at the reported point")) return 1;

    settle(1050);
    if (!check(desktopPixel(action) == kCyan, "action cursor persists past its original expiry") ||
        !check(GetForegroundWindow() == foreground, "foreground window unchanged")) return 1;
    POINT currentCursor{};
    if (!check(GetCursorPos(&currentCursor) && originalCursor.x == currentCursor.x &&
               originalCursor.y == currentCursor.y, "physical cursor unchanged (do not move it during probe)")) return 1;

    overlay.stopRun();
    settle();
    if (!check(!overlay.isMarkerVisible() && desktopPixel(action) == RGB(41, 41, 41),
               "cursor is gone on stop; fixture pixel restored")) return 1;
    overlay.startRun(-1, Cursor::Hidden);
    if (!check(!overlay.isMarkerVisible(), "command-line run has no cursor")) return 1;
    std::puts("PASS: native desktop idle/action pixels, persistence, hit-test, no focus/cursor movement, and cleanup");
    return 0;
}
