// paperclip/src/qt_studio/run_overlay.cpp
//
// See run_overlay.h for the contract. This module is intentionally self-contained:
// no app / CMake changes, no cursor or keyboard injection, no Q_OBJECT.

#include "run_overlay.h"
#include "i18n.h"

#include <QApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFont>
#include <QFontMetrics>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPainterPath>
#include <QPushButton>
#include <QScreen>
#include <QSizePolicy>
#include <QShowEvent>
#include <QTimer>
#include <QVBoxLayout>

#ifdef Q_OS_WIN
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include <algorithm>
#include <cmath>

// Localisation short-hand (see qt_studio/i18n.h).
namespace i18n = pc::qtstudio;

namespace pc::qtstudio {
namespace {

constexpr int kHudWidth = 372;
constexpr int kHudMargin = 16;
constexpr int kMarkerWidth = 116;
constexpr int kMarkerHeight = 62;
constexpr int kMarkerInset = 19;

QString formatElapsed(qint64 elapsedMs) {
    const qint64 totalSeconds = std::max<qint64>(0, elapsedMs) / 1000;
    const qint64 hours = totalSeconds / 3600;
    const qint64 minutes = (totalSeconds % 3600) / 60;
    const qint64 seconds = totalSeconds % 60;
    if (hours > 0) {
        return QStringLiteral("%1:%2:%3")
            .arg(hours, 2, 10, QLatin1Char('0'))
            .arg(minutes, 2, 10, QLatin1Char('0'))
            .arg(seconds, 2, 10, QLatin1Char('0'));
    }
    return QStringLiteral("%1:%2")
        .arg(minutes, 2, 10, QLatin1Char('0'))
        .arg(seconds, 2, 10, QLatin1Char('0'));
}

#ifdef Q_OS_WIN
bool usesWin32Windows() {
    return QGuiApplication::platformName() == QStringLiteral("windows");
}

void applyExStyle(HWND hwnd, LONG_PTR add) {
    if (!hwnd) return;
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, style | add);
}
#endif

}  // namespace

// ===========================================================================
// PointerMarker: click-through AI cursor window.
// ===========================================================================
class PointerMarker final : public QWidget {
public:
    explicit PointerMarker() {
        setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint |
                       Qt::WindowDoesNotAcceptFocus | Qt::WindowTransparentForInput);
        setAttribute(Qt::WA_ShowWithoutActivating);
        setAttribute(Qt::WA_TranslucentBackground);
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setAttribute(Qt::WA_NoSystemBackground);
        setFocusPolicy(Qt::NoFocus);
        resize(kMarkerWidth, kMarkerHeight);

        m_timer = new QTimer(this);
        m_timer->setInterval(16);
        connect(m_timer, &QTimer::timeout, this, [this]() {
            if (m_age.elapsed() >= m_durationMs) {
                if (m_persistent) {
                    m_timer->stop();
                    update();
                } else hideMarker();
            } else {
                update();
            }
        });
    }

    void showAt(const QPoint& logicalCenter, const QRect& screenGeometry,
                int durationMs, bool persistent, bool parked = false) {
        m_parked = parked;
        m_persistent = persistent;
        m_center = logicalCenter;
        m_durationMs = std::max(120, durationMs);
        m_age.start();
        const int badgeWidth = m_parked ? 62 : 33;

        // At an edge, flip the cursor body inward without moving its tip.
        m_flipX = screenGeometry.isValid() &&
                  screenGeometry.right() - m_center.x() < 33 + badgeWidth;
        m_flipY = screenGeometry.isValid() && screenGeometry.bottom() - m_center.y() < 40;
        const QSize size(kMarkerWidth, kMarkerHeight);
        const QPoint idealTip(m_flipX ? kMarkerWidth - 1 - kMarkerInset : kMarkerInset,
                              m_flipY ? kMarkerHeight - 1 - kMarkerInset : kMarkerInset);
        QPoint origin = m_center - idealTip;
        // Keep the native window on one monitor, even when neighboring DPI differs.
        if (screenGeometry.width() >= size.width()) {
            origin.setX(std::clamp(origin.x(), screenGeometry.left(),
                                   screenGeometry.right() - size.width() + 1));
        }
        if (screenGeometry.height() >= size.height()) {
            origin.setY(std::clamp(origin.y(), screenGeometry.top(),
                                   screenGeometry.bottom() - size.height() + 1));
        }
        m_localTip = m_center - origin;
        setGeometry(QRect(origin, size));
        applyNativeFlags();
        show();
#ifdef Q_OS_WIN
        if (usesWin32Windows()) {
            SetWindowPos(reinterpret_cast<HWND>(winId()), HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER);
        }
#else
        raise();
#endif
        if (m_parked) m_timer->stop();
        else m_timer->start();
        update();
    }

    void hideMarker() {
        m_timer->stop();
        hide();
    }

    QPoint logicalCenter() const { return m_center; }
    bool visibleNow() const { return isVisible(); }
    bool parked() const { return visibleNow() && m_parked; }

    bool clickThrough() const {
        if (!testAttribute(Qt::WA_TransparentForMouseEvents) ||
            !windowFlags().testFlag(Qt::WindowTransparentForInput) ||
            !windowFlags().testFlag(Qt::WindowDoesNotAcceptFocus)) return false;
#ifdef Q_OS_WIN
        if (usesWin32Windows()) {
            const HWND hwnd = reinterpret_cast<HWND>(internalWinId());
            constexpr LONG_PTR required = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
            return hwnd && (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & required) == required;
        }
#endif
        return true;
    }

protected:
    void paintEvent(QPaintEvent*) override {
        if (!m_age.isValid()) return;
        const double age = static_cast<double>(m_age.elapsed());
        const double fadeMs = std::min(200.0, m_durationMs * 0.25);
        const double opacity = m_persistent ? 1.0 : std::clamp((m_durationMs - age) / fadeMs, 0.0, 1.0);
        const double pulse = std::clamp(age / std::min(420.0, m_durationMs * 0.7), 0.0, 1.0);
        const QColor ink(8, 22, 32);
        const QColor cyan(45, 230, 238);

        QPainter painter(this);
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        painter.fillRect(rect(), Qt::transparent);
        painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.translate(m_localTip);
        painter.setOpacity(opacity);

        // Pulse at the hotspot; the outline remains readable over light or dark content.
        if (!m_parked && pulse < 1.0) {
            const double radius = 6.0 + 11.0 * pulse;
            painter.save();
            painter.setOpacity(opacity * (1.0 - pulse));
            painter.setBrush(Qt::NoBrush);
            painter.setPen(QPen(ink, 4.0));
            painter.drawEllipse(QPointF(), radius, radius);
            painter.setPen(QPen(cyan, 2.0));
            painter.drawEllipse(QPointF(), radius, radius);
            painter.restore();
        }

        painter.save();
        painter.scale(m_flipX ? -1.0 : 1.0, m_flipY ? -1.0 : 1.0);
        QPainterPath arrow;
        arrow.moveTo(0, 0);
        arrow.lineTo(30, 17);
        arrow.lineTo(18, 20);
        arrow.lineTo(23, 31);
        arrow.lineTo(16, 34);
        arrow.lineTo(11, 23);
        arrow.lineTo(4, 31);
        arrow.closeSubpath();
        painter.setPen(QPen(ink, 5.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.setBrush(cyan);
        painter.drawPath(arrow);
        painter.setPen(QPen(Qt::white, 1.25, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        painter.drawPath(arrow);
        painter.restore();

        // Mirror the badge position at edges, not the letters.
        const qreal badgeWidth = m_parked ? 62.0 : 33.0;
        const QRectF badge(m_flipX ? -32.0 - badgeWidth : 32.0, m_flipY ? -38.0 : 17.0,
                           badgeWidth, 21.0);
        painter.setPen(QPen(cyan, 1.5));
        painter.setBrush(ink);
        painter.drawRoundedRect(badge, 5.0, 5.0);
        QFont labelFont = painter.font();
        labelFont.setPixelSize(13);
        labelFont.setBold(true);
        painter.setFont(labelFont);
        painter.setPen(Qt::white);
        painter.drawText(badge, Qt::AlignCenter,
                         m_parked ? i18n::tr("AI 待命", "AI idle") : QStringLiteral("AI"));
    }

private:
    void applyNativeFlags() {
#ifdef Q_OS_WIN
        if (usesWin32Windows()) {
            applyExStyle(reinterpret_cast<HWND>(winId()),
                         WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW |
                             WS_EX_TOPMOST);
        }
#endif
    }

    QTimer* m_timer = nullptr;
    QElapsedTimer m_age;
    QPoint m_center;
    QPoint m_localTip;
    int m_durationMs = 0;
    bool m_parked = false;
    bool m_persistent = false;
    bool m_flipX = false;
    bool m_flipY = false;
};

// ===========================================================================
// RunOverlay
// ===========================================================================
RunOverlay::RunOverlay(QWidget* parent) : QWidget(parent) {
    setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint |
                   Qt::WindowDoesNotAcceptFocus);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_NoSystemBackground);
    setWindowTitle(i18n::tr("Paperclip 运行状态", "Paperclip run status"));
    setFocusPolicy(Qt::NoFocus);
    resize(kHudWidth, 140);

    buildUi();
    m_marker = new PointerMarker();

    m_tickTimer = new QTimer(this);
    m_tickTimer->setInterval(200);
    connect(m_tickTimer, &QTimer::timeout, this, [this]() {
        if (m_running) {
            m_elapsedLabel->setText(formatElapsed(elapsedMs()));
        }
        updateHeartbeatVisuals();
    });

    // Keep the HUD anchored to the work area across monitor changes.
    connect(qApp, &QGuiApplication::screenAdded, this, [this](QScreen*) { scheduleReposition(); });
    connect(qApp, &QGuiApplication::screenRemoved, this, [this](QScreen*) { scheduleReposition(); });
    if (QScreen* screen = QGuiApplication::primaryScreen()) {
        connect(screen, &QScreen::availableGeometryChanged, this,
                [this](const QRect&) { repositionHud(); });
    }
}

RunOverlay::~RunOverlay() {
    if (m_tickTimer) m_tickTimer->stop();
    delete m_marker;
    m_marker = nullptr;
}

void RunOverlay::buildUi() {
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    m_panel = new QFrame(this);
    m_panel->setObjectName(QStringLiteral("runOverlayPanel"));
    m_panel->setStyleSheet(QStringLiteral(
        "#runOverlayPanel { background: rgba(15, 23, 42, 236); border: 1px solid rgba(71, 85, 105, "
        "220); border-radius: 14px; }"
        "QLabel { color: #E2E8F0; }"
        "QPushButton#stopButton { background: rgba(239, 68, 68, 210); color: white; border: none; "
        "border-radius: 6px; padding: 3px 12px; font-size: 11px; font-weight: 600; }"
        "QPushButton#stopButton:hover { background: rgba(220, 38, 38, 230); }"
        "QPushButton#askReplyButton { background: rgba(37, 99, 235, 220); color: white; border: none; "
        "border-radius: 6px; padding: 3px 12px; font-size: 11px; }"
        "QPushButton#askReplyButton:disabled { background: rgba(71, 85, 105, 160); color: #CBD5E1; }"
        "QLineEdit#askInput { background: rgba(2, 6, 23, 190); border: 1px solid rgba(71, 85, 105, "
        "220); border-radius: 6px; color: #E2E8F0; padding: 3px 7px; font-size: 11px; }"));
    auto* panelLayout = new QVBoxLayout(m_panel);
    panelLayout->setContentsMargins(14, 11, 14, 11);
    panelLayout->setSpacing(6);

    auto* header = new QHBoxLayout();
    header->setSpacing(6);
    m_statusDot = new QLabel(QStringLiteral("●"));
    m_statusDot->setStyleSheet(QStringLiteral("color:#22C55E; font-size:13px;"));
    m_statusDot->setFixedWidth(14);
    m_stageLabel = new QLabel(i18n::tr("运行中", "Running"));
    m_stageLabel->setStyleSheet(QStringLiteral("font-size:13px; font-weight:600; color:#F8FAFC;"));
    m_elapsedLabel = new QLabel(QStringLiteral("00:00"));
    m_elapsedLabel->setStyleSheet(
        QStringLiteral("font-family:Consolas,monospace; font-size:12px; color:#93C5FD;"));
    header->addWidget(m_statusDot);
    header->addWidget(m_stageLabel, 1);
    header->addWidget(m_elapsedLabel);
    panelLayout->addLayout(header);

    m_toolLabel = new QLabel(i18n::tr("工具：—", "Tool: —"));
    m_toolLabel->setStyleSheet(QStringLiteral("font-size:11px; color:#CBD5E1;"));
    m_toolLabel->setWordWrap(false);
    m_toolLabel->setTextInteractionFlags(Qt::NoTextInteraction);
    panelLayout->addWidget(m_toolLabel);

    auto* statusRow = new QHBoxLayout();
    statusRow->setSpacing(8);
    m_heartbeatLabel = new QLabel(i18n::tr("心跳：等待", "Heartbeat: waiting"));
    m_heartbeatLabel->setStyleSheet(QStringLiteral("font-size:10px; color:#94A3B8;"));
    auto* hint = new QLabel(i18n::tr("仅状态反馈 · 不接管鼠标", "Status only · never takes the mouse"));
    hint->setStyleSheet(QStringLiteral("font-size:10px; color:#64748B;"));
    statusRow->addWidget(m_heartbeatLabel, 1);
    statusRow->addWidget(hint);
    panelLayout->addLayout(statusRow);

    m_askRow = new QFrame(m_panel);
    m_askRow->setObjectName(QStringLiteral("runOverlayAskRow"));
    m_askRow->setStyleSheet(QStringLiteral(
        "#runOverlayAskRow { background: rgba(51, 65, 85, 150); border: 1px solid rgba(148, 163, "
        "184, 120); border-radius: 8px; }"));
    auto* askLayout = new QVBoxLayout(m_askRow);
    askLayout->setContentsMargins(9, 7, 9, 7);
    askLayout->setSpacing(5);
    m_askLabel = new QLabel();
    m_askLabel->setWordWrap(true);
    m_askLabel->setStyleSheet(QStringLiteral("font-size:11px; color:#FDE68A;"));
    askLayout->addWidget(m_askLabel);
    auto* answerRow = new QHBoxLayout();
    answerRow->setSpacing(6);
    m_askInput = new QLineEdit();
    m_askInput->setObjectName(QStringLiteral("askInput"));
    m_askInput->setPlaceholderText(i18n::tr("输入回复…", "Type a reply…"));
    m_askReply = new QPushButton(i18n::tr("回复", "Reply"));
    m_askReply->setObjectName(QStringLiteral("askReplyButton"));
    m_askReply->setEnabled(false);
    answerRow->addWidget(m_askInput, 1);
    answerRow->addWidget(m_askReply);
    askLayout->addLayout(answerRow);
    m_askRow->hide();
    panelLayout->addWidget(m_askRow);

    auto* bottomRow = new QHBoxLayout();
    bottomRow->setSpacing(8);
    m_stopButton = new QPushButton(i18n::tr("停止", "Stop"));
    m_stopButton->setObjectName(QStringLiteral("stopButton"));
    m_stopButton->setCursor(Qt::PointingHandCursor);
    auto* spacer = new QSpacerItem(0, 0, QSizePolicy::Expanding, QSizePolicy::Minimum);
    bottomRow->addWidget(m_stopButton);
    bottomRow->addItem(spacer);
    panelLayout->addLayout(bottomRow);

    outer->addWidget(m_panel);

    connect(m_stopButton, &QPushButton::clicked, this, [this]() {
        if (m_running) {
            m_stageLabel->setText(i18n::tr("已请求停止…", "Stop requested…"));
        }
        if (m_stopCallback) m_stopCallback();
    });
    connect(m_askInput, &QLineEdit::textChanged, this,
            [this](const QString& text) { m_askReply->setEnabled(!text.trimmed().isEmpty()); });
    const auto submitAnswer = [this]() {
        const QString answer = m_askInput->text().trimmed();
        if (answer.isEmpty()) return;
        if (m_askCallback) m_askCallback(answer);
        clearAsk();
    };
    connect(m_askReply, &QPushButton::clicked, this, submitAnswer);
    connect(m_askInput, &QLineEdit::returnPressed, this, submitAnswer);

    m_stageLabel->setText(i18n::tr("运行中", "Running"));
    m_elapsedLabel->setText(QStringLiteral("00:00"));
    updateHeartbeatVisuals();
}

void RunOverlay::startRun(qint64 startedAtMs, Cursor cursor) {
    hidePointerMarker();
    m_markerNativePos = {};
    m_startedAtMs = startedAtMs >= 0 ? startedAtMs : QDateTime::currentMSecsSinceEpoch();
    m_explicitElapsedMs = -1;
    m_running = true;
    m_parkCursor = cursor == Cursor::Visible;
    m_lastHeartbeatMs = QDateTime::currentMSecsSinceEpoch();
    m_statusDot->setStyleSheet(QStringLiteral("color:#22C55E; font-size:13px;"));
    m_elapsedLabel->setText(QStringLiteral("00:00"));
    if (m_stage.isEmpty()) m_stageLabel->setText(i18n::tr("运行中", "Running"));
    show();
    repositionHud();
    m_tickTimer->start();
    updateHeartbeatVisuals();
}

void RunOverlay::stopRun() {
    m_running = false;
    hidePointerMarker();
    if (m_tickTimer) m_tickTimer->stop();
    m_statusDot->setStyleSheet(QStringLiteral("color:#94A3B8; font-size:13px;"));
    m_stageLabel->setText(i18n::tr("已停止", "Stopped"));
    if (m_elapsedLabel) m_elapsedLabel->setText(formatElapsed(elapsedMs()));
}

void RunOverlay::setRunning(bool running) {
    if (running == m_running) {
        if (running) m_tickTimer->start();
        return;
    }
    if (running) {
        if (m_startedAtMs < 0) m_startedAtMs = QDateTime::currentMSecsSinceEpoch();
        m_running = true;
        m_statusDot->setStyleSheet(QStringLiteral("color:#22C55E; font-size:13px;"));
        m_tickTimer->start();
    } else {
        stopRun();
    }
}

bool RunOverlay::isRunning() const { return m_running; }

void RunOverlay::setStage(const QString& stage) {
    m_stage = stage;
    m_stageLabel->setText(stage.isEmpty() ? i18n::tr("运行中", "Running") : stage);
}

void RunOverlay::setCurrentTool(const QString& tool, const QString& argsSummary) {
    m_tool = tool;
    m_toolArgs = argsSummary;
    if (tool.trimmed().isEmpty()) {
        m_toolLabel->setText(i18n::tr("工具：—", "Tool: —"));
        return;
    }
    int available = std::max(80, m_toolLabel->width());
    if (available <= 80) available = kHudWidth - 40;
    const QFontMetrics metrics(m_toolLabel->font());
    const QString text = argsSummary.trimmed().isEmpty() ? tool : tool + QStringLiteral("  ") + argsSummary;
    m_toolLabel->setText(metrics.elidedText(i18n::tr("工具：", "Tool: ") + text, Qt::ElideRight, available));
    m_toolLabel->setToolTip(i18n::tr("工具：", "Tool: ") + text);
}

void RunOverlay::setElapsedMs(qint64 elapsedMsValue) {
    m_explicitElapsedMs = std::max<qint64>(0, elapsedMsValue);
    m_elapsedLabel->setText(formatElapsed(m_explicitElapsedMs));
}

void RunOverlay::heartbeat() { m_lastHeartbeatMs = QDateTime::currentMSecsSinceEpoch(); }

QString RunOverlay::stageText() const { return m_stageLabel->text(); }
QString RunOverlay::toolText() const { return m_toolLabel->text(); }
QString RunOverlay::elapsedText() const { return m_elapsedLabel->text(); }
QString RunOverlay::heartbeatText() const { return m_heartbeatLabel->text(); }

qint64 RunOverlay::elapsedMs() const {
    if (m_explicitElapsedMs >= 0) return m_explicitElapsedMs;
    if (m_startedAtMs < 0) return 0;
    return std::max<qint64>(0, QDateTime::currentMSecsSinceEpoch() - m_startedAtMs);
}

int RunOverlay::heartbeatAgeMs() const {
    if (m_lastHeartbeatMs < 0) return -1;
    return static_cast<int>(std::max<qint64>(0, QDateTime::currentMSecsSinceEpoch() - m_lastHeartbeatMs));
}

void RunOverlay::setAskPrompt(const QString& prompt) {
    m_askPrompt = prompt.trimmed();
    if (m_askPrompt.isEmpty()) {
        clearAsk();
        return;
    }
    m_askLabel->setText(m_askPrompt);
    m_askInput->clear();
    m_askReply->setEnabled(false);
    m_askRow->show();
    adjustSize();
    repositionHud();
}

void RunOverlay::clearAsk() {
    m_askPrompt.clear();
    if (m_askInput) m_askInput->clear();
    if (m_askRow) m_askRow->hide();
    adjustSize();
    repositionHud();
}

QString RunOverlay::askPrompt() const { return m_askPrompt; }
bool RunOverlay::askRowVisible() const { return m_askRow && m_askRow->isVisible(); }

void RunOverlay::setStopCallback(std::function<void()> callback) {
    m_stopCallback = std::move(callback);
}

void RunOverlay::setAskCallback(std::function<void(const QString&)> callback) {
    m_askCallback = std::move(callback);
}

void RunOverlay::updateHeartbeatVisuals() {
    const int age = heartbeatAgeMs();
    if (age < 0) {
        m_heartbeatLabel->setText(i18n::tr("心跳：等待", "Heartbeat: waiting"));
        m_heartbeatLabel->setStyleSheet(QStringLiteral("font-size:10px; color:#94A3B8;"));
        return;
    }
    if (age < 2000) {
        m_heartbeatLabel->setText(i18n::tr("心跳：刚刚", "Heartbeat: just now"));
        m_heartbeatLabel->setStyleSheet(QStringLiteral("font-size:10px; color:#4ADE80;"));
    } else if (age < 6000) {
        m_heartbeatLabel->setText(i18n::tr("心跳：%1s 前", "Heartbeat: %1s ago").arg(age / 1000.0, 0, 'f', 1));
        m_heartbeatLabel->setStyleSheet(QStringLiteral("font-size:10px; color:#FBBF24;"));
    } else {
        m_heartbeatLabel->setText(i18n::tr("心跳：%1s 前", "Heartbeat: %1s ago").arg(age / 1000.0, 0, 'f', 1));
        m_heartbeatLabel->setStyleSheet(QStringLiteral("font-size:10px; color:#94A3B8;"));
    }
}

void RunOverlay::applyNativeWindowFlags() {
#ifdef Q_OS_WIN
    if (usesWin32Windows()) {
        applyExStyle(reinterpret_cast<HWND>(winId()), WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST);
    }
#endif
}

void RunOverlay::repositionHud() {
    QScreen* screen = QGuiApplication::primaryScreen();
    if (!screen) return;
    if (isVisible()) {
        if (QScreen* current = QGuiApplication::screenAt(geometry().center())) screen = current;
    }
    const QRect available = screen->availableGeometry();
    const int width = std::min(kHudWidth, std::max(240, available.width() - 2 * kHudMargin));
    resize(width, height());
    adjustSize();
    const int x = available.x() + kHudMargin;
    const int y = available.y() + available.height() - height() - kHudMargin;
    move(x, std::max(available.y() + kHudMargin, y));
    if (m_parkCursor && isVisible()) {
        // Keep the idle cursor by the HUD; never infer a target from the physical mouse.
        m_marker->showAt(geometry().topLeft() + QPoint(4, -kMarkerHeight - 6),
                         screen->geometry(), 900, true, true);
    }
}

void RunOverlay::scheduleReposition() {
    QTimer::singleShot(0, this, [this]() { repositionHud(); });
}

QPoint RunOverlay::hudTopLeft() const { return geometry().topLeft(); }

QPoint RunOverlay::logicalPointForNativeScreenPoint(const QPoint& nativeScreenPos, bool* foundScreen) {
    if (foundScreen) *foundScreen = false;
#ifdef Q_OS_WIN
    if (!usesWin32Windows()) {
        if (foundScreen) *foundScreen = true;
        return nativeScreenPos;
    }
    POINT point{nativeScreenPos.x(), nativeScreenPos.y()};
    HMONITOR monitor = MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST);
    MONITORINFOEXW info{};
    info.cbSize = sizeof(MONITORINFOEXW);
    if (monitor && GetMonitorInfoW(monitor, reinterpret_cast<MONITORINFO*>(&info))) {
        const QString device = QString::fromWCharArray(info.szDevice);
        QScreen* target = nullptr;
        const auto screens = QGuiApplication::screens();
        for (QScreen* screen : screens) {
            if (screen && screen->name() == device) {
                target = screen;
                break;
            }
        }
        if (!target) {
            // Qt can expose a display's friendly name instead of its Win32
            // device name. On Windows, DPI scaling leaves screen origins unchanged.
            const QPoint nativeOrigin(info.rcMonitor.left, info.rcMonitor.top);
            for (QScreen* screen : screens) {
                if (screen && screen->geometry().topLeft() == nativeOrigin) {
                    target = screen;
                    break;
                }
            }
        }
        if (!target) target = QGuiApplication::primaryScreen();
        if (target) {
            const double dpr = std::max(1.0, target->devicePixelRatio());
            const QPoint origin = target->geometry().topLeft();
            const QPoint local(
                static_cast<int>(std::lround((nativeScreenPos.x() - info.rcMonitor.left) / dpr)),
                static_cast<int>(std::lround((nativeScreenPos.y() - info.rcMonitor.top) / dpr)));
            if (foundScreen) *foundScreen = true;
            return origin + local;
        }
    }
    // Fallback: treat the point as belonging to the primary screen.
    if (QScreen* primary = QGuiApplication::primaryScreen()) {
        const double dpr = std::max(1.0, primary->devicePixelRatio());
        if (foundScreen) *foundScreen = true;
        return primary->geometry().topLeft() +
               QPoint(static_cast<int>(std::lround(nativeScreenPos.x() / dpr)),
                      static_cast<int>(std::lround(nativeScreenPos.y() / dpr)));
    }
    if (foundScreen) *foundScreen = true;
    return nativeScreenPos;
#else
    if (foundScreen) *foundScreen = true;
    return nativeScreenPos;
#endif
}

void RunOverlay::showPointerMarker(const QPoint& nativeScreenPos, int durationMs) {
    if (!m_marker) return;
    m_parkCursor = false;
    m_markerNativePos = nativeScreenPos;
    QPoint center = logicalPointForNativeScreenPoint(nativeScreenPos);
    QScreen* screen = QGuiApplication::screenAt(center);
    if (!screen) screen = QGuiApplication::primaryScreen();
    const QRect screenGeometry = screen ? screen->geometry() : QRect();
    if (screenGeometry.isValid()) {
        center.setX(std::clamp(center.x(), screenGeometry.left(), screenGeometry.right()));
        center.setY(std::clamp(center.y(), screenGeometry.top(), screenGeometry.bottom()));
    }
    m_marker->showAt(center, screenGeometry, durationMs, m_running);
}

void RunOverlay::hidePointerMarker() {
    m_parkCursor = false;
    if (m_marker) m_marker->hideMarker();
}

bool RunOverlay::isMarkerVisible() const { return m_marker && m_marker->visibleNow(); }
bool RunOverlay::isMarkerParked() const { return m_marker && m_marker->parked(); }
QPoint RunOverlay::markerNativePosition() const { return m_marker ? m_markerNativePos : QPoint(); }
QPoint RunOverlay::markerLogicalCenter() const { return m_marker ? m_marker->logicalCenter() : QPoint(); }
bool RunOverlay::markerIsClickThrough() const { return m_marker && m_marker->clickThrough(); }
QWidget* RunOverlay::markerWidget() const { return m_marker; }

void RunOverlay::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    applyNativeWindowFlags();
    repositionHud();
}

void RunOverlay::hideEvent(QHideEvent* event) {
    QWidget::hideEvent(event);
    hidePointerMarker();
}

void RunOverlay::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.fillRect(rect(), Qt::transparent);
}

}  // namespace pc::qtstudio
