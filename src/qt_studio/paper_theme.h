#pragma once

#include <QColor>
#include <QIcon>
#include <QPalette>
#include <QPixmap>
#include <QPushButton>
#include <QString>
#include <QWidget>

class QVariantAnimation;

namespace pc::qtstudio {

struct PaperTheme {
    QColor desk, tray, sheet, backing, rule, outline, ink, secondary, steel, accent, selection, onAccent;
    QColor note, noteEdge, toolSuccess, toolFailure;
    static PaperTheme forMode(bool dark);
    QPalette palette() const;
    QString stylesheet(bool compact) const;
};

QIcon paperclipIcon(bool metallic = false, QColor steel = QColor("#586864"));
bool systemUsesHighContrast();
bool systemAllowsPaperEffects();

// Windows paints a window's caption bar from DWM, not from our stylesheet, so a
// dark paper theme kept a bright white title bar and light frame. Ask DWM for the
// immersive dark frame. The attribute only takes effect before a window is first
// on screen; a window that is already visible needs its non-client area forced to
// repaint, which is what this helper does as well. Frameless popups are skipped.
void applyDarkWindowFrame(QWidget* window, bool dark);

// Same fix for every top-level window at once: the settings dialog, message boxes
// and anything else Qt creates later. Call this from applyAppearance; it repaints
// windows that already exist and installs a one-time watcher so windows created
// afterwards arrive with the right caption on their very first show.
void setDarkWindowFrames(bool dark);


// Drop-in QPushButton with painted hover/press/focus feedback. It is opt-in by
// construction and never touches the stylesheet at runtime: the whole button is
// drawn in paintEvent, so global QSS continues to own layout metrics only.
// Text, icons, menus and keyboard/accessible semantics stay native.
class InteractionButton : public QPushButton {
public:
    explicit InteractionButton(const QString& text, QWidget* parent = nullptr);
    // Disables the hover tween for this button (the pressed/focus feedback and
    // the hover tint itself remain immediate). System high contrast and the
    // Windows "animate controls" setting also suppress the tween.
    void setMotionEnabled(bool enabled);
    // Stylesheet-styled children report unrelated palette entries for text and links
    // (often plain black), so the theme hands the button its real ink and accent.
    void setThemeInk(const QColor& ink, const QColor& accent);
    // Current hover tween position (0 = resting, 1 = fully hovered); read-only so
    // fixtures can prove the feedback actually animates without screenshot diffs.
    qreal hoverProgress() const { return hoverProgress_; }
    // The label is painted by hand with a 12 px inner margin on both sides, so the
    // widget must ask for that much more room than a stock QPushButton would.
    // Without this every stock-styled button elided its own Chinese label.
    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;
    // True when the full label fits the current width (fixtures assert on this).
    bool labelFits() const;

protected:
    void paintEvent(QPaintEvent*) override;
    void enterEvent(QEnterEvent*) override;
    void leaveEvent(QEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseReleaseEvent(QMouseEvent*) override;
    void keyPressEvent(QKeyEvent*) override;
    void keyReleaseEvent(QKeyEvent*) override;
    void focusInEvent(QFocusEvent*) override;
    void focusOutEvent(QFocusEvent*) override;
    void showEvent(QShowEvent*) override;
    void hideEvent(QHideEvent*) override;
    void changeEvent(QEvent*) override;

private:
    void refreshEnvironment();
    void animateHover(bool hovered);
    bool motionActive() const;

    QVariantAnimation* hoverAnimation_ = nullptr;
    qreal hoverProgress_ = 0;
    bool hovered_ = false;
    bool motionEnabled_ = true;
    bool nativeContrast_ = false;
    bool effectsAllowed_ = true;
    QColor ink_;
    QColor themeAccent_;
};

// An input-transparent transition above a live page. Widgets keep their geometry,
// selection and focus throughout the animation.
class PaperReveal : public QWidget {
public:
    explicit PaperReveal(QWidget* page);
    void play(bool enabled, const QColor& accent);
    void cancel();
    bool active() const;
protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void paintEvent(QPaintEvent*) override;
private:
    QVariantAnimation* animation_;
    QColor accent_;
    qreal progress_ = 0;
};

class PaperStack : public QWidget {
public:
    explicit PaperStack(QWidget* sheet, QWidget* parent = nullptr);
    void setTheme(const PaperTheme& theme, bool nativeContrast);
    void turnPage(bool animate);
protected:
    void paintEvent(QPaintEvent*) override;
private:
    PaperTheme theme_ = PaperTheme::forMode(false);
    QVariantAnimation* animation_ = nullptr;
    qreal progress_ = 1;
    bool nativeContrast_ = false;
};

} // namespace pc::qtstudio
