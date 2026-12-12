// paperclip/src/qt_studio/run_overlay.h
//
// Isolated Qt Widgets module: native run overlay.
//
// Two surfaces, both non-activating and always-on-top:
//   * RunOverlay HUD (lower-left of the current screen's work area): stage,
//     elapsed time + heartbeat age, current tool, a 停止 callback and an inline
//     ask prompt (question + answer line edit + 回复 callback).
//   * A click-through AI cursor. A pointer run starts with it parked beside the
//     HUD; a confirmed action moves the tip to the reported screen point, where
//     it stays until the next action or the run ends. The marker is visual only.
//
// Win32/DPI: marker positions are given in native screen pixels and mapped to Qt
// logical coordinates per monitor (MONITORINFOEX device name ↔ QScreen::name());
// the cursor tip is clamped to the screen's bounds. HUD positioning
// follows QScreen::availableGeometry, so it is per-monitor DPI aware on Qt 6.
//
// No CMake / app entry-point edits: build this file into whatever Qt target the
// host already uses. The module has no Q_OBJECT and therefore needs no AUTOMOC;
// host notifications are std::function callbacks (signal-equivalent).

#pragma once

#include <QPoint>
#include <QString>
#include <QWidget>

#include <functional>

class QLabel;
class QLineEdit;
class QPushButton;
class QTimer;
class QShowEvent;
class QHideEvent;
class QPaintEvent;

namespace pc::qtstudio {

class PointerMarker;

class RunOverlay final : public QWidget {
public:
    explicit RunOverlay(QWidget* parent = nullptr);
    ~RunOverlay() override;

    // ---- lifecycle --------------------------------------------------------
    enum class Cursor { Hidden, Visible };
    // Starts the HUD and ticker, optionally with a parked AI cursor.
    // startedAtMs = -1 means "now" (epoch milliseconds).
    void startRun(qint64 startedAtMs = -1, Cursor cursor = Cursor::Hidden);
    void stopRun();          // stops the ticker, hides the cursor, leaves the HUD visible
    void setRunning(bool running);
    bool isRunning() const;

    // ---- content ----------------------------------------------------------
    void setStage(const QString& stage);          // e.g. 执行中 · 步骤 2/5
    void setCurrentTool(const QString& tool, const QString& argsSummary = QString());
    void setElapsedMs(qint64 elapsedMs);          // explicit host-provided elapsed
    void heartbeat();                             // resets the heartbeat age
    QString stageText() const;
    QString toolText() const;
    QString elapsedText() const;
    QString heartbeatText() const;
    qint64 elapsedMs() const;
    int heartbeatAgeMs() const;

    // ---- inline ask -------------------------------------------------------
    // Shows a question plus an answer field. The callback fires exactly once per
    // submitted answer, then the row is cleared; the module never answers itself.
    void setAskPrompt(const QString& prompt);
    void clearAsk();
    QString askPrompt() const;
    bool askRowVisible() const;

    // ---- host callbacks (signal-equivalent) ------------------------------
    void setStopCallback(std::function<void()> callback);
    void setAskCallback(std::function<void(const QString& answer)> callback);

    // ---- click-through cursor --------------------------------------------
    // Show a confirmed action point in native screen pixels. It persists during
    // a run; outside a run it fades and disappears after durationMs.
    void showPointerMarker(const QPoint& nativeScreenPos, int durationMs = 900);
    void hidePointerMarker();
    bool isMarkerVisible() const;
    bool isMarkerParked() const;
    QPoint markerNativePosition() const;          // last action point, never the idle position
    QPoint markerLogicalCenter() const;           // logical point at the cursor tip
    bool markerIsClickThrough() const;
    QWidget* markerWidget() const;                // for tests / screenshots

    // ---- geometry / test helpers -----------------------------------------
    static QPoint logicalPointForNativeScreenPoint(const QPoint& nativeScreenPos,
                                                   bool* foundScreen = nullptr);
    QPoint hudTopLeft() const;
    void repositionHud();

    // No cursor injection by design; exposed for tests to assert the contract.
    static bool injectsInput() { return false; }

protected:
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void paintEvent(QPaintEvent* event) override;

private:
    void buildUi();
    void updateHeartbeatVisuals();
    void applyNativeWindowFlags();
    void scheduleReposition();

    QString m_stage;
    QString m_tool;
    QString m_toolArgs;
    QString m_askPrompt;
    qint64 m_startedAtMs = -1;
    qint64 m_explicitElapsedMs = -1;
    qint64 m_lastHeartbeatMs = -1;
    bool m_running = false;
    bool m_parkCursor = false;

    QWidget* m_panel = nullptr;
    QLabel* m_statusDot = nullptr;
    QLabel* m_stageLabel = nullptr;
    QLabel* m_elapsedLabel = nullptr;
    QLabel* m_toolLabel = nullptr;
    QLabel* m_heartbeatLabel = nullptr;
    QWidget* m_askRow = nullptr;
    QLabel* m_askLabel = nullptr;
    QLineEdit* m_askInput = nullptr;
    QPushButton* m_askReply = nullptr;
    QPushButton* m_stopButton = nullptr;

    PointerMarker* m_marker = nullptr;
    QPoint m_markerNativePos;
    QTimer* m_tickTimer = nullptr;

    std::function<void()> m_stopCallback;
    std::function<void(const QString&)> m_askCallback;
};

}  // namespace pc::qtstudio
