#include "paper_theme.h"

#include <QApplication>
#include <QFocusEvent>
#include <QFontMetrics>
#include <QHideEvent>
#include <QKeyEvent>
#include <QLinearGradient>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QShowEvent>
#include <QPointer>
#include <QStyle>
#include <QStyleHints>
#include <QTimer>
#include <QWindow>
#include <QVariantAnimation>
#include <QVBoxLayout>
#include <QEvent>
#ifdef Q_OS_WIN
#include <windows.h>
#include <dwmapi.h>
#endif

namespace pc::qtstudio {

namespace {

#ifdef Q_OS_WIN
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE_BEFORE_20H1
#define DWMWA_USE_IMMERSIVE_DARK_MODE_BEFORE_20H1 19
#endif
#endif

// Windows paints the caption bar and the window frame itself (DWM), not from our
// stylesheet, so a dark paper theme sat under a bright white title bar and a light
// frame. Two separate traps make the DWM attribute look like it works when it does
// not: DwmSetWindowAttribute returns S_OK either way, and an attribute set on a
// window that is already on screen never reaches the caption - measured on Win10
// 22H2, a visible window stays at caption brightness 233 no matter how often
// RedrawWindow or SetWindowPos(SWP_FRAMECHANGED) is repeated (233), while
// rebuilding the non-client area by dropping and restoring WS_CAPTION lands it at
// 8 in the same spot without hiding the window (hide/show also works but flashes).
//
// So: set the attribute, and only rebuild the frame when the window is already
// visible AND the requested state differs from what this window last got.
#ifdef Q_OS_WIN
void rebuildVisibleFrame(HWND hwnd) {
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & WS_CAPTION) != WS_CAPTION) return;  // no caption to repaint
    const UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED;
    SetWindowLongPtrW(hwnd, GWL_STYLE, style & ~WS_CAPTION);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, flags);
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, flags);
}

// What DWM currently believes, as opposed to what we asked for. This is the only
// reliable trigger: Qt reports Polish/Show long before the caption exists, so an
// attribute set at that moment can be dropped silently and the window still shows a
// white bar. Asking DWM afterwards turns that into a self-correcting loop instead of
// a guess. Returns -1 on builds where the attribute is unreadable.
int frameIsDark(HWND hwnd) {
    DWORD value = 0;
    const HRESULT modern =
        DwmGetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &value, (DWORD)sizeof(value));
    if (modern == S_OK) return int(value);
    value = 0;
    const HRESULT legacy = DwmGetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE_BEFORE_20H1, &value,
                                                 (DWORD)sizeof(value));
    if (legacy == S_OK) return int(value);
    return -1;
}
#endif

QColor blendColor(const QColor& from, const QColor& to, qreal amount) {
    const qreal t = qBound(0.0, amount, 1.0);
    return QColor(qRound(from.red() * (1.0 - t) + to.red() * t),
                  qRound(from.green() * (1.0 - t) + to.green() * t),
                  qRound(from.blue() * (1.0 - t) + to.blue() * t));
}

QColor readableOn(const QColor& background) {
    // PaperTheme's light accent is dark green (white text) and its dark accent is
    // pale mint (near-black text); lightness picks the same pairing by itself.
    return background.lightness() > 150 ? QColor(0x17, 0x24, 0x20) : QColor(Qt::white);
}

QColor accentColor(const QPalette& palette, const QColor& fallback) {
    QColor accent = palette.color(QPalette::Link);
    if (!accent.isValid()) accent = palette.color(QPalette::Highlight);
    if (!accent.isValid()) accent = fallback;
    return accent;
}

} // namespace

PaperTheme PaperTheme::forMode(bool dark) {
    PaperTheme t;
    if (dark) {
        t.desk = QColor("#191D20"); t.tray = QColor("#212629"); t.sheet = QColor("#2A3033");
        t.backing = QColor("#242A2D"); t.rule = QColor("#414B50"); t.outline = QColor("#83918F");
        t.ink = QColor("#EDF0EC"); t.secondary = QColor("#BAC5C0"); t.steel = QColor("#AAB9B4");
        t.accent = QColor("#82D0BB"); t.selection = QColor("#28453D"); t.onAccent = QColor("#172420");
        t.note = QColor("#413820"); t.noteEdge = QColor("#786638");
        t.toolSuccess = QColor("#82D0BB"); t.toolFailure = QColor("#FFAAA5");
    } else {
        t.desk = QColor("#EEECE6"); t.tray = QColor("#F7F5EF"); t.sheet = QColor("#FFFDF6");
        t.backing = QColor("#E8E4D9"); t.rule = QColor("#DBD6C9"); t.outline = QColor("#777B70");
        t.ink = QColor("#20292B"); t.secondary = QColor("#52605E"); t.steel = QColor("#586864");
        t.accent = QColor("#216457"); t.selection = QColor("#DCECE6"); t.onAccent = QColor("#FFFFFF");
        t.note = QColor("#FFF1AC"); t.noteEdge = QColor("#E7D486");
        t.toolSuccess = QColor("#27624F"); t.toolFailure = QColor("#A53A34");
    }
    return t;
}

QPalette PaperTheme::palette() const {
    QPalette p;
    p.setColor(QPalette::Window, desk); p.setColor(QPalette::Base, sheet);
    p.setColor(QPalette::AlternateBase, tray); p.setColor(QPalette::WindowText, ink);
    p.setColor(QPalette::Text, ink); p.setColor(QPalette::Button, tray);
    p.setColor(QPalette::ButtonText, ink); p.setColor(QPalette::Highlight, selection);
    p.setColor(QPalette::HighlightedText, ink); p.setColor(QPalette::Mid, rule);
    p.setColor(QPalette::Link, accent);
    // Unstyled QLineEdit placeholders ("显示名称（留空使用 ID）" etc.) and disabled text used to
    // inherit the application palette: dark-on-dark when the OS is light and the app is dark.
    p.setColor(QPalette::PlaceholderText, secondary);
    p.setColor(QPalette::Disabled, QPalette::Text, secondary.lighter(112));
    p.setColor(QPalette::Disabled, QPalette::WindowText, secondary.lighter(112));
    p.setColor(QPalette::Disabled, QPalette::ButtonText, secondary.lighter(112));
    p.setColor(QPalette::Disabled, QPalette::PlaceholderText, secondary.darker(108));
    return p;
}

QString PaperTheme::stylesheet(bool compact) const {
    const auto c = [](const QColor& v) { return v.name(); };
    const int pad = compact ? 5 : 7;
    return QStringLiteral(R"QSS(
        QMainWindow { background: %1; }
        QWidget { color: %2; font-family: "Microsoft YaHei UI", "Segoe UI"; font-size: 10pt; }
        QWidget#desk { background: %1; }
        QWidget#conversation { background: %3; border: 1px solid %4; border-radius: 8px; }
        QLabel#conversationTitle { color: %2; font-size: 15px; font-weight: 600; }
        QLabel#appTitle { color: %2; font-size: 13px; font-weight: 700; letter-spacing: 0.6px; }
        QTextBrowser#transcript { background: %3; border: none; padding: 4px; selection-background-color: %5; }
        QFrame#composer { background: %3; border: 1px solid %4; border-radius: 9px; }
        QFrame#composer[editing="true"] { border-color: %9; }
        QPlainTextEdit#promptInput { background: transparent; border: 1px solid transparent; color: %2; border-radius: 6px; padding: 3px 4px; }
        QPlainTextEdit#promptInput:hover { border-color: %4; }
        QPlainTextEdit#promptInput:focus { border: 1px solid transparent; padding: 3px 4px; }
        QTabWidget::pane { background: %6; border: 1px solid %4; border-radius: 8px; }
        QTabBar { background: transparent; }
        QTabBar::tab { background: transparent; color: %7; border: none; border-bottom: 2px solid transparent; padding: 5px 10px; margin: 0px 4px 0px 0px; }
        QTabBar::tab:hover { background: transparent; color: %2; border-bottom-color: %4; }
        QTabBar::tab:selected { background: transparent; color: %2; border-bottom-color: %9; }
        QTabBar::tab:selected:hover { border-bottom-color: %9; }
        QTabBar::tab:focus { border-bottom-color: %9; }
        QTabBar::tab:disabled { color: %7; }
        QListWidget, QTreeWidget, QTableWidget { background: %3; color: %2; border: 1px solid %4; border-radius: 6px; }
        QTextEdit, QTextBrowser { background: %3; color: %2; border: 1px solid %4; border-radius: 8px; selection-background-color: %5; }
        QListWidget::item:selected, QTreeWidget::item:selected { background: %5; color: %2; }
        QListWidget::item:hover, QTreeWidget::item:hover, QTableWidget::item:hover { background: %5; }
        QLineEdit, QPlainTextEdit { background: transparent; color: %2; border: none; border-bottom: 1px solid %4; border-radius: 0px; padding: 4px 2px; selection-background-color: %5; }
        QLineEdit:hover, QPlainTextEdit:hover { border-bottom-color: %7; }
        QLineEdit:focus, QPlainTextEdit:focus { border-bottom: 1px solid %9; padding: 4px 2px; }
        /* Combo boxes, dialogs and scroll areas used to fall back to the Fusion default
           palette: light grey surfaces inside an otherwise dark window (the user-visible
           "some window borders/surfaces have the wrong colour in dark mode" defect). */
        QComboBox { background: %3; color: %2; border: 1px solid %4; border-radius: 6px; padding: 3px 8px; min-height: 18px; }
        QComboBox:hover { border-color: %7; }
        QComboBox:focus { border-color: %9; }
        QComboBox::drop-down { border: none; width: 18px; }
        QComboBox QAbstractItemView { background: %3; color: %2; border: 1px solid %4; selection-background-color: %5; selection-color: %2; outline: none; }
        QComboBox QAbstractItemView::item { padding: 3px 6px; }
        QDialog { background: %1; }
        QScrollArea { background: transparent; border: none; }
        QScrollArea > QWidget > QWidget { background: transparent; }
        QCheckBox { color: %2; spacing: 6px; }
        /* A bare QCheckBox indicator is drawn by the platform style, which stays
           bright white in dark mode. Draw it from the paper palette instead. */
        QCheckBox::indicator, QRadioButton::indicator { width: 14px; height: 14px;
            border: 1px solid %4; border-radius: 3px; background: %3; }
        QCheckBox::indicator:hover, QRadioButton::indicator:hover { border-color: %7; }
        QCheckBox::indicator:checked, QRadioButton::indicator:checked {
            background: %9; border-color: %9; }
        QCheckBox::indicator:disabled, QRadioButton::indicator:disabled {
            border-color: %4; background: %1; }
        QScrollBar:horizontal { height: 9px; background: transparent; }
        QScrollBar::handle:horizontal { background: %4; border-radius: 4px; min-width: 28px; }
        QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal { width: 0; }
        QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical { background: transparent; }
        QPushButton { background: transparent; color: %2; border: 1px solid transparent; border-radius: 6px; padding: %8px 10px; }
        QPushButton:hover { background: %5; border-color: transparent; }
        QPushButton:pressed, QPushButton:checked { background: %5; border-color: transparent; }
        QPushButton:focus { border-color: %9; }
        QPushButton:disabled { background: transparent; border-color: transparent; color: %7; }
        QPushButton#primaryButton { background: %9; border-color: transparent; color: %10; font-weight: 600; }
        QPushButton#primaryButton:hover { background: %2; color: %10; }
        QPushButton#primaryButton:pressed { background: %9; }
        QPushButton#primaryButton:focus { border-color: %2; }
        QPushButton#manageConversations, QPushButton#manageWorkspace, QPushButton#manageViews,
        QPushButton#toggleInspector {
            background: transparent; border: 1px solid transparent; color: %7; padding: %8px 9px;
        }
        QPushButton#manageConversations:hover, QPushButton#manageWorkspace:hover, QPushButton#manageViews:hover,
        QPushButton#toggleInspector:hover { background: %5; color: %2; border-color: %4; }
        QPushButton#manageConversations:pressed, QPushButton#manageWorkspace:pressed, QPushButton#manageViews:pressed,
        QPushButton#toggleInspector:pressed { background: %5; color: %2; border-color: %4; }
        QPushButton#manageConversations:checked, QPushButton#manageWorkspace:checked, QPushButton#manageViews:checked,
        QPushButton#toggleInspector:checked { background: %5; color: %2; border-color: %9; }
        QPushButton#manageConversations:focus, QPushButton#manageWorkspace:focus, QPushButton#manageViews:focus,
        QPushButton#toggleInspector:focus { border-color: %9; }
        QComboBox#runModel { background: transparent; color: %2; border: none; border-bottom: 1px solid %4; border-radius: 0px; padding: 4px 6px; }
        QComboBox#runModel:hover { border-bottom-color: %9; }
        QComboBox#runModel::drop-down { border: none; width: 16px; }
        QComboBox QAbstractItemView { background: %3; color: %2; border: 1px solid %4; border-radius: 8px;
            padding: 4px; outline: none; selection-background-color: transparent; selection-color: %9; }
        QComboBox QAbstractItemView::item { padding: 0px; border: none; }
        QSlider#thinkingLevel::groove:horizontal { background: %4; height: 5px; border-radius: 2px; }
        QSlider#thinkingLevel::sub-page:horizontal { background: %9; border-radius: 2px; }
        QSlider#thinkingLevel::handle:horizontal { background: %3; border: 2px solid %9; width: 12px; margin: -5px 0; border-radius: 7px; }
        QSlider#thinkingLevel::handle:horizontal:hover { background: %5; }
        QMenu { background: %3; color: %2; border: 1px solid %4; padding: 4px; }
        QMenu::item { padding: 6px 24px 6px 22px; }
        QMenu::item:selected { background: %5; color: %2; }
        QMenu::item:disabled { color: %7; }
        QGroupBox { background: transparent; border: none; border-top: 1px solid %4; border-radius: 0px; margin-top: 12px; padding: 8px 2px 2px 2px; }
        QGroupBox::title { subcontrol-origin: margin; left: 0px; padding: 0 4px 0 0; color: %7; }
        QLabel#dimText, QLabel#monoText { color: %7; }
/* Welcome screen: one strong line, one explanation, then three example goals. */
QLabel#welcomeTitle { color: %2; font-size: 17px; font-weight: 600; letter-spacing: 0.2px; }
QLabel#welcomeBody { color: %7; font-size: 12px; }
QLabel#composerHint { color: %7; font-size: 11px; padding: 0 2px; }
        QStatusBar { background: %6; color: %7; border-top: 1px solid %4; }
        QScrollBar:vertical { width: 9px; background: transparent; }
        QScrollBar::handle:vertical { background: %4; border-radius: 4px; min-height: 28px; }
        QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
        QSplitter::handle { background: transparent; width: 10px; }
        QSplitter::handle:hover { background: %5; }
        QSplitter::handle:pressed { background: %5; }
        QFrame#goalBar { background: transparent; border: none; border-top: 1px solid %4; }
        QFrame#goalBar QLabel { color: %7; }
        QLabel#goalText { color: %2; }
        /* Provider cards used to carry an inline "#ffffff" stylesheet, which stayed white in
           the dark theme while their children inherited the light paper ink. Theme them here. */
        QFrame#pcProviderCard { background: %6; border: 1px solid %4; border-radius: 8px; }
        QFrame#pcProviderCard QLabel { color: %7; }
        QFrame#pcProviderCard QLabel#dimText { color: %7; }
        QToolTip { background: %3; color: %2; border: 1px solid %4; padding: 4px 6px; }
    )QSS").arg(c(desk), c(ink), c(sheet), c(rule), c(selection), c(tray), c(secondary), QString::number(pad), c(accent), c(onAccent));
}

QIcon paperclipIcon(bool metallic, QColor steel) {
    QPixmap pix(64, 64); pix.fill(Qt::transparent);
    QPainter p(&pix); p.setRenderHint(QPainter::Antialiasing);
    QPen pen(metallic ? steel.lighter(130) : steel, 5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    p.setPen(pen); p.setBrush(Qt::NoBrush);
    QPainterPath path;
    path.moveTo(45, 53); path.lineTo(45, 23);
    path.cubicTo(45, 7, 21, 7, 21, 23); path.lineTo(21, 53);
    path.cubicTo(21, 64, 37, 64, 37, 53); path.lineTo(37, 26);
    path.cubicTo(37, 20, 29, 20, 29, 26); path.lineTo(29, 51);
    p.translate(32, 32);
    p.rotate(-45);
    p.translate(-33, -36);
    p.drawPath(path);
    p.end(); return QIcon(pix);
}

bool systemUsesHighContrast() {
#ifdef Q_OS_WIN
    HIGHCONTRASTW contrast{};
    contrast.cbSize = sizeof(contrast);
    return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
           (contrast.dwFlags & HCF_HIGHCONTRASTON);
#else
    return false;
#endif
}

bool systemAllowsPaperEffects() {
    if (systemUsesHighContrast()) return false;
#ifdef Q_OS_WIN
    BOOL animation = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animation, 0)) return animation != FALSE;
#endif
    return true;
}

void applyDarkWindowFrame(QWidget* window, bool dark);

// Windows maps a window and then composites it; between those two moments there is no
// caption to repaint, so a rebuild issued from the Show event can be swallowed. Poll the
// exposure state for a short while and apply the frame once it is really on screen. The
// attempts are bounded and the widget is tracked by QPointer, so a dialog that is closed
// (or replaced) before it ever gets composited simply stops being retried.
void retryWhenExposed(QWidget* window, bool dark, int attempts) {
    if (window == nullptr || attempts <= 0) return;
    const QPointer<QWidget> guard(window);
    QTimer::singleShot(25, window, [guard, dark, attempts] {
        if (guard == nullptr) return;
        QWidget* widget = guard.data();
        const QWindow* handle = widget->windowHandle();
        if (!widget->isVisible() || handle == nullptr) return;
        if (!handle->isExposed()) {
            retryWhenExposed(widget, dark, attempts - 1);
            return;
        }
        applyDarkWindowFrame(widget, dark);
    });
}

void applyDarkWindowFrame(QWidget* window, bool dark) {
#ifdef Q_OS_WIN
    if (window == nullptr) return;
    // Frameless popups (toasts, the run overlay) paint their own edges; there is no
    // caption to recolour and rebuilding the frame would just cost a repaint.
    if ((window->windowFlags() & Qt::FramelessWindowHint) != 0) return;
    HWND hwnd = reinterpret_cast<HWND>(window->winId());
    if (hwnd == nullptr) return;  // winId() is the native handle; 0 means "not realised yet"
    const BOOL on = dark ? TRUE : FALSE;
    const HRESULT applied = DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &on, sizeof(on));
    if (FAILED(applied))
        DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE_BEFORE_20H1, &on, sizeof(on));

    // Qt reports Polish/Show/WinIdChange *before* the caption exists, so an attribute
    // set once the window is already on screen is accepted and then dropped - only a
    // non-client repaint makes it visible.
    //
    // The recorded state therefore means "a frame in this shade was actually painted
    // while the window was on screen", and nothing else. Recording the request on a
    // still-hidden window looks like a cheap optimisation (the attribute alone is
    // honoured by the very first paint) but it is a trap: the later Show sees a matching
    // record, returns early, and the window keeps the light caption forever. That is
    // exactly how a light main-window title bar survived a theme switch while the
    // dialog next to it came out dark (measured: caption 244).
    const char* const key = "_pcDarkFrameRendered";
    if (!window->isVisible()) {
        window->setProperty(key, QVariant());  // the attribute alone will be honoured
        return;
    }
    const bool recorded = window->property(key).isValid();
    if (recorded && window->property(key).toBool() == dark) {
        if (qEnvironmentVariableIsSet("PAPERCLIP_FRAME_DEBUG"))
            std::fprintf(stderr, "FRAME_SKIP cls=%s dark=%d reason=recorded now=%d\n",
                         window->metaObject()->className(), int(dark), frameIsDark(hwnd));
        return;
    }
    // A window that is mapped but not yet composited has no frame to rebuild: the
    // SetWindowPos dance is swallowed and the caption is painted light afterwards. That
    // race is why the packaged build could still show a light dialog while the same code
    // was green in the dev tree, so only an *exposed* window is rebuilt and recorded.
    const auto exposed = [](const QWidget* widget) {
        const QWindow* handle = widget->windowHandle();
        return handle != nullptr && handle->isExposed();
    };
    if (!exposed(window)) {
        // Never record here. "Not exposed yet" is a moment, not a state: the window is
        // about to be painted by DWM with whatever attribute it holds *right now*, so the
        // request must be answered again once it is on screen. Skipping the retry when a
        // record existed was the same mistake one level down -- it left the newest request
        // unapplied (measured: a dark dialog that came out light while the theme asked for
        // dark). retryWhenExposed() re-applies unconditionally for a bounded time.
        if (qEnvironmentVariableIsSet("PAPERCLIP_FRAME_DEBUG"))
            std::fprintf(stderr, "FRAME_DEFER cls=%s dark=%d recorded=%d\n",
                         window->metaObject()->className(), int(dark), int(recorded));
        retryWhenExposed(window, dark, 80);  // ~2s of 25 ms polls
        return;
    }
    rebuildVisibleFrame(hwnd);
    window->setProperty(key, dark);
    if (qEnvironmentVariableIsSet("PAPERCLIP_FRAME_DEBUG"))
        std::fprintf(stderr, "FRAME_REBUILD cls=%s dark=%d now=%d\n",
                     window->metaObject()->className(), int(dark), frameIsDark(hwnd));
#else
    Q_UNUSED(window);
    Q_UNUSED(dark);
#endif
}

void setDarkWindowFrames(bool dark) {
#ifdef Q_OS_WIN
    // Qt::Popup is 0x9, i.e. Popup|Window, so testing a mask against it also matches a
    // plain QMainWindow (0x1). Compare the exact windowType() instead - that mistake
    // silently skipped every window, including the main one.
    const auto hasCaption = [](const QWidget* widget) {
        const Qt::WindowType type = widget->windowType();
        return type != Qt::Popup && type != Qt::ToolTip && type != Qt::SplashScreen;
    };
    // 1. Windows that already exist (the main window, an open settings dialog).
    const auto widgets = QApplication::allWidgets();
    int windows = 0;
    for (QWidget* widget : widgets) {
        if (widget == nullptr || !widget->isWindow() || !hasCaption(widget)) continue;
        ++windows;
        applyDarkWindowFrame(widget, dark);
    }
    if (qEnvironmentVariableIsSet("PAPERCLIP_FRAME_DEBUG"))
        std::fprintf(stderr, "FRAME_SET dark=%d all=%d windows=%d\n", int(dark), int(widgets.size()),
                     windows);
    // 2. Windows created later (settings, message boxes, QFileDialog...). Polish fires
    //    while the native window is still hidden, which is the one moment DWM accepts
    //    the attribute for the first paint - no frame rebuild, no visible flicker.
    struct Watcher : QObject {
        bool dark = false;
        bool busy = false;
        bool eventFilter(QObject* watched, QEvent* event) override {
            if (busy) return QObject::eventFilter(watched, event);
            switch (event->type()) {
                case QEvent::Polish:
                case QEvent::Show:
                case QEvent::WinIdChange:
                case QEvent::ThemeChange:
                case QEvent::Hide:
                    break;
                default:
                    return QObject::eventFilter(watched, event);
            }
            auto* widget = qobject_cast<QWidget*>(watched);
            if (widget == nullptr || !widget->isWindow()) return QObject::eventFilter(watched, event);
            const Qt::WindowType type = widget->windowType();
            if (type == Qt::Popup || type == Qt::ToolTip || type == Qt::SplashScreen)
                return QObject::eventFilter(watched, event);
            if (qEnvironmentVariableIsSet("PAPERCLIP_FRAME_DEBUG"))
                std::fprintf(stderr, "FRAME_EVENT cls=%s type=%d ev=%d watcherDark=%d\n",
                             widget->metaObject()->className(), int(type), int(event->type()),
                             int(dark));
            busy = true;
            // A new native handle starts with a stock light frame, so the record has to
            // be dropped or applyDarkWindowFrame() would skip the rebuild.
            // Hide and WinIdChange both start from a stock light frame on the next paint:
            // Hide because the window will be re-shown, WinIdChange because it is a brand
            // new native handle. Dropping the record forces the rebuild those paths need.
            if (event->type() == QEvent::WinIdChange || event->type() == QEvent::Hide)
                widget->setProperty("_pcDarkFrameRendered", QVariant());
            applyDarkWindowFrame(widget, dark);
            busy = false;
            return QObject::eventFilter(watched, event);
        }
    };
    static Watcher* watcher = nullptr;
    if (watcher == nullptr) {
        watcher = new Watcher;
        qApp->installEventFilter(watcher);  // lives as long as the application
    }
    watcher->dark = dark;
#endif
}

InteractionButton::InteractionButton(const QString& text, QWidget* parent)
    : QPushButton(text, parent), hoverAnimation_(new QVariantAnimation(this)) {
    setAttribute(Qt::WA_Hover, true);
    setFocusPolicy(Qt::StrongFocus);
    hoverAnimation_->setDuration(120);
    hoverAnimation_->setEasingCurve(QEasingCurve::OutCubic);
    connect(hoverAnimation_, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
        hoverProgress_ = value.toReal();
        update();
    });
    connect(hoverAnimation_, &QVariantAnimation::finished, this, [this] {
        hoverProgress_ = hovered_ ? 1.0 : 0.0;
        update();
    });
    refreshEnvironment();
}

void InteractionButton::setMotionEnabled(bool enabled) {
    motionEnabled_ = enabled;
    hoverAnimation_->stop();
    hoverProgress_ = (hovered_ && isEnabled()) ? 1.0 : 0.0;
    update();
}

void InteractionButton::setThemeInk(const QColor& ink, const QColor& accent) {
    ink_ = ink;
    themeAccent_ = accent;
    update();
}

void InteractionButton::refreshEnvironment() {
    nativeContrast_ = systemUsesHighContrast();
    effectsAllowed_ = !nativeContrast_ && systemAllowsPaperEffects();
    if (!motionActive()) {
        hoverAnimation_->stop();
        hoverProgress_ = (hovered_ && isEnabled()) ? 1.0 : 0.0;
    }
}

bool InteractionButton::motionActive() const {
    return motionEnabled_ && !nativeContrast_ && effectsAllowed_;
}

void InteractionButton::animateHover(bool hovered) {
    hoverAnimation_->stop();
    const qreal target = (hovered && isEnabled()) ? 1.0 : 0.0;
    if (!motionActive() || !isVisible()) {
        hoverProgress_ = target;
        update();
        return;
    }
    if (qFuzzyCompare(1.0 + hoverProgress_, 1.0 + target)) {
        hoverProgress_ = target;
        update();
        return;
    }
    hoverAnimation_->setDuration(hovered ? 110 : 140);
    hoverAnimation_->setStartValue(hoverProgress_);
    hoverAnimation_->setEndValue(target);
    hoverAnimation_->setEasingCurve(hovered ? QEasingCurve::OutCubic : QEasingCurve::InOutQuad);
    hoverAnimation_->start();
}

void InteractionButton::enterEvent(QEnterEvent* event) {
    QPushButton::enterEvent(event);
    hovered_ = true;
    if (isEnabled()) animateHover(true);
}

void InteractionButton::leaveEvent(QEvent* event) {
    QPushButton::leaveEvent(event);
    hovered_ = false;
    animateHover(false);
}

void InteractionButton::mousePressEvent(QMouseEvent* event) {
    QPushButton::mousePressEvent(event);
    update();
}

void InteractionButton::mouseReleaseEvent(QMouseEvent* event) {
    QPushButton::mouseReleaseEvent(event);
    update();
}

void InteractionButton::keyPressEvent(QKeyEvent* event) {
    QPushButton::keyPressEvent(event);
    update();
}

void InteractionButton::keyReleaseEvent(QKeyEvent* event) {
    QPushButton::keyReleaseEvent(event);
    update();
}

void InteractionButton::focusInEvent(QFocusEvent* event) {
    QPushButton::focusInEvent(event);
    update();
}

void InteractionButton::focusOutEvent(QFocusEvent* event) {
    QPushButton::focusOutEvent(event);
    update();
}

void InteractionButton::showEvent(QShowEvent* event) {
    QPushButton::showEvent(event);
    refreshEnvironment();
    hovered_ = underMouse() && isEnabled();
    hoverAnimation_->stop();
    hoverProgress_ = hovered_ ? 1.0 : 0.0;
    update();
}

void InteractionButton::hideEvent(QHideEvent* event) {
    QPushButton::hideEvent(event);
    hoverAnimation_->stop();
    hovered_ = false;
    hoverProgress_ = 0;
}

void InteractionButton::changeEvent(QEvent* event) {
    QPushButton::changeEvent(event);
    switch (event->type()) {
    case QEvent::PaletteChange:
    case QEvent::ApplicationPaletteChange:
    case QEvent::StyleChange:
    case QEvent::ThemeChange:
        refreshEnvironment();
        update();
        break;
    case QEvent::EnabledChange:
        if (!isEnabled()) {
            hoverAnimation_->stop();
            hovered_ = false;
            hoverProgress_ = 0;
        }
        update();
        break;
    default:
        break;
    }
}

namespace {
// Mirrors what paintEvent needs: 12 px inner margin on both sides, a 5 px icon gap
// and 18 px reserved for a menu indicator.
int interactionButtonRequiredWidth(const QPushButton& button)
{
    const QFontMetrics metrics(button.font());
    const int textWidth = metrics.horizontalAdvance(button.text());
    const int iconWidth = button.icon().isNull()
        ? 0
        : (button.iconSize().isEmpty() ? 16 : button.iconSize().width());
    const int gap = (iconWidth > 0 && !button.text().isEmpty()) ? 5 : 0;
    const int menuSpace = button.menu() != nullptr ? 18 : 0;
    // 2 * 12 px side padding + one pixel of border on each side.
    return textWidth + iconWidth + gap + menuSpace + 24 + 2;
}
}  // namespace

QSize InteractionButton::sizeHint() const
{
    QSize hint = QPushButton::sizeHint();
    hint.setWidth(qMax(hint.width(), interactionButtonRequiredWidth(*this)));
    return hint;
}

QSize InteractionButton::minimumSizeHint() const
{
    QSize hint = QPushButton::minimumSizeHint();
    hint.setWidth(qMax(hint.width(), interactionButtonRequiredWidth(*this)));
    return hint;
}

bool InteractionButton::labelFits() const
{
    const int available = width() - 24 - 2;
    const QFontMetrics metrics(font());
    return available > 0 && metrics.horizontalAdvance(text()) <= available;
}

void InteractionButton::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::TextAntialiasing);

    const QRectF bounds = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    if (bounds.width() <= 0 || bounds.height() <= 0) return;

    QPalette pal = palette();
    // A stylesheet-styled child answers text/link roles with colours inherited from the
    // application palette, not from the active theme; without this override the dark
    // theme draws near-black labels on a dark header.
    if (ink_.isValid()) {
        pal.setColor(QPalette::ButtonText, ink_);
        pal.setColor(QPalette::WindowText, ink_);
        pal.setColor(QPalette::Text, ink_);
        QColor dimmed = ink_;
        dimmed.setAlphaF(0.55);
        pal.setColor(QPalette::Disabled, QPalette::ButtonText, dimmed);
        pal.setColor(QPalette::Disabled, QPalette::WindowText, dimmed);
    }
    if (themeAccent_.isValid()) {
        pal.setColor(QPalette::Link, themeAccent_);
        pal.setColor(QPalette::Highlight, themeAccent_);
    }
    const bool enabled = isEnabled();
    const bool pressed = isDown();
    const bool checked = isChecked();
    const bool primary = objectName() == QStringLiteral("primaryButton") ||
                         property("accent").toBool();

    QColor background = pal.color(QPalette::Button);
    QColor foreground = pal.color(QPalette::ButtonText);
    QColor border = pal.color(QPalette::Mid);
    const QColor accent = accentColor(pal, foreground);
    if (!background.isValid()) background = pal.color(QPalette::Window);
    if (!border.isValid() || border == background)
        border = blendColor(background, foreground, 0.35);

    if (nativeContrast_) {
        // Native high contrast: flat system fills, no blended tints or easing.
        background = pal.color(QPalette::Button);
        foreground = pal.color(QPalette::ButtonText);
        border = pal.color(QPalette::WindowText);
        if (enabled && (hovered_ || pressed || checked)) {
            background = pal.color(QPalette::Highlight);
            foreground = pal.color(QPalette::HighlightedText);
        }
        if (!enabled) {
            background = pal.color(QPalette::Disabled, QPalette::Button);
            foreground = pal.color(QPalette::Disabled, QPalette::ButtonText);
            border = blendColor(background, foreground, 0.55);
        }
    } else if (primary) {
        background = accent;
        foreground = readableOn(accent);
        border = accent;
        const qreal strength = pressed ? 0.18 : 0.08 * hoverProgress_;
        background = blendColor(background, foreground, strength);
        if (!enabled) {
            background = blendColor(pal.color(QPalette::Button), background, 0.45);
            foreground = blendColor(pal.color(QPalette::Disabled, QPalette::ButtonText),
                                    background, 0.55);
        }
    } else if (property("quiet").toBool()) {
        // Navigation-style buttons sit directly on the header: no box at rest, a
        // translucent accent wash on hover, and the accent ink once engaged. All
        // fills are alpha-blended, so the header colour never has to be guessed.
        const qreal attention = (pressed || checked) ? 1.0 : hoverProgress_;
        const qreal wash = checked ? 0.13 : 0.07;
        background = accent;
        background.setAlphaF(wash * attention);
        border = accent;
        border.setAlphaF(0.34 * attention);
        foreground = attention > 0.5 ? accent : pal.color(QPalette::ButtonText);
        if (!enabled) {
            background = QColor(Qt::transparent);
            border = QColor(Qt::transparent);
            foreground = pal.color(QPalette::ButtonText);
            foreground.setAlphaF(0.45);
        }
    } else {
        // Flat secondary button: no box and no outline at rest, a translucent
        // accent wash while hovered or pressed. Alpha fills mean the parent's
        // colour never has to be sampled (QSS-styled children report black).
        const qreal attention = (pressed || checked) ? 1.0 : hoverProgress_;
        background = accent;
        background.setAlphaF((checked ? 0.12 : 0.075) * attention);
        border = QColor(Qt::transparent);
        foreground = attention > 0.5 ? accent : pal.color(QPalette::ButtonText);
        if (!enabled) {
            background = QColor(Qt::transparent);
            border = QColor(Qt::transparent);
            foreground = pal.color(QPalette::ButtonText);
            foreground.setAlphaF(0.42);
            border = blendColor(border, background, 0.60);
        }
    }

    p.setPen(QPen(border, 1.0));
    p.setBrush(background);
    p.drawRoundedRect(bounds, 6.0, 6.0);

    const QColor focus = nativeContrast_ ? pal.color(QPalette::WindowText)
                        : (primary ? foreground : accent);
    if (hasFocus()) {
        QPen ring(focus);
        ring.setWidthF(2.0);
        ring.setCapStyle(Qt::RoundCap);
        p.setPen(ring);
        p.setBrush(Qt::NoBrush);
        p.drawRoundedRect(bounds.adjusted(2.0, 2.0, -2.0, -2.0), 4.0, 4.0);
    }

    const bool hasMenu = menu() != nullptr;
    const qreal sidePad = 12.0;
    const qreal menuSpace = hasMenu ? 18.0 : 0.0;
    QRectF content = bounds.adjusted(sidePad, 2.0, -sidePad - menuSpace, -2.0);
    if (pressed) content.translate(0.0, 1.0);

    const QSize wantedIcon = iconSize().isEmpty() ? QSize(16, 16) : iconSize();
    const bool hasIcon = !icon().isNull();
    const int iconWidth = hasIcon ? wantedIcon.width() : 0;
    const qreal iconHeight = hasIcon ? qMin<qreal>(content.height(), wantedIcon.height()) : 0;
    QFontMetrics metrics(font());
    QString label = text();
    const int gap = hasIcon && !label.isEmpty() ? 5 : 0;
    int textWidth = 0;
    if (!label.isEmpty()) {
        const int available = qMax(0, qRound(content.width()) - iconWidth - gap);
        label = metrics.elidedText(label, Qt::ElideRight, available);
        textWidth = metrics.horizontalAdvance(label);
    }
    const qreal total = iconWidth + gap + textWidth;
    const qreal startX = content.left() + (content.width() - total) / 2.0;

    if (hasIcon && iconHeight > 0) {
        QIcon::Mode mode = QIcon::Normal;
        if (!enabled) mode = QIcon::Disabled;
        else if (pressed || hovered_) mode = QIcon::Active;
        const QIcon::State state = checked ? QIcon::On : QIcon::Off;
        const QRectF iconRect(startX, content.center().y() - iconHeight / 2.0,
                              iconWidth, iconHeight);
        const QPixmap pixmap = icon().pixmap(QSize(iconWidth, qRound(iconHeight)),
                                            devicePixelRatioF(), mode, state);
        if (!pixmap.isNull()) {
            p.setRenderHint(QPainter::SmoothPixmapTransform);
            p.drawPixmap(iconRect, pixmap, QRectF(pixmap.rect()));
        }
    }

    if (!label.isEmpty()) {
        QPalette labelPalette = pal;
        labelPalette.setColor(QPalette::ButtonText, foreground);
        labelPalette.setColor(QPalette::Disabled, QPalette::ButtonText, foreground);
        const QRectF textRect(startX + iconWidth + gap, content.top(),
                              textWidth, content.height());
        style()->drawItemText(&p, textRect.toRect(),
                              Qt::AlignLeft | Qt::AlignVCenter | Qt::TextShowMnemonic,
                              labelPalette, enabled, label, QPalette::ButtonText);
    }

    if (hasMenu) {
        const qreal centerX = bounds.right() - 12.0;
        const qreal centerY = bounds.center().y() + (pressed ? 1.0 : 0.0);
        QPainterPath arrow;
        arrow.moveTo(centerX - 3.5, centerY - 1.5);
        arrow.lineTo(centerX, centerY + 2.0);
        arrow.lineTo(centerX + 3.5, centerY - 1.5);
        QPen arrowPen(foreground);
        arrowPen.setWidthF(1.4);
        arrowPen.setCapStyle(Qt::RoundCap);
        arrowPen.setJoinStyle(Qt::RoundJoin);
        p.setPen(arrowPen);
        p.setBrush(Qt::NoBrush);
        p.drawPath(arrow);
    }
}

PaperReveal::PaperReveal(QWidget* page) : QWidget(page), animation_(new QVariantAnimation(this)) {
    setObjectName(QStringLiteral("paperReveal"));
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_NoSystemBackground);
    setFocusPolicy(Qt::NoFocus);
    hide();
    page->installEventFilter(this);
    animation_->setStartValue(0.0);
    animation_->setEndValue(1.0);
    animation_->setEasingCurve(QEasingCurve::OutCubic);
    connect(animation_, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) {
        progress_ = value.toReal();
        update();
    });
    connect(animation_, &QVariantAnimation::finished, this, &PaperReveal::cancel);
}

void PaperReveal::play(bool enabled, const QColor& accent) {
    cancel();
    if (!enabled || !systemAllowsPaperEffects() || !parentWidget()->isVisible() ||
        parentWidget()->width() <= 16 || parentWidget()->height() < 8) return;
    accent_ = accent;
    progress_ = 0;
    animation_->setDuration(155);
    setGeometry(8, parentWidget()->height() - 5, parentWidget()->width() - 16, 4);
    raise();
    show();
    animation_->start();
}

void PaperReveal::cancel() {
    animation_->stop();
    hide();
}

bool PaperReveal::active() const { return !isHidden() && animation_->state() == QAbstractAnimation::Running; }

bool PaperReveal::eventFilter(QObject* watched, QEvent* event) {
    if (watched == parentWidget() &&
        (event->type() == QEvent::Resize || event->type() == QEvent::Hide)) cancel();
    return QWidget::eventFilter(watched, event);
}

void PaperReveal::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setOpacity((1.0 - progress_) * 0.58);
    p.setPen(Qt::NoPen);
    p.setBrush(accent_);
    const qreal length = qMin(width(), 180) * (0.45 + 0.55 * progress_);
    p.drawRoundedRect(QRectF(0, 1, length, 2), 1, 1);
}

PaperStack::PaperStack(QWidget* sheet, QWidget* parent) : QWidget(parent) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 10, 12);
    if (sheet) layout->addWidget(sheet);
    progress_ = 0;
    animation_ = new QVariantAnimation(this);
    animation_->setDuration(160); animation_->setStartValue(1.0); animation_->setEndValue(0.0);
    animation_->setEasingCurve(QEasingCurve::OutCubic);
    connect(animation_, &QVariantAnimation::valueChanged, this, [this](const QVariant& value) { progress_ = value.toReal(); update(); });
}
void PaperStack::setTheme(const PaperTheme& theme, bool nativeContrast) { theme_ = theme; nativeContrast_ = nativeContrast; update(); }
void PaperStack::turnPage(bool animate) {
    animation_->stop();
    if (animate && !nativeContrast_ && systemAllowsPaperEffects()) animation_->start();
    else { progress_ = 0; update(); }
}
void PaperStack::paintEvent(QPaintEvent*) {
    if (nativeContrast_) return;
    QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
    const QRect r = rect().adjusted(1, 1, -11, -13);
    if (r.isEmpty()) return;
    const int delta = qRound(progress_ * 8);
    p.setPen(theme_.rule);
    p.setBrush(theme_.backing); p.drawRoundedRect(r.translated(9, 11 - delta), 8, 8);
    p.setBrush(theme_.tray); p.drawRoundedRect(r.translated(5, 6 - delta / 2), 8, 8);
}

} // namespace pc::qtstudio
