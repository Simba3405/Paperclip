// paperclip/src/qt_studio/vision_panel.h
//
// Reusable Qt6 Widgets vision workbench for the Paperclip Qt frontend.
//
// This module is a Widgets-native port of the legacy ImGui Studio vision views:
//   * VisionPanel   — src/studio/studio_chat.cpp:3931-3983 (live/collapsed view)
//   * drawScreenView— src/studio/view.cpp:359-768 (zoom/pan canvas + overlays)
//   * drawInspector — src/studio/app.cpp:832-886 (selected element details)
//   * drawToolbar   — src/studio/app.cpp:750-830 (overlay toggles + metrics)
// It is tied to pc_vision (VisionEngine) for *local* screen capture, Windows
// UIA and Windows OCR only: it never performs network calls, never starts a
// cloud model and never injects input. Classic CAPTCHA recognition is not part
// of this panel (no cloud, no CAPTCHA).
//
// Integration contract:
//   #include "qt_studio/vision_panel.h"
//   pc::VisionEngine engine;                     // host-owned, shared with the
//   engine.initialize(config.vision());          // rest of the frontend
//   auto* workbench = new pc::qtstudio::VisionPanel(splitter);
//   workbench->attachEngine(&engine);
//   workbench->setEngineMutex(&appEngineMutex);  // optional: serialise with the
//                                                // host's own engine calls
//   workbench->setPointerCallback([statusBar](const PreviewPointer& p) {
//       statusBar->showMessage(QStringLiteral("光标 %1,%2").arg(p.screen.x).arg(p.screen.y));
//   });
//   workbench->startLive();                      // 400 ms capture/UI-A/OCR loop
//
// The panel can also run without an engine: setPreviewSnapshot() renders a
// pre-captured Snapshot (tests, playback, saved sessions) and the grounding
// playground still works because grounding is a pure function over a Snapshot.
//
// No Q_OBJECT is used (host hooks are std::function callbacks), therefore the
// target does NOT need AUTOMOC. Link Qt6::Widgets and pc_vision.
//
// Threading: perception runs on a panel-owned std::thread; the GUI thread polls
// the newest Snapshot with a QTimer and always renders a shared_ptr copy, so no
// pc::Snapshot is touched by two threads at once. attachEngine()/setEngineMutex()
// must be called while the panel is not live.
#pragma once

#include <QColor>
#include <QPoint>
#include <QPixmap>
#include <QSize>
#include <QString>
#include <QWidget>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "paperclip/vision/engine.h"

class QCheckBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPainter;
class QPlainTextEdit;
class QPushButton;
class QTimer;

namespace pc::qtstudio {

// Defined in vision_panel.cpp; declared here so VisionPanel can hold a pointer.
class PreviewCanvas;

// Live pointer position over the preview, exposed to consumers (status bar,
// other panels, automation scripts) without them owning the preview image.
// Coordinates follow the legacy conventions:
//   * local  — canvas-widget coordinates (useful for hit-testing widgets)
//   * image  — Snapshot image coordinates (UIA/OCR element bounds)
//   * screen — desktop coordinates (what an input injector would use)
struct PreviewPointer {
    bool valid = false;
    QPoint local;
    pc::PointI image{-1, -1};
    pc::PointI screen{-1, -1};
    int elementId = -1;
    int ocrLine = -1;
    QString label;
};

// ---------------------------------------------------------------------------
// VisionPanel
//
// Constructor contract:
//   explicit VisionPanel(QWidget* parent = nullptr);
//     * starts with the live view disabled (legacy: 默认关闭以省 GPU/OCR);
//       call startLive() or press 「启用实时画面」;
//     * needs no engine until enable/refresh is requested; setPreviewSnapshot()
//       works completely offline;
//     * owns all child widgets and any engine it created itself;
//     * safe to delete with its parent.
//
// Selection / pointer hooks:
//   * setSelectionCallback()   — clicked UIA/CV element (double details pane)
//   * setOcrSelectionCallback()— clicked OCR line
//   * setPointerCallback()     — pointer moved over the preview (throttled to
//                                actual coordinate/hit changes)
//   The panel keeps the selected id and paints the highlight itself; the host
//   can read selectionDetails() for a copy of what the details pane shows.
// ---------------------------------------------------------------------------
class VisionPanel final : public QWidget {
public:
    explicit VisionPanel(QWidget* parent = nullptr);
    ~VisionPanel() override;

    // ---- engine wiring ---------------------------------------------------
    // Non-owning. If the host never attaches one, the panel lazily creates and
    // owns a VisionEngine when live mode/refresh is first requested.
    void attachEngine(pc::VisionEngine* engine);
    pc::VisionEngine* engine() const { return m_engine; }

    // Share the host's engine mutex so panel perception and host calls never
    // overlap (VisionEngine is not thread safe). Must be called while stopped.
    void setEngineMutex(std::mutex* mutex);

    // initialize() on the attached (or lazily created) engine. Returns false and
    // fills `error` when the engine cannot start; the UI then shows the error.
    bool initializeEngine(const pc::VisionConfig& config, QString* error = nullptr);
    // Convenience: loads Public/config.txt (+ config.json) and uses config.vision().
    bool initializeEngineFromConfig(QString* error = nullptr);
    void shutdownEngine();
    bool engineReady() const;

    // ---- preview data ----------------------------------------------------
    // Shared, immutable copy of the newest snapshot. Safe to keep while the
    // panel keeps rendering newer frames.
    std::shared_ptr<const pc::Snapshot> currentSnapshot() const;
    PreviewPointer lastPointer() const;

    // Offline preview injection: renders this snapshot without capturing the
    // desktop (tests, playback, saved sessions). Ignored by live frames.
    void setPreviewSnapshot(const pc::Snapshot& snapshot);
    void clearPreview();

    // ---- agent action marker ---------------------------------------------
    // Latest successful agent action in *screen* coordinates (e.g. a click
    // point reported by the transport/tool result). The panel draws a blue
    // ring + arrow with the action method next to it, independent of hover and
    // selection, so the operator always sees what the agent just did. The marker
    // is kept until it is replaced or clearActionMarker() is called. Call from
    // the GUI thread; it only stores state and requests a repaint.
    void setActionMarker(pc::PointI screen, const QString& method);
    void clearActionMarker();
    bool hasActionMarker() const { return m_actionMarkerValid; }

    // ---- live perception -------------------------------------------------
    void startLive(int intervalMs = 400);   // <=0 falls back to 400 ms
    void stopLive();
    bool live() const { return m_live.load(); }
    int liveIntervalMs() const { return m_intervalMs; }

    // One synchronous perception pass on the GUI thread (legacy F5). Safe to
    // call when not live; requires an initialised engine.
    void refreshNow(bool quick = false);

    // ---- overlays / view -------------------------------------------------
    void setOverlays(bool uia, bool cv, bool ocr, bool grounding, bool labels,
                     bool crosshair);
    bool overlayUia() const { return m_overlayUia; }
    bool overlayCv() const { return m_overlayCv; }
    bool overlayOcr() const { return m_overlayOcr; }
    bool overlayGrounding() const { return m_overlayGrounding; }
    bool overlayLabels() const { return m_overlayLabels; }
    bool overlayCrosshair() const { return m_overlayCrosshair; }
    // Boxes actually painted by the last canvas repaint, split by source. Tests use these to
    // prove the overlay never floods the canvas with CV noise ("乱框").
    int drawnUiaBoxes() const { return m_drawnUiaBoxes; }
    int drawnCvBoxes() const { return m_drawnCvBoxes; }
    void fitView();
    void resetZoom();            // 100% around the view centre
    float zoom() const { return m_zoom; }

    // ---- selection -------------------------------------------------------
    int selectedElementId() const { return m_selectedElementId; }
    int selectedOcrLine() const { return m_selectedOcrLine; }
    void selectElement(int id);
    void selectOcrLine(int line);
    void focusElement(int id);   // centre the canvas on this element
    void clearSelection();
    QString selectionDetails() const;

    // ---- grounding playground -------------------------------------------
    // Runs pc::Resolver::ground() over the current snapshot (works offline).
    void runGrounding(const QString& query);

    // ---- consumer hooks --------------------------------------------------
    // The snapshot reference stays valid during the callback only.
    void setSelectionCallback(
        std::function<void(const pc::Snapshot&, const pc::Element&)> callback);
    void setOcrSelectionCallback(std::function<void(const pc::Snapshot&, int)> callback);
    void setPointerCallback(std::function<void(const PreviewPointer&)> callback);

private:
    friend class PreviewCanvas;

    void buildUi();
    void startTimer();
    void tickUi();
    void takePendingSnapshot();
    void updateStats();
    void updateDetails();
    void updateGroundingList();
    void updateChrome();
    void setStatus(const QString& text);
    void refreshPixmapIfNeeded(const pc::Snapshot& snapshot);

    // canvas painting / input (called by PreviewCanvas)
    void paintCanvas(QPainter& painter, const QRect& area);
    void canvasMouseMove(const QPoint& pos, Qt::MouseButtons buttons);
    void canvasMousePress(const QPoint& pos, Qt::MouseButton button);
    void canvasMouseRelease(const QPoint& pos, Qt::MouseButton button);
    void canvasWheel(const QPoint& pos, int angleDeltaY);
    void canvasLeave();
    void canvasResized(const QSize& size);

    // worker thread
    void workerLoop();
    void stopWorker();

    // helpers
    QPointF imageTopLeft(const QRect& area) const;
    float effectiveZoom() const;
    pc::PointI widgetToImage(const QPoint& pos, const QRect& area) const;
    void updatePointerFromPosition(const QPoint& pos, bool inside);
    void reportPointerIfChanged();
    const pc::Element* hitElement(const pc::Snapshot& snapshot, pc::PointI imagePoint) const;
    int hitOcrLine(const pc::Snapshot& snapshot, pc::PointI imagePoint) const;
    void applySelection(int elementId, int ocrLine, bool notify);
    void panToRect(const pc::RectI& imageRect);
    void zoomAt(const QPoint& pos, const QRect& area, float factor);

    // engine access guarded by the optional shared mutex
    struct EngineLock {
        explicit EngineLock(std::mutex* mutex);
        ~EngineLock();
        std::mutex* mutex = nullptr;
    };

    // ---- engine ---------------------------------------------------------
    pc::VisionEngine* m_engine = nullptr;
    std::unique_ptr<pc::VisionEngine> m_ownedEngine;
    std::mutex* m_engineMutex = nullptr;
    QString m_engineError;

    // ---- snapshot hand-off (worker -> GUI) ------------------------------
    mutable std::mutex m_mutex;
    std::shared_ptr<const pc::Snapshot> m_pendingSnapshot;
    std::shared_ptr<const pc::Snapshot> m_displayedSnapshot;
    std::string m_pendingError;
    uint64_t m_pendingSeq = 0;
    uint64_t m_displayedSeq = 0;

    std::thread m_worker;
    std::atomic<bool> m_workerStop{false};
    std::atomic<bool> m_workerRunning{false};
    std::atomic<bool> m_live{false};
    int m_intervalMs = 400;

    // ---- widgets --------------------------------------------------------
    QTimer* m_timer = nullptr;
    PreviewCanvas* m_canvas = nullptr;
    QPushButton* m_liveButton = nullptr;
    QPushButton* m_refreshButton = nullptr;
    QPushButton* m_initButton = nullptr;
    QPushButton* m_fitButton = nullptr;
    QPushButton* m_saveButton = nullptr;
    QLabel* m_zoomLabel = nullptr;
    QLabel* m_engineLabel = nullptr;
    QLabel* m_statusLabel = nullptr;
    QLabel* m_statsLabel = nullptr;
    QCheckBox* m_uiaBox = nullptr;
    QCheckBox* m_cvBox = nullptr;
    QCheckBox* m_ocrBox = nullptr;
    QCheckBox* m_groundBox = nullptr;
    QCheckBox* m_labelsBox = nullptr;
    QCheckBox* m_crosshairBox = nullptr;
    QLineEdit* m_groundQuery = nullptr;
    QListWidget* m_groundList = nullptr;
    QPlainTextEdit* m_details = nullptr;

    // ---- view state -----------------------------------------------------
    QPixmap m_pixmap;
    uint64_t m_pixmapSeq = 0;
    bool m_viewInitialized = false;
    float m_zoom = 1.0f;
    QPointF m_pan;
    QSize m_canvasSize;
    bool m_dragActive = false;
    QPoint m_pressPos;
    QPoint m_lastDragPos;
    bool m_dragMoved = false;
    bool m_leftPress = false;

    // ---- selection / overlays -------------------------------------------
    int m_selectedElementId = -1;
    int m_selectedOcrLine = -1;
    int m_hoverElementId = -1;
    int m_hoverOcrLine = -1;
    bool m_overlayUia = true;
    bool m_overlayCv = false;  // CV candidates are a noisy hint layer; opt-in, never the default view
    bool m_overlayOcr = true;
    bool m_overlayGrounding = true;
    bool m_overlayLabels = true;
    bool m_overlayCrosshair = true;
    int m_drawnUiaBoxes = 0;
    int m_drawnCvBoxes = 0;

    // ---- grounding ------------------------------------------------------
    pc::GroundResult m_groundResult;
    uint64_t m_groundSeq = 0;

    // ---- pointer / stats ------------------------------------------------
    PreviewPointer m_pointer;
    PreviewPointer m_reportedPointer;
    double m_fps = 0.0;
    double m_lastFrameAtMs = 0.0;
    uint64_t m_frameCounter = 0;

    // ---- agent action marker --------------------------------------------
    bool m_actionMarkerValid = false;
    pc::PointI m_actionMarkerScreen{-100000, -100000};
    QString m_actionMarkerMethod;
    qint64 m_actionMarkerAtMs = 0;

    // ---- consumer hooks -------------------------------------------------
    std::function<void(const pc::Snapshot&, const pc::Element&)> m_selectionCallback;
    std::function<void(const pc::Snapshot&, int)> m_ocrSelectionCallback;
    std::function<void(const PreviewPointer&)> m_pointerCallback;
};

}  // namespace pc::qtstudio
