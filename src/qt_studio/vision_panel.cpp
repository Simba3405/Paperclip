// paperclip/src/qt_studio/vision_panel.cpp
//
// Widgets-native reusable vision workbench.  See vision_panel.h for the public
// contract.  This file only talks to pc_vision (local capture/UIA/OCR); it never
// performs network calls and never injects input.

#include "qt_studio/vision_panel.h"

#include <QApplication>
#include <QCheckBox>
#include <QDateTime>
#include <QDir>
#include <QFileDialog>
#include <QFont>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMouseEvent>
#include <QPainter>
#include <QPaintEvent>
#include <QPlainTextEdit>
#include <QPolygonF>
#include <QPushButton>
#include <QResizeEvent>
#include <QShortcut>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTimer>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

#include "paperclip/core/config.h"
#include "paperclip/vision/elements.h"
#include "paperclip/vision/image.h"
#include "paperclip/vision/resolver.h"

#include "qt_studio/i18n.h"

namespace i18n = pc::qtstudio;

namespace pc::qtstudio {

namespace {

constexpr float kMinZoom = 0.05f;
constexpr float kMaxZoom = 8.0f;

double nowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

QFont monoFont(double pointSize) {
    QFont font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    font.setPointSizeF(pointSize);
    return font;
}

QString truncateText(const QString& text, int maxChars) {
    if (maxChars <= 0 || text.size() <= maxChars) return text;
    return text.left(maxChars - 1) + QChar(0x2026);  // …
}

QString formatRect(const RectI& rect) {
    return QStringLiteral("%1,%2 %3×%4").arg(rect.x).arg(rect.y).arg(rect.w).arg(rect.h);
}

QColor roleColor(Role role) {
    switch (role) {
        case Role::Button:
        case Role::ToggleButton:
        case Role::SplitButton:
            return QColor(56, 189, 248);
        case Role::Edit:
        case Role::ComboBox:
            return QColor(74, 222, 128);
        case Role::Text:
        case Role::Label:
            return QColor(148, 163, 184);
        case Role::Image:
        case Role::Canvas:
            return QColor(167, 139, 250);
        case Role::ListItem:
        case Role::TreeItem:
        case Role::Cell:
        case Role::TabItem:
            return QColor(251, 191, 36);
        case Role::Link:
            return QColor(34, 211, 238);
        case Role::Checkbox:
        case Role::Radio:
            return QColor(244, 114, 182);
        case Role::Menu:
        case Role::MenuItem:
            return QColor(251, 146, 60);
        case Role::Window:
        case Role::Dialog:
        case Role::Pane:
            return QColor(100, 116, 139);
        case Role::Slider:
        case Role::ProgressBar:
            return QColor(129, 140, 248);
        default:
            return QColor(148, 163, 184);
    }
}

QColor sourceColor(ElementSource source) {
    switch (source) {
        case ElementSource::Uia:
            return QColor(96, 165, 250);
        case ElementSource::Win32:
            return QColor(250, 204, 21);
        case ElementSource::Cv:
            return QColor(251, 146, 60);
        case ElementSource::Ocr:
            return QColor(34, 211, 238);
        case ElementSource::Memory:
            return QColor(244, 114, 182);
        default:
            return QColor(148, 163, 184);
    }
}

QString capsText(uint32_t caps) {
    if (caps == CapNone) return i18n::tr("无", "None");
    static const struct {
        uint32_t bit;
        const char* name;
    } kCaps[] = {
        {CapInvoke, "invoke"}, {CapSetValue, "setValue"}, {CapText, "text"},
        {CapToggle, "toggle"}, {CapSelect, "select"},     {CapExpand, "expand"},
        {CapScroll, "scroll"}, {CapFocus, "focus"},       {CapRange, "range"},
    };
    QStringList parts;
    for (const auto& cap : kCaps) {
        if ((caps & cap.bit) != 0) parts << QString::fromLatin1(cap.name);
    }
    return parts.isEmpty() ? i18n::tr("无", "None") : parts.join(QStringLiteral(", "));
}

QString elementDetails(const Snapshot& /*snapshot*/, const Element& element) {
    QStringList rows;
    rows << QStringLiteral("%1  #%2  [%3]")
                .arg(QString::fromUtf8(roleName(element.role)))
                .arg(element.id)
                .arg(QString::fromUtf8(elementSourceName(element.source)));
    const QString text = truncateText(QString::fromStdString(element.text), 200);
    if (!text.isEmpty()) rows << QStringLiteral("text: %1").arg(text);
    const QString value = truncateText(QString::fromStdString(element.value), 200);
    if (!value.isEmpty()) rows << QStringLiteral("value: %1").arg(value);
    rows << i18n::tr("bounds: %1  （图像坐标）", "bounds: %1  (image space)").arg(formatRect(element.bounds));
    rows << i18n::tr("screen: %1  （桌面坐标）", "screen: %1  (desktop space)").arg(formatRect(element.screenBounds));
    rows << QStringLiteral("caps: %1").arg(capsText(element.caps));

    QStringList state;
    if (element.enabled) state << QStringLiteral("enabled");
    if (!element.visible) state << QStringLiteral("invisible");
    if (element.focused) state << QStringLiteral("focused");
    if (element.selected) state << QStringLiteral("selected");
    if (element.checked) state << QStringLiteral("checked");
    if (element.offscreen) state << QStringLiteral("offscreen");
    rows << QStringLiteral("state: %1").arg(state.isEmpty() ? i18n::tr("默认", "default") : state.join(QStringLiteral(", ")));

    if (!element.automationId.empty()) rows << QStringLiteral("automationId: %1").arg(QString::fromStdString(element.automationId));
    if (!element.className.empty()) rows << QStringLiteral("class: %1").arg(QString::fromStdString(element.className));
    if (!element.helpText.empty()) rows << QStringLiteral("help: %1").arg(truncateText(QString::fromStdString(element.helpText), 160));
    if (!element.context.empty()) rows << QStringLiteral("context: %1").arg(truncateText(QString::fromStdString(element.context), 160));
    if (element.parent >= 0) rows << QStringLiteral("parent: #%1   depth: %2").arg(element.parent).arg(element.depth);
    rows << QStringLiteral("resolver: score=%1  sourceConfidence=%2")
                .arg(static_cast<double>(element.score), 0, 'f', 2)
                .arg(static_cast<double>(element.sourceConfidence), 0, 'f', 2);
    if (element.appearanceHash != 0) rows << QStringLiteral("appearanceHash: %1").arg(static_cast<qulonglong>(element.appearanceHash));
    return rows.join(QLatin1Char('\n'));
}

QString ocrLineDetails(const Snapshot& snapshot, int lineIndex) {
    if (lineIndex < 0 || lineIndex >= static_cast<int>(snapshot.ocrLines.size())) {
        return i18n::tr("OCR 文本行 #%1 不存在（快照已更新？）", "OCR line #%1 does not exist (the snapshot may have changed)").arg(lineIndex);
    }
    const OcrLine& line = snapshot.ocrLines[static_cast<size_t>(lineIndex)];
    QStringList rows;
    rows << i18n::tr("OCR 文本行 #%1", "OCR line #%1").arg(lineIndex);
    rows << QStringLiteral("bounds: %1").arg(formatRect(line.bounds));
    rows << QStringLiteral("confidence: %1").arg(static_cast<double>(line.confidence), 0, 'f', 2);
    rows << QStringLiteral("text: %1").arg(truncateText(QString::fromStdString(line.text), 400));
    if (!line.words.empty()) {
        QStringList words;
        const int shown = std::min<int>(static_cast<int>(line.words.size()), 24);
        for (int i = 0; i < shown; ++i) {
            const OcrWord& word = line.words[static_cast<size_t>(i)];
            words << QStringLiteral("%1 (%2)").arg(QString::fromStdString(word.text)).arg(static_cast<double>(word.confidence), 0, 'f', 2);
        }
        if (static_cast<int>(line.words.size()) > shown) words << QStringLiteral("…");
        rows << QStringLiteral("words: %1").arg(words.join(QStringLiteral(" · ")));
    }
    return rows.join(QLatin1Char('\n'));
}

}  // namespace

// ---------------------------------------------------------------------------
// PreviewCanvas: thin QWidget forwarding paint/mouse input to the panel.
// ---------------------------------------------------------------------------
class PreviewCanvas final : public QWidget {
public:
    explicit PreviewCanvas(VisionPanel* panel) : QWidget(panel), m_panel(panel) {
        setMouseTracking(true);
        setFocusPolicy(Qt::StrongFocus);
        setAttribute(Qt::WA_OpaquePaintEvent, true);
        setMinimumSize(320, 240);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    }

protected:
    void paintEvent(QPaintEvent* event) override {
        QPainter painter(this);
        m_panel->paintCanvas(painter, event->rect());
    }
    void mouseMoveEvent(QMouseEvent* event) override { m_panel->canvasMouseMove(event->pos(), event->buttons()); }
    void mousePressEvent(QMouseEvent* event) override { m_panel->canvasMousePress(event->pos(), event->button()); }
    void mouseReleaseEvent(QMouseEvent* event) override { m_panel->canvasMouseRelease(event->pos(), event->button()); }
    void wheelEvent(QWheelEvent* event) override {
        m_panel->canvasWheel(event->position().toPoint(), event->angleDelta().y());
        event->accept();
    }
    void leaveEvent(QEvent* /*event*/) override { m_panel->canvasLeave(); }
    void resizeEvent(QResizeEvent* event) override {
        QWidget::resizeEvent(event);
        m_panel->canvasResized(event->size());
    }

private:
    VisionPanel* m_panel = nullptr;
};

// ---------------------------------------------------------------------------
// EngineLock
// ---------------------------------------------------------------------------
VisionPanel::EngineLock::EngineLock(std::mutex* mutex) : mutex(mutex) {
    if (mutex) mutex->lock();
}

VisionPanel::EngineLock::~EngineLock() {
    if (mutex) mutex->unlock();
}

// ---------------------------------------------------------------------------
// Construction / teardown
// ---------------------------------------------------------------------------
VisionPanel::VisionPanel(QWidget* parent) : QWidget(parent) {
    buildUi();
    startTimer();
    updateChrome();
    updateStats();
    updateDetails();
    setStatus(i18n::tr("视觉工作台就绪：本地采集 / UIA / OCR，不联网、不注入输入。实时画面默认关闭。", "Vision workbench ready: local capture, UIA and OCR. No network access, no input injection. Live view is off by default."));
}

VisionPanel::~VisionPanel() {
    stopWorker();
    m_live.store(false);
    if (m_timer) m_timer->stop();
    if (m_ownedEngine) {
        m_ownedEngine->shutdown();
        m_engine = nullptr;
        m_ownedEngine.reset();
    }
}

// ---------------------------------------------------------------------------
// Engine wiring
// ---------------------------------------------------------------------------
void VisionPanel::attachEngine(pc::VisionEngine* engine) {
    if (m_live.load()) stopLive();
    if (m_engine == engine) return;
    if (m_ownedEngine) {
        m_ownedEngine->shutdown();
        m_ownedEngine.reset();
    }
    m_engine = engine;
    m_engineError.clear();
    updateChrome();
    updateStats();
    setStatus(engine ? i18n::tr("已附着宿主视觉引擎。", "Attached to the host vision engine.") : i18n::tr("已断开视觉引擎。", "Detached from the vision engine."));
}

void VisionPanel::setEngineMutex(std::mutex* mutex) {
    if (m_live.load()) stopLive();
    m_engineMutex = mutex;
}

bool VisionPanel::initializeEngine(const pc::VisionConfig& config, QString* error) {
    if (m_live.load()) stopLive();
    if (!m_engine) {
        m_ownedEngine = std::make_unique<pc::VisionEngine>();
        m_engine = m_ownedEngine.get();
    }
    if (m_engine->ready()) {
        updateChrome();
        return true;
    }
    if (!m_engine->initialize(config)) {
        const QString message = i18n::tr("视觉引擎初始化失败（本地采集 / UIA / OCR 不可用？）", "Vision engine failed to initialise (is local capture / UIA / OCR available?)");
        m_engineError = message;
        if (error) *error = message;
        setStatus(message);
        updateChrome();
        return false;
    }
    m_engineError.clear();
    setStatus(i18n::tr("视觉引擎已就绪（本地）。", "Vision engine ready (local)."));
    updateChrome();
    updateStats();
    return true;
}

bool VisionPanel::initializeEngineFromConfig(QString* error) {
    pc::Config config;
    config.loadDefault();
    return initializeEngine(config.vision(), error);
}

void VisionPanel::shutdownEngine() {
    stopLive();
    if (m_engine) m_engine->shutdown();
    if (m_ownedEngine) m_ownedEngine.reset();
    m_engine = nullptr;
    m_engineError.clear();
    m_pendingSnapshot.reset();
    m_displayedSnapshot.reset();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pendingSnapshot.reset();
        m_displayedSnapshot.reset();
        m_pendingError.clear();
        ++m_pendingSeq;
        m_displayedSeq = m_pendingSeq;
    }
    m_pixmap = QPixmap();
    m_pixmapSeq = 0;
    m_viewInitialized = false;
    m_selectedElementId = -1;
    m_selectedOcrLine = -1;
    m_hoverElementId = -1;
    m_hoverOcrLine = -1;
    m_groundResult = pc::GroundResult{};
    m_groundSeq = 0;
    m_pointer = PreviewPointer{};
    updateChrome();
    updateStats();
    updateDetails();
    updateGroundingList();
    if (m_canvas) m_canvas->update();
    setStatus(i18n::tr("视觉引擎已关闭。", "Vision engine closed."));
}

bool VisionPanel::engineReady() const {
    return m_engine != nullptr && m_engine->ready();
}

// ---------------------------------------------------------------------------
// Preview data
// ---------------------------------------------------------------------------
std::shared_ptr<const pc::Snapshot> VisionPanel::currentSnapshot() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_pendingSnapshot) return m_pendingSnapshot;
    return m_displayedSnapshot;
}

PreviewPointer VisionPanel::lastPointer() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_pointer;
}

void VisionPanel::setPreviewSnapshot(const pc::Snapshot& snapshot) {
    auto copy = std::make_shared<const pc::Snapshot>(snapshot);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pendingSnapshot = std::move(copy);
        m_pendingError.clear();
        ++m_pendingSeq;
    }
    if (!m_viewInitialized) fitView();
    tickUi();
}

void VisionPanel::clearPreview() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pendingSnapshot.reset();
        m_displayedSnapshot.reset();
        m_pendingError.clear();
        ++m_pendingSeq;
        m_displayedSeq = m_pendingSeq;
    }
    m_pixmap = QPixmap();
    m_pixmapSeq = 0;
    m_viewInitialized = false;
    m_selectedElementId = -1;
    m_selectedOcrLine = -1;
    m_hoverElementId = -1;
    m_hoverOcrLine = -1;
    m_groundResult = pc::GroundResult{};
    m_groundSeq = 0;
    m_pointer = PreviewPointer{};
    updateDetails();
    updateGroundingList();
    updateStats();
    updateChrome();
    if (m_canvas) m_canvas->update();
}

// ---------------------------------------------------------------------------
// Agent action marker
// ---------------------------------------------------------------------------
void VisionPanel::setActionMarker(pc::PointI screen, const QString& method) {
    m_actionMarkerValid = true;
    m_actionMarkerScreen = screen;
    m_actionMarkerMethod = method.trimmed();
    m_actionMarkerAtMs = QDateTime::currentMSecsSinceEpoch();
    if (m_canvas) m_canvas->update();
}

void VisionPanel::clearActionMarker() {
    m_actionMarkerValid = false;
    m_actionMarkerMethod.clear();
    m_actionMarkerAtMs = 0;
    if (m_canvas) m_canvas->update();
}

// ---------------------------------------------------------------------------
// Live perception
// ---------------------------------------------------------------------------
void VisionPanel::startLive(int intervalMs) {
    if (m_live.load()) return;
    if (!m_engine) {
        QString error;
        if (!initializeEngineFromConfig(&error)) {
            setStatus(error);
            return;
        }
    }
    if (!m_engine->ready()) {
        QString error;
        if (!initializeEngineFromConfig(&error)) {
            setStatus(error);
            return;
        }
    }
    stopWorker();
    m_intervalMs = intervalMs > 0 ? intervalMs : 400;
    m_workerStop.store(false);
    m_live.store(true);
    m_worker = std::thread([this] { workerLoop(); });
    updateChrome();
    setStatus(i18n::tr("实时画面已启用：每 %1 ms 本地采集一次（不联网）。", "Live view enabled: capturing locally every %1 ms (no network).").arg(m_intervalMs));
}

void VisionPanel::stopLive() {
    if (!m_live.load() && !m_workerRunning.load()) {
        updateChrome();
        return;
    }
    m_workerStop.store(true);
    if (m_worker.joinable()) m_worker.join();
    m_live.store(false);
    m_workerRunning.store(false);
    updateChrome();
    setStatus(i18n::tr("实时画面已停止（保留最后一帧，可静态查看）。", "Live view stopped (the last frame is kept for static inspection)."));
}

void VisionPanel::stopWorker() {
    m_workerStop.store(true);
    if (m_worker.joinable()) m_worker.join();
    m_workerRunning.store(false);
}

void VisionPanel::workerLoop() {
    m_workerRunning.store(true);
    while (!m_workerStop.load()) {
        std::shared_ptr<const pc::Snapshot> snapshot;
        std::string error;

        {
            EngineLock lock(m_engineMutex);
            pc::VisionEngine* engine = m_engine;
            if (engine == nullptr || !engine->ready()) {
                error = i18n::tr("视觉引擎未就绪", "Vision engine not ready").toStdString();
            } else {
                const pc::VisionConfig& config = engine->config();
                pc::PerceiveOptions options;
                options.wantFrame = true;
                options.wantUia = config.enableUia;
                options.wantCv = config.enableCv;
                options.wantOcr = config.enableOcr;
                pc::Snapshot fresh = engine->perceive(options);
                snapshot = std::make_shared<const pc::Snapshot>(std::move(fresh));
            }
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_workerStop.load()) break;
            m_pendingSnapshot = snapshot;
            m_pendingError = error;
            ++m_pendingSeq;
        }

        const int stepMs = 25;
        for (int slept = 0; slept < m_intervalMs && !m_workerStop.load(); slept += stepMs) {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min(stepMs, m_intervalMs - slept)));
        }
    }
    m_workerRunning.store(false);
}

void VisionPanel::refreshNow(bool quick) {
    if (m_live.load()) {
        setStatus(i18n::tr("实时画面运行中：请先停止实时画面，或等待下一帧。", "Live view is running. Stop it first, or wait for the next frame."));
        return;
    }
    if (!m_engine) {
        QString error;
        if (!initializeEngineFromConfig(&error)) {
            setStatus(error);
            return;
        }
    }
    if (!m_engine->ready()) {
        QString error;
        if (!initializeEngineFromConfig(&error)) {
            setStatus(error);
            return;
        }
    }
    pc::Snapshot fresh;
    {
        EngineLock lock(m_engineMutex);
        fresh = quick ? m_engine->perceiveQuick() : m_engine->perceive({});
    }
    auto copy = std::make_shared<const pc::Snapshot>(std::move(fresh));
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pendingSnapshot = std::move(copy);
        m_pendingError.clear();
        ++m_pendingSeq;
    }
    setStatus(quick ? i18n::tr("单次感知完成（快速模式）。", "Single perception pass complete (fast mode).") : i18n::tr("单次感知完成。", "Single perception pass complete."));
    tickUi();
}

// ---------------------------------------------------------------------------
// Overlays / view
// ---------------------------------------------------------------------------
void VisionPanel::setOverlays(bool uia, bool cv, bool ocr, bool grounding, bool labels, bool crosshair) {
    m_overlayUia = uia;
    m_overlayCv = cv;
    m_overlayOcr = ocr;
    m_overlayGrounding = grounding;
    m_overlayLabels = labels;
    m_overlayCrosshair = crosshair;
    const QSignalBlocker blockUia(m_uiaBox);
    const QSignalBlocker blockCv(m_cvBox);
    const QSignalBlocker blockOcr(m_ocrBox);
    const QSignalBlocker blockGround(m_groundBox);
    const QSignalBlocker blockLabels(m_labelsBox);
    const QSignalBlocker blockCross(m_crosshairBox);
    if (m_uiaBox) m_uiaBox->setChecked(uia);
    if (m_cvBox) m_cvBox->setChecked(cv);
    if (m_ocrBox) m_ocrBox->setChecked(ocr);
    if (m_groundBox) m_groundBox->setChecked(grounding);
    if (m_labelsBox) m_labelsBox->setChecked(labels);
    if (m_crosshairBox) m_crosshairBox->setChecked(crosshair);
    if (m_canvas) m_canvas->update();
}

void VisionPanel::fitView() {
    m_canvasSize = m_canvas ? m_canvas->size() : m_canvasSize;
    const int cw = m_canvasSize.width();
    const int ch = m_canvasSize.height();
    auto snapshot = currentSnapshot();
    if (!snapshot || snapshot->frame.empty() || cw <= 0 || ch <= 0) {
        m_viewInitialized = false;
        return;
    }
    const float fw = static_cast<float>(snapshot->frame.width());
    const float fh = static_cast<float>(snapshot->frame.height());
    const float zoom = std::min((static_cast<float>(cw) - 24.0f) / fw, (static_cast<float>(ch) - 24.0f) / fh);
    m_zoom = std::clamp(zoom, kMinZoom, kMaxZoom);
    m_pan = QPointF((static_cast<float>(cw) - fw * m_zoom) / 2.0f,
                    (static_cast<float>(ch) - fh * m_zoom) / 2.0f);
    m_viewInitialized = true;
    updateChrome();
    if (m_canvas) m_canvas->update();
}

void VisionPanel::resetZoom() {
    m_canvasSize = m_canvas ? m_canvas->size() : m_canvasSize;
    auto snapshot = currentSnapshot();
    if (!snapshot || snapshot->frame.empty() || m_canvasSize.width() <= 0) {
        m_zoom = 1.0f;
        m_pan = QPointF(0, 0);
        updateChrome();
        return;
    }
    const float fw = static_cast<float>(snapshot->frame.width());
    const float fh = static_cast<float>(snapshot->frame.height());
    m_zoom = 1.0f;
    m_pan = QPointF((static_cast<float>(m_canvasSize.width()) - fw) / 2.0f,
                    (static_cast<float>(m_canvasSize.height()) - fh) / 2.0f);
    m_viewInitialized = true;
    updateChrome();
    if (m_canvas) m_canvas->update();
}

// ---------------------------------------------------------------------------
// Selection
// ---------------------------------------------------------------------------
void VisionPanel::selectElement(int id) {
    applySelection(id, -1, false);
}

void VisionPanel::selectOcrLine(int line) {
    applySelection(-1, line, false);
}

void VisionPanel::focusElement(int id) {
    auto snapshot = currentSnapshot();
    if (!snapshot) return;
    if (const pc::Element* element = snapshot->element(id)) {
        panToRect(element->bounds);
    }
}

void VisionPanel::clearSelection() {
    applySelection(-1, -1, false);
}

QString VisionPanel::selectionDetails() const {
    std::shared_ptr<const pc::Snapshot> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        snapshot = m_displayedSnapshot ? m_displayedSnapshot : m_pendingSnapshot;
    }
    if (!snapshot) {
        return i18n::tr("暂无快照。\n\n点击「初始化引擎」+「启用实时画面」开始本地感知，\n或由宿主调用 setPreviewSnapshot() 注入离线快照。", "No snapshot yet.\n\nClick “Initialize engine” and “Enable live view” to start local perception,\nor have the host push an offline snapshot with setPreviewSnapshot().");
    }
    if (m_selectedElementId >= 0) {
        if (const pc::Element* element = snapshot->element(m_selectedElementId)) {
            return elementDetails(*snapshot, *element);
        }
    }
    if (m_selectedOcrLine >= 0) {
        return ocrLineDetails(*snapshot, m_selectedOcrLine);
    }
    return i18n::tr("在画面中点击一个元素或 OCR 文本行查看详情。\n\n"
        "滚轮缩放 · 拖动平移 · F5 立即感知 · F7 切换叠加层\n"
        "右侧「Grounding 定位」可离线运行本地 resolver。", "Click an element or an OCR line on the canvas to inspect it.\n\nWheel to zoom · drag to pan · F5 to perceive now · F7 to toggle overlays\nThe Grounding resolver on the right runs entirely offline.");
}

void VisionPanel::applySelection(int elementId, int ocrLine, bool notify) {
    m_selectedElementId = elementId;
    m_selectedOcrLine = ocrLine;
    updateDetails();
    if (m_canvas) m_canvas->update();

    if (!notify) return;
    auto snapshot = currentSnapshot();
    if (!snapshot) return;
    if (elementId >= 0) {
        if (const pc::Element* element = snapshot->element(elementId)) {
            if (m_selectionCallback) m_selectionCallback(*snapshot, *element);
        }
    } else if (ocrLine >= 0 && ocrLine < static_cast<int>(snapshot->ocrLines.size())) {
        if (m_ocrSelectionCallback) m_ocrSelectionCallback(*snapshot, ocrLine);
    }
}

// ---------------------------------------------------------------------------
// Grounding playground
// ---------------------------------------------------------------------------
void VisionPanel::runGrounding(const QString& query) {
    const QString trimmed = query.trimmed();
    if (trimmed.isEmpty()) {
        setStatus(i18n::tr("请输入定位描述，例如「保存按钮」「用户名输入框」。", "Describe what to find, for example “Save button” or “Username field”."));
        return;
    }
    auto snapshot = currentSnapshot();
    if (!snapshot) {
        setStatus(i18n::tr("暂无快照，无法定位。请先启用实时画面或注入离线快照。", "No snapshot to ground against. Enable live view or push an offline snapshot first."));
        return;
    }

    pc::GroundOptions options;
    options.maxResults = 10;
    options.minScore = 0.18f;
    options.includeOcr = m_overlayOcr;
    options.includeCv = m_overlayCv;

    pc::GroundResult result;
    if (m_engine) {
        EngineLock lock(m_engineMutex);
        result = m_engine->resolver().ground(*snapshot, trimmed.toStdString(), options);
    } else {
        pc::Resolver resolver;
        result = resolver.ground(*snapshot, trimmed.toStdString(), options);
    }

    m_groundResult = result;
    m_groundSeq = snapshot->screenSeq;
    updateGroundingList();
    if (m_canvas) m_canvas->update();

    if (!m_groundResult.candidates.empty()) {
        setStatus(i18n::tr("定位「%1」：%2 个候选，最佳 #%3（score %4）。", "Grounding “%1”: %2 candidates, best #%3 (score %4).")
                      .arg(trimmed)
                      .arg(static_cast<int>(m_groundResult.candidates.size()))
                      .arg(m_groundResult.best.element.id)
                      .arg(static_cast<double>(m_groundResult.best.score), 0, 'f', 2));
    } else {
        setStatus(i18n::tr("定位「%1」：未找到候选（可尝试缩短描述或放宽 minScore）。", "Grounding “%1”: no candidates (try a shorter description or a lower minScore).").arg(trimmed));
    }
}

// ---------------------------------------------------------------------------
// Consumer hooks
// ---------------------------------------------------------------------------
void VisionPanel::setSelectionCallback(std::function<void(const pc::Snapshot&, const pc::Element&)> callback) {
    m_selectionCallback = std::move(callback);
}

void VisionPanel::setOcrSelectionCallback(std::function<void(const pc::Snapshot&, int)> callback) {
    m_ocrSelectionCallback = std::move(callback);
}

void VisionPanel::setPointerCallback(std::function<void(const PreviewPointer&)> callback) {
    m_pointerCallback = std::move(callback);
}

// ---------------------------------------------------------------------------
// UI construction
// ---------------------------------------------------------------------------
void VisionPanel::buildUi() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(6);

    auto* toolbar = new QHBoxLayout();
    toolbar->setSpacing(6);
    m_liveButton = new QPushButton(i18n::tr("启用实时画面", "Enable live view"), this);
    m_refreshButton = new QPushButton(i18n::tr("立即感知", "Perceive now"), this);
    m_initButton = new QPushButton(i18n::tr("初始化引擎", "Initialize engine"), this);
    m_fitButton = new QPushButton(QStringLiteral("Fit"), this);
    m_zoomLabel = new QLabel(i18n::tr("缩放 100%", "Zoom 100%"), this);
    m_zoomLabel->setMinimumWidth(78);
    m_engineLabel = new QLabel(i18n::tr("引擎: 未连接", "Engine: not connected"), this);
    m_engineLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    toolbar->addWidget(m_liveButton);
    toolbar->addWidget(m_refreshButton);
    toolbar->addWidget(m_initButton);
    toolbar->addWidget(m_fitButton);
    toolbar->addWidget(m_zoomLabel);
    toolbar->addStretch(1);
    toolbar->addWidget(m_engineLabel);
    root->addLayout(toolbar);

    auto* overlayRow = new QHBoxLayout();
    overlayRow->setSpacing(8);
    m_uiaBox = new QCheckBox(QStringLiteral("UIA"), this);
    m_cvBox = new QCheckBox(QStringLiteral("CV"), this);
    m_ocrBox = new QCheckBox(QStringLiteral("OCR"), this);
    m_groundBox = new QCheckBox(i18n::tr("候选", "Candidates"), this);
    m_labelsBox = new QCheckBox(i18n::tr("标签", "Labels"), this);
    m_crosshairBox = new QCheckBox(i18n::tr("准星", "Crosshair"), this);
    for (QCheckBox* box : {m_uiaBox, m_cvBox, m_ocrBox, m_groundBox, m_labelsBox, m_crosshairBox}) {
        box->setChecked(true);
        overlayRow->addWidget(box);
    }
    overlayRow->addStretch(1);
    m_saveButton = new QPushButton(i18n::tr("保存预览 PNG", "Save preview PNG"), this);
    overlayRow->addWidget(m_saveButton);
    root->addLayout(overlayRow);

    auto* splitter = new QSplitter(Qt::Horizontal, this);
    m_canvas = new PreviewCanvas(this);
    splitter->addWidget(m_canvas);

    auto* side = new QWidget(splitter);
    auto* sideLayout = new QVBoxLayout(side);
    sideLayout->setContentsMargins(4, 0, 0, 0);
    sideLayout->setSpacing(8);

    auto* detailsGroup = new QGroupBox(i18n::tr("选中详情", "Selection details"), side);
    auto* detailsLayout = new QVBoxLayout(detailsGroup);
    detailsLayout->setContentsMargins(6, 6, 6, 6);
    m_details = new QPlainTextEdit(detailsGroup);
    m_details->setReadOnly(true);
    m_details->setFont(monoFont(9));
    m_details->setMinimumHeight(160);
    m_details->setPlaceholderText(i18n::tr("在画面中点击一个元素 / OCR 文本行", "Click an element or an OCR line on the canvas"));
    detailsLayout->addWidget(m_details);
    sideLayout->addWidget(detailsGroup, 2);

    auto* groundGroup = new QGroupBox(i18n::tr("Grounding 定位（离线可用）", "Grounding (works offline)"), side);
    auto* groundLayout = new QVBoxLayout(groundGroup);
    groundLayout->setContentsMargins(6, 6, 6, 6);
    groundLayout->setSpacing(4);
    auto* groundRow = new QHBoxLayout();
    m_groundQuery = new QLineEdit(groundGroup);
    m_groundQuery->setPlaceholderText(i18n::tr("例如：保存按钮 / 用户名输入框", "e.g. Save button / Username field"));
    auto* groundButton = new QPushButton(i18n::tr("定位", "Ground"), groundGroup);
    groundRow->addWidget(m_groundQuery, 1);
    groundRow->addWidget(groundButton);
    groundLayout->addLayout(groundRow);
    m_groundList = new QListWidget(groundGroup);
    m_groundList->setFont(monoFont(8.5));
    m_groundList->setMinimumHeight(104);
    groundLayout->addWidget(m_groundList, 1);
    sideLayout->addWidget(groundGroup, 1);

    auto* statsGroup = new QGroupBox(i18n::tr("引擎 / 统计", "Engine / statistics"), side);
    auto* statsLayout = new QVBoxLayout(statsGroup);
    statsLayout->setContentsMargins(6, 6, 6, 6);
    m_statsLabel = new QLabel(statsGroup);
    m_statsLabel->setFont(monoFont(8.5));
    m_statsLabel->setWordWrap(true);
    m_statsLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_statsLabel->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    statsLayout->addWidget(m_statsLabel);
    sideLayout->addWidget(statsGroup, 0);

    splitter->addWidget(side);
    splitter->setStretchFactor(0, 1);
    splitter->setStretchFactor(1, 0);
    splitter->setSizes({880, 360});
    side->setMinimumWidth(320);
    side->setMaximumWidth(560);
    root->addWidget(splitter, 1);

    m_statusLabel = new QLabel(this);
    m_statusLabel->setWordWrap(true);
    m_statusLabel->setStyleSheet(QStringLiteral("color:#475569;"));
    root->addWidget(m_statusLabel);

    connect(m_liveButton, &QPushButton::clicked, this, [this] {
        if (m_live.load()) {
            stopLive();
        } else {
            startLive();
        }
    });
    connect(m_refreshButton, &QPushButton::clicked, this, [this] { refreshNow(false); });
    connect(m_initButton, &QPushButton::clicked, this, [this] {
        stopLive();
        if (m_engine && m_engine->ready()) shutdownEngine();
        QString error;
        if (!initializeEngineFromConfig(&error)) {
            setStatus(error);
        } else {
            setStatus(i18n::tr("视觉引擎已就绪（本地采集 / UIA / OCR）。", "Vision engine ready (local capture, UIA and OCR)."));
        }
    });
    connect(m_fitButton, &QPushButton::clicked, this, [this] { fitView(); });
    connect(m_saveButton, &QPushButton::clicked, this, [this] {
        if (m_pixmap.isNull()) {
            setStatus(i18n::tr("暂无预览图：先启用实时画面或注入离线快照。", "No preview image yet: enable live view or push an offline snapshot."));
            return;
        }
        const QString stamp = QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"));
        const QString suggested = QDir::currentPath() + QStringLiteral("/UserData/qt_vision_%1.png").arg(stamp);
        const QString path = QFileDialog::getSaveFileName(this, i18n::tr("保存预览 PNG", "Save preview PNG"), suggested,
                                                          i18n::tr("PNG 图片 (*.png)", "PNG image (*.png)"));
        if (path.isEmpty()) return;
        if (m_pixmap.save(path, "PNG")) {
            setStatus(i18n::tr("已保存: ", "Saved: ") + path);
        } else {
            setStatus(i18n::tr("保存失败: ", "Save failed: ") + path);
        }
    });

    auto bindOverlay = [this](QCheckBox* box, bool VisionPanel::*flag) {
        connect(box, &QCheckBox::toggled, this, [this, flag](bool checked) {
            this->*flag = checked;
            if (m_canvas) m_canvas->update();
        });
    };
    bindOverlay(m_uiaBox, &VisionPanel::m_overlayUia);
    bindOverlay(m_cvBox, &VisionPanel::m_overlayCv);
    bindOverlay(m_ocrBox, &VisionPanel::m_overlayOcr);
    bindOverlay(m_groundBox, &VisionPanel::m_overlayGrounding);
    bindOverlay(m_labelsBox, &VisionPanel::m_overlayLabels);
    bindOverlay(m_crosshairBox, &VisionPanel::m_overlayCrosshair);

    connect(m_groundQuery, &QLineEdit::returnPressed, this, [this] { runGrounding(m_groundQuery->text()); });
    connect(groundButton, &QPushButton::clicked, this, [this] { runGrounding(m_groundQuery->text()); });
    connect(m_groundList, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) {
        if (item == nullptr) return;
        bool ok = false;
        const int id = item->data(Qt::UserRole).toInt(&ok);
        if (ok && id >= 0) {
            applySelection(id, -1, true);
            focusElement(id);
        }
    });

    auto* refreshShortcut = new QShortcut(QKeySequence(QStringLiteral("F5")), this);
    connect(refreshShortcut, &QShortcut::activated, this, [this] { refreshNow(false); });
    auto* overlaysShortcut = new QShortcut(QKeySequence(QStringLiteral("F7")), this);
    connect(overlaysShortcut, &QShortcut::activated, this, [this] {
        setOverlays(!m_overlayUia, m_overlayCv, m_overlayOcr, m_overlayGrounding, m_overlayLabels, m_overlayCrosshair);
    });

    updateGroundingList();
}

void VisionPanel::startTimer() {
    m_timer = new QTimer(this);
    m_timer->setInterval(150);
    connect(m_timer, &QTimer::timeout, this, [this] { tickUi(); });
    m_timer->start();
}

// ---------------------------------------------------------------------------
// GUI polling
// ---------------------------------------------------------------------------
void VisionPanel::tickUi() {
    takePendingSnapshot();
    updateStats();
    updateChrome();
}

void VisionPanel::takePendingSnapshot() {
    std::shared_ptr<const pc::Snapshot> snapshot;
    std::string error;
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        snapshot = m_pendingSnapshot;
        error = m_pendingError;
        seq = m_pendingSeq;
    }

    if (!error.empty()) {
        const QString message = i18n::tr("感知失败: ", "Perception failed: ") + QString::fromStdString(error);
        if (m_engineError != message) {
            m_engineError = message;
            setStatus(message);
        }
    }

    if (!snapshot || seq == m_displayedSeq) return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_displayedSnapshot = snapshot;
        m_displayedSeq = seq;
    }

    const double now = nowMs();
    if (m_live.load() && m_lastFrameAtMs > 0.0) {
        const double instantFps = 1000.0 / std::max(1.0, now - m_lastFrameAtMs);
        m_fps = m_fps <= 0.0 ? instantFps : (m_fps * 0.8 + instantFps * 0.2);
    }
    m_lastFrameAtMs = now;
    ++m_frameCounter;

    if (!m_viewInitialized) fitView();

    if (m_pixmapSeq == snapshot->screenSeq + 1) m_pixmapSeq = 0;  // force pixmap rebuild (same seq replay)

    if (m_selectedElementId >= 0 && snapshot->element(m_selectedElementId) == nullptr) m_selectedElementId = -1;
    if (m_selectedOcrLine >= static_cast<int>(snapshot->ocrLines.size())) m_selectedOcrLine = -1;
    if (m_hoverElementId >= 0 && snapshot->element(m_hoverElementId) == nullptr) m_hoverElementId = -1;
    if (m_hoverOcrLine >= static_cast<int>(snapshot->ocrLines.size())) m_hoverOcrLine = -1;
    if (m_groundSeq != snapshot->screenSeq) {
        m_groundResult = pc::GroundResult{};
        m_groundSeq = 0;
        updateGroundingList();
    }

    updateDetails();
    if (m_canvas) m_canvas->update();
}

// ---------------------------------------------------------------------------
// Stats / details / status
// ---------------------------------------------------------------------------
void VisionPanel::updateStats() {
    if (m_statsLabel == nullptr) return;
    QStringList rows;
    bool ready = false;
    pc::EngineStats stats;
    if (m_engine != nullptr) {
        ready = m_engine->ready();
        if (ready && !m_live.load()) {
            EngineLock lock(m_engineMutex);
            stats = m_engine->stats();
        }
        if (m_engine->ready()) {
            EngineLock lock(m_engineMutex);
            stats = m_engine->stats();
        }
    }
    rows << (ready ? i18n::tr("引擎: 就绪", "Engine: ready")
                   : (m_engine ? i18n::tr("引擎: 已附着（未初始化）", "Engine: attached (not initialised)") : i18n::tr("引擎: 未连接", "Engine: not connected")));
    if (ready) {
        rows << i18n::tr("本地: 采集 %1 · UIA %2 · OCR %3", "Local: capture %1 · UIA %2 · OCR %3")
                    .arg(stats.captureBackend.empty() ? QStringLiteral("?") : QString::fromStdString(stats.captureBackend))
                    .arg(stats.uiaAvailable ? i18n::tr("可用", "available") : i18n::tr("不可用", "unavailable"))
                    .arg(stats.ocrAvailable
                             ? (stats.ocrBackend.empty() ? i18n::tr("可用", "available")
                                                         : QString::fromStdString(stats.ocrBackend))
                             : i18n::tr("不可用", "unavailable"));
        rows << i18n::tr("快照 %1 · 动作 %2 · 校验 %3/%4", "Snapshots %1 · Actions %2 · Verified %3/%4")
                    .arg(static_cast<qulonglong>(stats.snapshots))
                    .arg(static_cast<qulonglong>(stats.actions))
                    .arg(static_cast<qulonglong>(stats.verifiedOk))
                    .arg(static_cast<qulonglong>(stats.verifiedFail));
        rows << i18n::tr("均值: 感知 %1ms · 采集 %2 · UIA %3 · CV %4 · OCR %5", "Average: perceive %1 ms · capture %2 · UIA %3 · CV %4 · OCR %5")
                    .arg(stats.avgPerceiveMs, 0, 'f', 1)
                    .arg(stats.avgCaptureMs, 0, 'f', 1)
                    .arg(stats.avgUiaMs, 0, 'f', 1)
                    .arg(stats.avgCvMs, 0, 'f', 1)
                    .arg(stats.avgOcrMs, 0, 'f', 1);
    }

    std::shared_ptr<const pc::Snapshot> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        snapshot = m_displayedSnapshot;
    }
    if (snapshot) {
        rows << i18n::tr("当前帧: %1×%2 · 快照 #%3 · 元素 %4 · OCR 行 %5", "Frame: %1×%2 · snapshot #%3 · elements %4 · OCR lines %5")
                    .arg(snapshot->frame.width())
                    .arg(snapshot->frame.height())
                    .arg(static_cast<qulonglong>(snapshot->screenSeq))
                    .arg(static_cast<int>(snapshot->elements.size()))
                    .arg(static_cast<int>(snapshot->ocrLines.size()));
        if (!snapshot->foregroundTitle.empty()) {
            rows << i18n::tr("前台: %1", "Foreground: %1").arg(truncateText(QString::fromStdString(snapshot->foregroundTitle), 40));
        }
        rows << i18n::tr("耗时: 采集 %1 · UIA %2 · CV %3 · OCR %4 · 合计 %5 ms", "Timing: capture %1 · UIA %2 · CV %3 · OCR %4 · total %5 ms")
                    .arg(snapshot->captureMs, 0, 'f', 1)
                    .arg(snapshot->uiaMs, 0, 'f', 1)
                    .arg(snapshot->cvMs, 0, 'f', 1)
                    .arg(snapshot->ocrMs, 0, 'f', 1)
                    .arg(snapshot->totalMs, 0, 'f', 1);
    }
    rows << i18n::tr("面板: %1 · FPS %2 · 帧龄 %3 ms · 缩放 %4%", "Panel: %1 · %2 fps · frame age %3 ms · zoom %4%")
                .arg(m_live.load() ? i18n::tr("实时", "live") : i18n::tr("暂停", "paused"))
                .arg(m_fps, 0, 'f', 1)
                .arg(m_lastFrameAtMs > 0.0 ? nowMs() - m_lastFrameAtMs : 0.0, 0, 'f', 0)
                .arg(qRound(m_zoom * 100.0f));
    if (!m_engineError.isEmpty()) rows << QStringLiteral("⚠ %1").arg(m_engineError);
    m_statsLabel->setText(rows.join(QLatin1Char('\n')));
}

void VisionPanel::updateDetails() {
    if (m_details == nullptr) return;
    m_details->setPlainText(selectionDetails());
}

void VisionPanel::updateGroundingList() {
    if (m_groundList == nullptr) return;
    m_groundList->clear();
    if (m_groundResult.candidates.empty()) {
        auto* item = new QListWidgetItem(i18n::tr("（尚未定位）", "(not grounded yet)"), m_groundList);
        item->setFlags(Qt::NoItemFlags);
        item->setData(Qt::UserRole, -1);
        return;
    }
    int rank = 1;
    for (const pc::Candidate& candidate : m_groundResult.candidates) {
        if (rank > 30) break;
        QString text = QStringLiteral("G%1 %2  #%3 %4")
                           .arg(rank)
                           .arg(static_cast<double>(candidate.score), 0, 'f', 2)
                           .arg(candidate.element.id)
                           .arg(QString::fromUtf8(roleName(candidate.element.role)));
        const QString label = truncateText(QString::fromStdString(candidate.element.text.empty()
                                                                        ? candidate.element.value
                                                                        : candidate.element.text),
                                           24);
        if (!label.isEmpty()) text += QLatin1Char(' ') + label;
        auto* item = new QListWidgetItem(text, m_groundList);
        item->setData(Qt::UserRole, candidate.element.id);
        item->setToolTip(QString::fromStdString(candidate.reason));
        ++rank;
    }
    if (!m_groundResult.found) {
        auto* note = new QListWidgetItem(i18n::tr("（未命中，仅显示低分候选）", "(no match - showing low-score candidates only)"), m_groundList);
        note->setFlags(Qt::NoItemFlags);
        note->setData(Qt::UserRole, -1);
    }
}

void VisionPanel::updateChrome() {
    if (m_liveButton != nullptr) m_liveButton->setText(m_live.load() ? i18n::tr("停止实时画面", "Stop live view") : i18n::tr("启用实时画面", "Enable live view"));
    const bool ready = engineReady();
    if (m_refreshButton) m_refreshButton->setEnabled(!m_live.load());
    if (m_initButton) m_initButton->setText(ready ? i18n::tr("重启引擎", "Restart engine") : i18n::tr("初始化引擎", "Initialize engine"));
    if (m_zoomLabel) m_zoomLabel->setText(i18n::tr("缩放 %1%", "Zoom %1%").arg(qRound(m_zoom * 100.0f)));
    if (m_engineLabel) {
        const QString engineText = ready ? i18n::tr("引擎: 就绪", "Engine: ready")
                                         : (m_engine ? i18n::tr("引擎: 未初始化", "Engine: not initialised") : i18n::tr("引擎: 未连接", "Engine: not connected"));
        if (m_engineLabel->text() != engineText) m_engineLabel->setText(engineText);
    }
}

void VisionPanel::setStatus(const QString& text) {
    if (m_statusLabel != nullptr) {
        m_statusLabel->setText(text);
        m_statusLabel->setToolTip(text);
    }
}

// ---------------------------------------------------------------------------
// Pixmap conversion
// ---------------------------------------------------------------------------
void VisionPanel::refreshPixmapIfNeeded(const pc::Snapshot& snapshot) {
    const pc::Image& image = snapshot.frame;
    const uint64_t cacheKey = snapshot.screenSeq + 1;
    if (m_pixmapSeq == cacheKey && !m_pixmap.isNull() && m_pixmap.size() == QSize(image.width(), image.height())) return;
    if (image.empty()) {
        m_pixmap = QPixmap();
        m_pixmapSeq = cacheKey;
        return;
    }
    QImage::Format format = QImage::Format_ARGB32;
    switch (image.format()) {
        case pc::PixelFormat::BGRA8: format = QImage::Format_ARGB32; break;
        case pc::PixelFormat::RGBA8: format = QImage::Format_RGBA8888; break;
        case pc::PixelFormat::RGB24: format = QImage::Format_RGB888; break;
        case pc::PixelFormat::GRAY8: format = QImage::Format_Grayscale8; break;
    }
    const QImage view(reinterpret_cast<const uchar*>(image.pixels()), image.width(), image.height(),
                      image.stride(), format);
    m_pixmap = QPixmap::fromImage(view);
    m_pixmapSeq = cacheKey;
}

// ---------------------------------------------------------------------------
// Painting
// ---------------------------------------------------------------------------
void VisionPanel::paintCanvas(QPainter& painter, const QRect& area) {
    painter.fillRect(area, QColor(15, 23, 42));
    painter.setRenderHint(QPainter::Antialiasing, true);

    auto snapshot = currentSnapshot();
    if (!snapshot || snapshot->frame.empty()) {
        const bool hasEngine = engineReady();
        const QString title = hasEngine ? i18n::tr("实时画面已关闭", "Live view is off") : i18n::tr("等待快照", "Waiting for a snapshot");
        const QString body =
            hasEngine ? i18n::tr("实时画面默认关闭以节省资源。\n点击「启用实时画面」开始本地采集（UIA / OCR / CV），\n也可以由宿主 setPreviewSnapshot() 注入离线快照。", "Live view is off by default to save resources.\nClick “Enable live view” to start local capture (UIA / OCR / CV),\nor have the host push an offline snapshot with setPreviewSnapshot().")
                      : i18n::tr("没有可用引擎。\n点击「初始化引擎」启动本地采集 / UIA / OCR，\n或由宿主 attachEngine() 共享引擎；\nsetPreviewSnapshot() 可直接预览离线快照。", "No engine available.\nClick “Initialize engine” to start local capture / UIA / OCR,\nor let the host share one through attachEngine();\nsetPreviewSnapshot() previews an offline snapshot directly.");
        const qreal cardWidth = std::min<qreal>(static_cast<qreal>(area.width()) - 80.0, 560.0);
        const qreal cardHeight = 180.0;
        const QRectF card(area.center().x() - cardWidth / 2.0, area.center().y() - cardHeight / 2.0, cardWidth, cardHeight);
        painter.setPen(QPen(QColor(56, 189, 248), 2.0));
        painter.setBrush(QColor(15, 23, 42, 235));
        painter.drawRoundedRect(card, 12.0, 12.0);

        painter.setFont(monoFont(15.0));
        painter.setPen(QColor(226, 232, 240));
        painter.drawText(QRectF(card.x() + 24.0, card.y() + 22.0, card.width() - 48.0, 32.0),
                         Qt::AlignLeft | Qt::AlignVCenter, title);

        painter.setFont(QFont(QStringLiteral("Microsoft YaHei UI"), 10));
        painter.setPen(QColor(148, 163, 184));
        painter.drawText(QRectF(card.x() + 24.0, card.y() + 62.0, card.width() - 48.0, card.height() - 90.0),
                         Qt::AlignLeft | Qt::TextWordWrap, body);

        painter.setFont(monoFont(9.0));
        painter.setPen(QColor(100, 116, 139));
        painter.drawText(QRect(area.left() + 16, area.bottom() - 28, area.width() - 32, 20),
                         Qt::AlignLeft | Qt::AlignVCenter,
                         i18n::tr("本地视觉 · 不联网 · 不注入输入 · 不含 CAPTCHA", "Local vision · no network · no input injection · no CAPTCHA"));
        return;
    }

    const pc::Image& image = snapshot->frame;
    const int frameWidth = image.width();
    const int frameHeight = image.height();
    if (frameWidth <= 0 || frameHeight <= 0) return;

    const float zoom = effectiveZoom();
    const QRectF imageRect(imageTopLeft(area), QSizeF(frameWidth * zoom, frameHeight * zoom));

    refreshPixmapIfNeeded(*snapshot);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, zoom < 1.0f);
    if (!m_pixmap.isNull()) {
        painter.drawPixmap(imageRect, m_pixmap, QRectF(0.0, 0.0, frameWidth, frameHeight));
    } else {
        painter.fillRect(imageRect, QColor(30, 41, 59));
    }
    painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
    painter.setPen(QPen(QColor(51, 65, 85), 1.0));
    painter.setBrush(Qt::NoBrush);
    painter.drawRect(imageRect.adjusted(-0.5, -0.5, 0.5, 0.5));

    painter.save();
    painter.setClipRect(area);

    const auto mapRect = [&](const pc::RectI& rect) -> QRectF {
        return QRectF(imageRect.left() + rect.x * zoom, imageRect.top() + rect.y * zoom,
                      rect.w * zoom, rect.h * zoom);
    };
    const auto isVisible = [&](const QRectF& rect) -> bool {
        return rect.right() > area.left() && rect.left() < area.right() && rect.bottom() > area.top() &&
               rect.top() < area.bottom();
    };

    struct LabelItem {
        QRectF rect;
        QString text;
        QColor color;
    };
    std::vector<LabelItem> labels;
    std::vector<QRectF> labelRects;

    const QFont labelFont = monoFont(8.5);
    m_drawnUiaBoxes = 0;
    m_drawnCvBoxes = 0;
    if (m_overlayUia || m_overlayCv) {
        painter.setFont(labelFont);
        // CV candidates are a noisy hint layer: a contour pass over a real desktop easily yields
        // hundreds of boxes, and drawing them all produced the "乱框" (stray rectangles) the user
        // saw. Keep only control-sized boxes that UIA did not already describe, and cap the count.
        std::vector<std::pair<pc::RectI, bool>> uiaRects;
        if (m_overlayCv) {
            uiaRects.reserve(snapshot->elements.size());
            for (const pc::Element& element : snapshot->elements) {
                if (element.source == pc::ElementSource::Cv || element.bounds.empty()) continue;
                uiaRects.emplace_back(element.bounds, element.clickable() || element.textInput());
            }
        }
        const auto cvNestedInUia = [&uiaRects](const pc::RectI& box) {
            for (const auto& outer : uiaRects) {
                if (!outer.first.contains(box) || box.area() >= outer.first.area()) continue;
                // A big container (window/pane) says nothing about a small contour inside it, so a
                // copy of an actionable control or a tightly wrapped parent is what counts as noise.
                if (outer.second || outer.first.area() <= box.area() * 6) return true;
            }
            return false;
        };
        const int frameArea = frameWidth * frameHeight;
        int cvDrawn = 0;
        int drawn = 0;
        for (const pc::Element& element : snapshot->elements) {
            if (element.bounds.empty()) continue;
            if (element.source == pc::ElementSource::Ocr) continue;  // rendered from ocrLines
            const bool isCv = element.source == pc::ElementSource::Cv;
            if (isCv && !m_overlayCv) continue;
            if (!isCv && !m_overlayUia) continue;
            if (element.offscreen) continue;
            if (isCv) {
                if (cvDrawn >= 150) continue;
                if (element.bounds.w < 16 || element.bounds.h < 12) continue;
                if (frameArea > 0 && element.bounds.area() > frameArea / 3) continue;
                if (cvNestedInUia(element.bounds)) continue;
            }
            const QRectF rect = mapRect(element.bounds);
            // A stale UIA cache can describe controls that no longer overlap the captured frame;
            // drawing those produced boxes hugging the canvas edge with nothing under them.
            if (element.bounds.right() <= 0 || element.bounds.bottom() <= 0 ||
                element.bounds.x >= frameWidth || element.bounds.y >= frameHeight)
                continue;
            if (!isVisible(rect)) continue;
            if (rect.width() < 1.0 && rect.height() < 1.0) continue;

            const bool selected = element.id == m_selectedElementId;
            const bool hovered = element.id == m_hoverElementId;
            QColor color = isCv ? sourceColor(pc::ElementSource::Cv) : roleColor(element.role);
            if (!element.enabled) color = QColor(color.red(), color.green(), color.blue(), 150);
            if (isCv && !selected && !hovered) color = QColor(color.red(), color.green(), color.blue(), 96);
            painter.setPen(QPen(color, selected ? 3.0 : (isCv ? 1.0 : 1.4), isCv ? Qt::DotLine : Qt::SolidLine));
            painter.setBrush(Qt::NoBrush);
            if (hovered) painter.setBrush(QColor(color.red(), color.green(), color.blue(), 40));
            painter.drawRect(rect);
            if (isCv) {
                ++cvDrawn;
                ++m_drawnCvBoxes;
            } else {
                ++m_drawnUiaBoxes;
            }

            if (selected) {
                painter.setPen(QPen(QColor(255, 255, 255, 230), 2.0));
                painter.setBrush(Qt::NoBrush);
                painter.drawRect(rect.adjusted(-2.0, -2.0, 2.0, 2.0));
            }

            const bool wantLabel = selected || hovered || (m_overlayLabels && !isCv && zoom >= 0.55f);
            if (wantLabel && labels.size() < 160) {
                QString text = QStringLiteral("#%1 %2").arg(element.id).arg(QString::fromUtf8(roleName(element.role)));
                const QString content = QString::fromStdString(element.text.empty() ? element.value : element.text);
                if (!content.isEmpty()) text += QLatin1Char(' ') + truncateText(content, 26);
                if (selected) text.prepend(QStringLiteral("● "));
                const QFontMetricsF metrics(painter.font());
                const qreal width = std::min<qreal>(metrics.horizontalAdvance(text) + 10.0, rect.width() + 160.0);
                QRectF labelRect(rect.left(), rect.top() - metrics.height() - 3.0, width, metrics.height() + 2.0);
                if (labelRect.top() < area.top() + 2.0) labelRect.moveTop(rect.bottom() + 2.0);
                bool overlaps = false;
                for (const QRectF& used : labelRects) {
                    if (used.intersects(labelRect)) {
                        overlaps = true;
                        break;
                    }
                }
                if (!overlaps) {
                    labelRects.push_back(labelRect);
                    labels.push_back({labelRect, text, color});
                }
            }
            if (++drawn >= 3000) break;
        }
    }

    if (m_overlayOcr) {
        painter.setFont(monoFont(8.5));
        int drawn = 0;
        for (size_t index = 0; index < snapshot->ocrLines.size(); ++index) {
            const pc::OcrLine& line = snapshot->ocrLines[index];
            if (line.bounds.empty()) continue;
            const QRectF rect = mapRect(line.bounds);
            if (!isVisible(rect)) continue;
            const bool selected = static_cast<int>(index) == m_selectedOcrLine;
            const bool hovered = static_cast<int>(index) == m_hoverOcrLine;
            const QColor color = sourceColor(pc::ElementSource::Ocr);
            painter.setPen(QPen(color, selected ? 2.6 : 1.0));
            painter.setBrush(Qt::NoBrush);
            if (hovered) painter.setBrush(QColor(color.red(), color.green(), color.blue(), 40));
            painter.drawRect(rect);
            if (selected || hovered) {
                const QString text = truncateText(QString::fromStdString(line.text), 60);
                if (!text.isEmpty()) {
                    const QFontMetricsF metrics(painter.font());
                    QRectF labelRect(rect.left(), rect.top() - metrics.height() - 2.0,
                                     metrics.horizontalAdvance(text) + 8.0, metrics.height() + 1.0);
                    if (labelRect.top() < area.top() + 2.0) labelRect.moveTop(rect.bottom() + 2.0);
                    painter.setPen(Qt::NoPen);
                    painter.setBrush(QColor(15, 23, 42, 225));
                    painter.drawRoundedRect(labelRect, 3.0, 3.0);
                    painter.setPen(QColor(226, 232, 240));
                    painter.drawText(labelRect.adjusted(4.0, 0.0, -3.0, 0.0), Qt::AlignLeft | Qt::AlignVCenter, text);
                }
            }
            if (++drawn >= 400) break;
        }
    }

    if (m_overlayGrounding && m_groundSeq == snapshot->screenSeq && !m_groundResult.candidates.empty()) {
        painter.setFont(monoFont(9.0));
        int rank = 1;
        for (const pc::Candidate& candidate : m_groundResult.candidates) {
            if (rank > 12) break;
            const QRectF rect = mapRect(candidate.element.bounds);
            if (rect.width() < 2.0 || !isVisible(rect)) {
                ++rank;
                continue;
            }
            const QColor red(248, 113, 113);
            painter.setPen(QPen(red, 2.0));
            painter.setBrush(Qt::NoBrush);
            if (rank == 1) painter.setBrush(QColor(248, 113, 113, 45));
            painter.drawRect(rect);
            const QString tag = QStringLiteral("G%1 %2").arg(rank).arg(static_cast<double>(candidate.score), 0, 'f', 2);
            const QFontMetricsF metrics(painter.font());
            QRectF labelRect(rect.left(), rect.bottom() + 2.0, metrics.horizontalAdvance(tag) + 8.0,
                             metrics.height() + 2.0);
            painter.setPen(Qt::NoPen);
            painter.setBrush(QColor(127, 29, 29, 230));
            painter.drawRoundedRect(labelRect, 3.0, 3.0);
            painter.setPen(QColor(254, 226, 226));
            painter.drawText(labelRect.adjusted(4.0, 0.0, -3.0, 0.0), Qt::AlignLeft | Qt::AlignVCenter, tag);
            ++rank;
        }
    }

    for (const LabelItem& label : labels) {
        painter.setPen(QPen(label.color, 1.0));
        painter.setBrush(QColor(15, 23, 42, 220));
        painter.drawRoundedRect(label.rect, 3.0, 3.0);
        painter.setFont(labelFont);
        painter.setPen(QColor(226, 232, 240));
        painter.drawText(label.rect.adjusted(5.0, 0.0, -4.0, 0.0), Qt::AlignLeft | Qt::AlignVCenter, label.text);
    }

    // ---- agent action marker -------------------------------------------
    // Latest successful agent action, drawn independently of hover and of the
    // overlay checkboxes so the operator always sees what the agent just did.
    if (m_actionMarkerValid) {
        const pc::PointI imagePoint(m_actionMarkerScreen.x - snapshot->screenOrigin.x,
                                    m_actionMarkerScreen.y - snapshot->screenOrigin.y);
        const bool markerInside = imagePoint.x >= 0 && imagePoint.y >= 0 && imagePoint.x < frameWidth &&
                                  imagePoint.y < frameHeight;
        if (markerInside) {
            const QPointF center(imageRect.left() + (imagePoint.x + 0.5) * zoom,
                                 imageRect.top() + (imagePoint.y + 0.5) * zoom);
            const QColor blue(59, 130, 246);
            const QColor blueSoft(59, 130, 246, 70);
            painter.setPen(Qt::NoPen);
            painter.setBrush(blueSoft);
            painter.drawEllipse(center, 19.0, 19.0);
            painter.setBrush(Qt::NoBrush);
            painter.setPen(QPen(QColor(255, 255, 255, 210), 1.0));
            painter.drawEllipse(center, 12.5, 12.5);
            painter.setPen(QPen(blue, 2.6));
            painter.drawEllipse(center, 15.0, 15.0);

            // Arrow from the upper-left toward the action point.
            const QPointF from = center + QPointF(-42.0, -42.0);
            const QPointF to = center + QPointF(-12.0, -12.0);
            painter.setPen(QPen(blue, 3.0, Qt::SolidLine, Qt::RoundCap));
            painter.drawLine(from, to);
            const qreal length = std::hypot(to.x() - from.x(), to.y() - from.y());
            if (length > 0.5) {
                const QPointF dir((to.x() - from.x()) / length, (to.y() - from.y()) / length);
                const QPointF normal(-dir.y(), dir.x());
                QPolygonF head;
                head << to << (to - dir * 10.0 + normal * 5.5) << (to - dir * 10.0 - normal * 5.5);
                painter.setPen(Qt::NoPen);
                painter.setBrush(blue);
                painter.drawPolygon(head);
            }

            // Caption badge with the action method and the screen point.
            QString method = m_actionMarkerMethod.trimmed();
            if (method.isEmpty()) method = QStringLiteral("action");
            if (method.size() > 26) method = method.left(25) + QStringLiteral("…");
            const QString caption = i18n::tr("最近动作 · %1 · screen(%2,%3)", "Last action · %1 · screen(%2,%3)")
                                        .arg(method)
                                        .arg(m_actionMarkerScreen.x)
                                        .arg(m_actionMarkerScreen.y);
            painter.setFont(monoFont(9.0));
            const QFontMetricsF metrics(painter.font());
            QRectF badge(center.x() + 22.0, center.y() - metrics.height() - 8.0,
                         metrics.horizontalAdvance(caption) + 16.0, metrics.height() + 9.0);
            if (badge.right() > imageRect.right() - 6.0) badge.moveRight(center.x() - 20.0);
            if (badge.left() < imageRect.left() + 6.0) badge.moveLeft(center.x() + 22.0);
            if (badge.top() < area.top() + 2.0) badge.moveTop(center.y() + 12.0);
            painter.setPen(QPen(QColor(191, 219, 254, 170), 1.0));
            painter.setBrush(QColor(30, 64, 175, 225));
            painter.drawRoundedRect(badge, 4.0, 4.0);
            painter.setPen(QColor(219, 234, 254));
            painter.drawText(badge.adjusted(8.0, 0.0, -6.0, 0.0), Qt::AlignLeft | Qt::AlignVCenter, caption);
        }
    }

    if (m_overlayCrosshair) {
        QPointF crosshair(-1.0, -1.0);
        if (m_pointer.valid) {
            crosshair = QPointF(m_pointer.local);
        } else if (snapshot->cursorVisible) {
            const pc::PointI relative(snapshot->cursor.x - snapshot->screenOrigin.x,
                                      snapshot->cursor.y - snapshot->screenOrigin.y);
            crosshair = QPointF(imageRect.left() + relative.x * zoom, imageRect.top() + relative.y * zoom);
        }
        if (crosshair.x() >= area.left() && crosshair.x() <= area.right() && crosshair.y() >= area.top() &&
            crosshair.y() <= area.bottom()) {
            painter.setPen(QPen(QColor(56, 189, 248, 200), 1.0, Qt::DashLine));
            painter.drawLine(QPointF(area.left(), crosshair.y()), QPointF(area.right(), crosshair.y()));
            painter.drawLine(QPointF(crosshair.x(), area.top()), QPointF(crosshair.x(), area.bottom()));
            painter.setPen(QPen(QColor(255, 255, 255, 200), 1.2));
            painter.setBrush(Qt::NoBrush);
            painter.drawEllipse(crosshair, 6.0, 6.0);
        }
    }

    painter.restore();

    // ---- HUD badges ----
    painter.setFont(monoFont(9.0));
    const auto drawBadge = [&](const QString& text, int anchorX, int anchorY, bool rightAlign, bool bottomAlign) {
        const QFontMetricsF metrics(painter.font());
        const qreal pad = 6.0;
        const qreal width = metrics.horizontalAdvance(text) + pad * 2.0;
        const qreal height = metrics.height() + pad;
        qreal x = anchorX;
        qreal y = anchorY;
        if (rightAlign) x -= width;
        if (bottomAlign) y -= height;
        const QRectF box(x, y, width, height);
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(15, 23, 42, 215));
        painter.drawRoundedRect(box, 4.0, 4.0);
        painter.setPen(QColor(226, 232, 240));
        painter.drawText(box.adjusted(pad, 0.0, -pad, 0.0), Qt::AlignLeft | Qt::AlignVCenter, text);
    };

    const QString topLeft = i18n::tr("缩放 %1% · %2×%3 · 元素 %4 · OCR %5 · 快照 #%6", "Zoom %1% · %2×%3 · elements %4 · OCR %5 · snapshot #%6")
                                .arg(qRound(zoom * 100.0f))
                                .arg(frameWidth)
                                .arg(frameHeight)
                                .arg(static_cast<int>(snapshot->elements.size()))
                                .arg(static_cast<int>(snapshot->ocrLines.size()))
                                .arg(static_cast<qulonglong>(snapshot->screenSeq));
    drawBadge(topLeft, area.left() + 8, area.top() + 8, false, false);

    const QString topRight = m_live.load()
                                 ? i18n::tr("实时 · FPS %1 · 间隔 %2 ms · 本地", "Live · %1 fps · %2 ms interval · local").arg(m_fps, 0, 'f', 1).arg(m_intervalMs)
                                 : i18n::tr("暂停 · 静态预览 · 本地视觉", "Paused · static preview · local vision");
    drawBadge(topRight, area.right() - 8, area.top() + 8, true, false);

    QString bottomLeft;
    if (m_pointer.valid) {
        bottomLeft = i18n::tr("光标 img (%1,%2) · screen (%3,%4)", "Cursor img (%1,%2) · screen (%3,%4)")
                         .arg(m_pointer.image.x)
                         .arg(m_pointer.image.y)
                         .arg(m_pointer.screen.x)
                         .arg(m_pointer.screen.y);
        if (!m_pointer.label.isEmpty()) bottomLeft += QStringLiteral(" · ") + truncateText(m_pointer.label, 32);
    } else {
        bottomLeft = i18n::tr("滚轮缩放 · 拖动平移 · 左键选择 · F5 感知 · F7 叠加开关", "Wheel zoom · drag pan · left click selects · F5 perceive · F7 overlays");
    }
    drawBadge(bottomLeft, area.left() + 8, area.bottom() - 8, false, true);
}

// ---------------------------------------------------------------------------
// Canvas input
// ---------------------------------------------------------------------------
void VisionPanel::canvasMouseMove(const QPoint& pos, Qt::MouseButtons buttons) {
    if (m_dragActive && buttons != Qt::NoButton) {
        const QPoint delta = pos - m_lastDragPos;
        if (delta.x() != 0 || delta.y() != 0) {
            m_pan += QPointF(delta);
            m_lastDragPos = pos;
            m_dragMoved = true;
            if (m_canvas) m_canvas->update();
        }
        return;
    }
    const QRect area = m_canvas ? m_canvas->rect() : QRect();
    updatePointerFromPosition(pos, area.contains(pos));
}

void VisionPanel::canvasMousePress(const QPoint& pos, Qt::MouseButton button) {
    m_dragActive = true;
    m_dragMoved = false;
    m_leftPress = button == Qt::LeftButton;
    m_pressPos = pos;
    m_lastDragPos = pos;
    if (m_canvas) m_canvas->setCursor(Qt::ClosedHandCursor);
}

void VisionPanel::canvasMouseRelease(const QPoint& pos, Qt::MouseButton button) {
    if (m_dragActive) {
        m_dragActive = false;
        if (m_canvas) m_canvas->setCursor(Qt::ArrowCursor);
        if (button == Qt::LeftButton && !m_dragMoved) {
            auto snapshot = currentSnapshot();
            const QRect area = m_canvas ? m_canvas->rect() : QRect();
            if (snapshot && !snapshot->frame.empty() && area.contains(pos)) {
                const pc::PointI imagePoint = widgetToImage(pos, area);
                if (imagePoint.x >= 0 && imagePoint.y >= 0 && imagePoint.x < snapshot->frame.width() &&
                    imagePoint.y < snapshot->frame.height()) {
                    if (const pc::Element* element = hitElement(*snapshot, imagePoint)) {
                        applySelection(element->id, -1, true);
                    } else {
                        const int line = hitOcrLine(*snapshot, imagePoint);
                        if (line >= 0) {
                            applySelection(-1, line, true);
                        } else {
                            clearSelection();
                        }
                    }
                }
            }
        }
        m_leftPress = false;
    }
    const QRect area = m_canvas ? m_canvas->rect() : QRect();
    updatePointerFromPosition(pos, area.contains(pos));
}

void VisionPanel::canvasWheel(const QPoint& pos, int angleDeltaY) {
    const float factor = std::pow(1.15f, static_cast<float>(angleDeltaY) / 120.0f);
    const QRect area = m_canvas ? m_canvas->rect() : QRect();
    zoomAt(pos, area, factor);
    updatePointerFromPosition(pos, area.contains(pos));
}

void VisionPanel::canvasLeave() {
    m_pointer = PreviewPointer{};
    m_hoverElementId = -1;
    m_hoverOcrLine = -1;
    reportPointerIfChanged();
    if (m_canvas) m_canvas->update();
}

void VisionPanel::canvasResized(const QSize& size) {
    m_canvasSize = size;
    if (!m_viewInitialized) {
        fitView();
    } else if (m_canvas) {
        m_canvas->update();
    }
}

// ---------------------------------------------------------------------------
// Hit testing / helpers
// ---------------------------------------------------------------------------
const pc::Element* VisionPanel::hitElement(const pc::Snapshot& snapshot, pc::PointI imagePoint) const {
    const pc::Element* best = nullptr;
    int bestPriority = -1;
    int bestArea = std::numeric_limits<int>::max();
    for (const pc::Element& element : snapshot.elements) {
        if (element.bounds.empty() || !element.bounds.contains(imagePoint)) continue;
        if (element.source == pc::ElementSource::Ocr) continue;
        if (element.offscreen) continue;
        const bool isCv = element.source == pc::ElementSource::Cv;
        if (isCv && !m_overlayCv) continue;
        if (!isCv && !m_overlayUia) continue;
        int priority = 1;
        switch (element.source) {
            case pc::ElementSource::Uia: priority = 4; break;
            case pc::ElementSource::Win32: priority = 3; break;
            case pc::ElementSource::Memory: priority = 2; break;
            case pc::ElementSource::Ocr: priority = 1; break;
            case pc::ElementSource::Cv: priority = 0; break;
            default: priority = 1; break;
        }
        const int area = element.bounds.area();
        if (priority > bestPriority || (priority == bestPriority && area < bestArea)) {
            best = &element;
            bestPriority = priority;
            bestArea = area;
        }
    }
    return best;
}

int VisionPanel::hitOcrLine(const pc::Snapshot& snapshot, pc::PointI imagePoint) const {
    if (!m_overlayOcr) return -1;
    int best = -1;
    int bestArea = std::numeric_limits<int>::max();
    for (size_t index = 0; index < snapshot.ocrLines.size(); ++index) {
        const pc::OcrLine& line = snapshot.ocrLines[index];
        if (line.bounds.empty() || !line.bounds.contains(imagePoint)) continue;
        const int area = line.bounds.area();
        if (area < bestArea) {
            best = static_cast<int>(index);
            bestArea = area;
        }
    }
    return best;
}

void VisionPanel::updatePointerFromPosition(const QPoint& pos, bool inside) {
    PreviewPointer next;
    next.local = pos;
    auto snapshot = currentSnapshot();
    const QRect area = m_canvas ? m_canvas->rect() : QRect();
    if (inside && snapshot && !snapshot->frame.empty()) {
        const pc::PointI imagePoint = widgetToImage(pos, area);
        if (imagePoint.x >= 0 && imagePoint.y >= 0 && imagePoint.x < snapshot->frame.width() &&
            imagePoint.y < snapshot->frame.height()) {
            next.image = imagePoint;
            next.screen = pc::PointI(imagePoint.x + snapshot->screenOrigin.x, imagePoint.y + snapshot->screenOrigin.y);
            next.valid = true;
            if (const pc::Element* element = hitElement(*snapshot, imagePoint)) {
                next.elementId = element->id;
                const QString text = truncateText(QString::fromStdString(element->text.empty() ? element->value : element->text), 32);
                next.label = text.isEmpty() ? QString::fromUtf8(roleName(element->role)) : text;
            }
            next.ocrLine = hitOcrLine(*snapshot, imagePoint);
        }
    }

    const bool changed = next.valid != m_pointer.valid || next.local != m_pointer.local ||
                         !(next.image == m_pointer.image) || !(next.screen == m_pointer.screen) ||
                         next.elementId != m_pointer.elementId || next.ocrLine != m_pointer.ocrLine;
    m_pointer = next;
    m_hoverElementId = next.elementId;
    m_hoverOcrLine = next.ocrLine;
    if (changed) reportPointerIfChanged();
    if (m_canvas) m_canvas->update();
}

void VisionPanel::reportPointerIfChanged() {
    if (!m_pointerCallback) return;
    const bool same = m_pointer.valid == m_reportedPointer.valid &&
                      m_pointer.image == m_reportedPointer.image &&
                      m_pointer.screen == m_reportedPointer.screen &&
                      m_pointer.elementId == m_reportedPointer.elementId &&
                      m_pointer.ocrLine == m_reportedPointer.ocrLine && m_pointer.label == m_reportedPointer.label;
    if (same) return;
    m_reportedPointer = m_pointer;
    m_pointerCallback(m_reportedPointer);
}

QPointF VisionPanel::imageTopLeft(const QRect& area) const {
    return QPointF(area.left() + m_pan.x(), area.top() + m_pan.y());
}

float VisionPanel::effectiveZoom() const {
    return std::clamp(m_zoom, kMinZoom, kMaxZoom);
}

pc::PointI VisionPanel::widgetToImage(const QPoint& pos, const QRect& area) const {
    const QPointF topLeft = imageTopLeft(area);
    const float zoom = effectiveZoom();
    if (zoom <= 0.0f) return pc::PointI(-1, -1);
    return pc::PointI(static_cast<int>(std::floor((pos.x() - topLeft.x()) / zoom)),
                      static_cast<int>(std::floor((pos.y() - topLeft.y()) / zoom)));
}

void VisionPanel::panToRect(const pc::RectI& imageRect) {
    m_canvasSize = m_canvas ? m_canvas->size() : m_canvasSize;
    if (m_canvasSize.width() <= 0 || m_canvasSize.height() <= 0) return;
    const float zoom = effectiveZoom();
    m_pan = QPointF(static_cast<float>(m_canvasSize.width()) / 2.0f - (imageRect.x + imageRect.w / 2.0f) * zoom,
                    static_cast<float>(m_canvasSize.height()) / 2.0f - (imageRect.y + imageRect.h / 2.0f) * zoom);
    m_viewInitialized = true;
    if (m_canvas) m_canvas->update();
}

void VisionPanel::zoomAt(const QPoint& pos, const QRect& area, float factor) {
    if (!(factor > 0.0f)) return;
    const float oldZoom = effectiveZoom();
    const float newZoom = std::clamp(oldZoom * factor, kMinZoom, kMaxZoom);
    if (std::fabs(newZoom - oldZoom) < 1e-4f) return;
    const QPointF topLeft = imageTopLeft(area);
    const QPointF imagePoint((pos.x() - topLeft.x()) / oldZoom, (pos.y() - topLeft.y()) / oldZoom);
    const QPointF newTopLeft(pos.x() - imagePoint.x() * newZoom, pos.y() - imagePoint.y() * newZoom);
    m_pan += newTopLeft - topLeft;
    m_zoom = newZoom;
    m_viewInitialized = true;
    updateChrome();
    if (m_canvas) m_canvas->update();
}

}  // namespace pc::qtstudio
