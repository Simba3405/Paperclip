// paperclip/src/qt_studio/diagnostics_panel.cpp
// =============================================================================
// Independent Qt Widgets diagnostics: macro recorder/replay + benchmark.
//
// See diagnostics_panel.h for the contract. This translation unit deliberately
// contains no Q_OBJECT and no moc include: like the other qt_studio panels it
// uses std::function host hooks and lambda connections so the host target needs
// no AUTOMOC.
//
// Threading model
// ---------------
// * Replay and benchmark work run on std::thread workers owned by the panel.
// * Workers only touch atomics and the panel's plain data members; they never
//   call widget methods.
// * A QTimer on the GUI thread polls the worker state, joins the finished
//   thread and updates the widgets and host callbacks. Everything observable by
//   the host happens on the GUI thread.
// * Replay injects real input, so startReplay() requires the inline confirmation
//   checkbox to be armed and, when installed, approval of the host hook.
// =============================================================================

#include "diagnostics_panel.h"
#include "i18n.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <utility>

#include <QAbstractItemView>
#include <QCheckBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QIODevice>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>

#include "paperclip/vision/engine.h"

namespace i18n = pc::qtstudio;

namespace pc::qtstudio {

namespace {

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

double steadyNowMs() {
    using Clock = std::chrono::steady_clock;
    static const Clock::time_point origin = Clock::now();
    return std::chrono::duration<double, std::milli>(Clock::now() - origin).count();
}

QString utf8ToQString(const std::string& text) {
    return QString::fromUtf8(text.data(), static_cast<int>(text.size()));
}

std::string qStringToUtf8(const QString& text) {
    const QByteArray bytes = text.toUtf8();
    return std::string(bytes.constData(), static_cast<size_t>(bytes.size()));
}

QString timestampNow() {
    QString stamp =
        QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
    stamp.replace(QLatin1Char(':'), QLatin1Char('-'));
    stamp.replace(QLatin1Char(' '), QLatin1Char('_'));
    return stamp;
}

QString formatBool(bool value) {
    return value ? QStringLiteral("true") : QStringLiteral("false");
}

QString formatReplayResult(const pc::ReplayResult& result) {
    QString text = QStringLiteral(
                       "completed=%1  steps=%2  abortedByUser=%3  "
                       "checkpointFailed=%4  elapsed=%5 ms")
                       .arg(formatBool(result.completed))
                       .arg(result.stepsPlayed)
                       .arg(formatBool(result.abortedByUser))
                       .arg(formatBool(result.checkpointFailed))
                       .arg(result.elapsedMs, 0, 'f', 1);
    if (!result.failureReason.empty()) {
        text += QStringLiteral("  reason=%1").arg(utf8ToQString(result.failureReason));
    }
    return text;
}

// Legacy Studio statistics: trim negatives, sort, average, p50/p95 by nearest
// index (min(index, (n-1)*p + 0.5)), min/max.
BenchmarkStats computeBenchmarkStats(std::vector<double> values) {
    BenchmarkStats stats;
    values.erase(std::remove_if(values.begin(), values.end(),
                                [](double value) { return !(value >= 0.0); }),
                 values.end());
    if (values.empty()) return stats;
    std::sort(values.begin(), values.end());
    const int count = static_cast<int>(values.size());
    double sum = 0.0;
    for (double value : values) sum += value;
    stats.count = count;
    stats.avg = sum / static_cast<double>(count);
    auto percentile = [&](double p) {
        int index = static_cast<int>((count - 1) * p + 0.5);
        index = std::max(0, std::min(count - 1, index));
        return values[static_cast<size_t>(index)];
    };
    stats.p50 = percentile(0.5);
    stats.p95 = percentile(0.95);
    stats.min = values.front();
    stats.max = values.back();
    return stats;
}

QString statsCell(double value) {
    if (!(value >= 0.0)) return QStringLiteral("—");
    return QString::number(value, 'f', 2);
}

}  // namespace

// ===========================================================================
// VisionMacroBackend
// ===========================================================================

VisionMacroBackend::VisionMacroBackend(pc::VisionEngine* engine, std::mutex* engineMutex)
    : engine_(engine), engineMutex_(engineMutex) {}

VisionMacroBackend::~VisionMacroBackend() = default;

bool VisionMacroBackend::ready() const { return engine_ != nullptr && engine_->ready(); }

bool VisionMacroBackend::recording() const {
    return engine_ != nullptr && engine_->recorder().recording();
}

bool VisionMacroBackend::lockIdle(std::unique_lock<std::mutex>& lock, QString* error) {
    if (engineMutex_ == nullptr) return true;
    lock = std::unique_lock<std::mutex>(*engineMutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        if (error != nullptr) *error = i18n::tr("引擎忙，稍后重试", "The engine is busy. Try again shortly.");
        return false;
    }
    return true;
}

bool VisionMacroBackend::checkReady(QString* error) const {
    if (ready()) return true;
    if (error != nullptr) *error = i18n::tr("引擎未就绪", "Engine not ready");
    return false;
}

bool VisionMacroBackend::startRecording(const pc::RecordOptions& options, QString* error) {
    std::unique_lock<std::mutex> lock;
    if (!lockIdle(lock, error)) return false;
    if (!checkReady(error)) return false;
    if (engine_->recorder().recording()) {
        if (error != nullptr) *error = i18n::tr("已在录制中", "Already recording");
        return false;
    }
    if (!engine_->recorder().start(options)) {
        if (error != nullptr) *error = i18n::tr("无法开始录制（录制器拒绝启动）", "Could not start recording (the recorder refused to start)");
        return false;
    }
    return true;
}

pc::Macro VisionMacroBackend::stopRecording() {
    if (engine_ == nullptr) return pc::Macro{};
    // Stopping joins the recorder thread; take the engine lock blocking so a
    // stop can never be silently dropped.
    if (engineMutex_ != nullptr) {
        std::lock_guard<std::mutex> lock(*engineMutex_);
        return engine_->recorder().stop();
    }
    return engine_->recorder().stop();
}

int VisionMacroBackend::recordedEventCount() const {
    return engine_ != nullptr ? static_cast<int>(engine_->recorder().eventCount()) : 0;
}

std::vector<std::string> VisionMacroBackend::listMacros(QString* error) {
    std::unique_lock<std::mutex> lock;
    if (!lockIdle(lock, error)) return {};
    if (!checkReady(error)) return {};
    return engine_->memory().listMacros();
}

bool VisionMacroBackend::loadMacro(const std::string& name, pc::Macro* macro, QString* error) {
    std::unique_lock<std::mutex> lock;
    if (!lockIdle(lock, error)) return false;
    if (!checkReady(error)) return false;
    if (macro == nullptr) {
        if (error != nullptr) *error = i18n::tr("内部错误：macro 为空", "Internal error: the macro is empty");
        return false;
    }
    if (!engine_->memory().loadMacro(name, *macro)) {
        if (error != nullptr) *error = i18n::tr("未找到宏: %1", "Macro not found: %1").arg(utf8ToQString(name));
        return false;
    }
    return true;
}

bool VisionMacroBackend::saveMacro(const pc::Macro& macro, QString* error) {
    std::unique_lock<std::mutex> lock;
    if (!lockIdle(lock, error)) return false;
    if (!checkReady(error)) return false;
    if (macro.name.empty()) {
        if (error != nullptr) *error = i18n::tr("录制为空，未保存", "The recording was empty, so nothing was saved");
        return false;
    }
    engine_->memory().saveMacro(macro);
    return true;
}

bool VisionMacroBackend::deleteMacro(const std::string& name, QString* error) {
    std::unique_lock<std::mutex> lock;
    if (!lockIdle(lock, error)) return false;
    if (!checkReady(error)) return false;
    engine_->memory().deleteMacro(name);
    return true;
}

pc::ReplayResult VisionMacroBackend::playMacro(const pc::Macro& macro,
                                               const pc::ReplayOptions& options,
                                               std::atomic<bool>* abort) {
    pc::ReplayResult result;
    if (abort != nullptr && abort->load(std::memory_order_relaxed)) {
        result.abortedByUser = true;
        result.failureReason = "aborted-before-start";
        return result;
    }
    if (!ready()) {
        result.failureReason = "engine-not-ready";
        return result;
    }

    std::unique_lock<std::mutex> lock;
    if (engineMutex_ != nullptr) lock = std::unique_lock<std::mutex>(*engineMutex_);
    if (!ready()) {
        result.failureReason = "engine-not-ready";
        return result;
    }

    pc::ReplayOptions effective = options;
    std::function<bool(int, const pc::MacroEvent&)> userStep = effective.onStep;
    effective.onStep = [userStep, abort](int index, const pc::MacroEvent& event) -> bool {
        if (abort != nullptr && abort->load(std::memory_order_relaxed)) return false;
        if (userStep) return userStep(index, event);
        return true;
    };

    pc::MacroPlayer player(engine_);
    return player.play(macro, effective);
}

// ===========================================================================
// RecorderPanel
// ===========================================================================

struct RecorderPanel::Impl {
    RecorderPanel* q = nullptr;

    std::unique_ptr<MacroBackend> backend;
    pc::VisionEngine* engine = nullptr;
    std::mutex* engineMutex = nullptr;

    // Widgets (owned by Qt via the panel).
    QLineEdit* nameEdit = nullptr;
    QSpinBox* sampleHzSpin = nullptr;
    QCheckBox* captureKeysBox = nullptr;
    QCheckBox* captureMouseBox = nullptr;
    QCheckBox* captureTextBox = nullptr;
    QPushButton* startRecordBtn = nullptr;
    QPushButton* stopRecordBtn = nullptr;
    QLabel* recordInfoLabel = nullptr;
    QListWidget* macroList = nullptr;
    QPushButton* refreshBtn = nullptr;
    QPushButton* deleteBtn = nullptr;
    QLabel* detailLabel = nullptr;
    QDoubleSpinBox* speedSpin = nullptr;
    QCheckBox* verifyCheckpointsBox = nullptr;
    QCheckBox* stopOnUserInputBox = nullptr;
    QCheckBox* confirmReplayBox = nullptr;
    QPushButton* replayBtn = nullptr;
    QPushButton* abortBtn = nullptr;
    QLabel* resultLabel = nullptr;
    QLabel* statusLabel = nullptr;
    QTimer* ticker = nullptr;

    // State.
    pc::RecordOptions recordOptions;
    pc::ReplayOptions replayOptions;
    std::vector<std::string> macros;
    pc::Macro selectedMacro;
    bool hasSelection = false;
    QString selectedName;
    std::atomic<bool> abort{false};
    std::atomic<bool> replayFinished{true};
    std::thread replayThread;
    bool replayRunning = false;
    bool hasReplayResult = false;
    pc::ReplayResult replayResult;
    bool replayArmed = false;
    QString status = i18n::tr("未连接本地引擎", "Not connected to the local engine");

    // Host callbacks.
    std::function<bool(const QString&, const QString&)> confirmHook;
    std::function<void(const QString&)> statusCb;
    std::function<void(bool)> recordingCb;
    std::function<void(const pc::ReplayResult&)> replayFinishedCb;

    void build(RecorderPanel* panel);
    void setStatus(const QString& message);
    void updateControls();
    void refreshMacroList(bool announce);
    void loadDetail(const std::string& name);
    bool ensureBackend(QString* error) const;
    void onStartRecord();
    void onStopRecord();
    void onRefresh();
    void onDelete();
    void onReplay();
    void onAbort();
    void tick();
};

void RecorderPanel::Impl::build(RecorderPanel* panel) {
    q = panel;

    auto* root = new QVBoxLayout(q);
    root->setContentsMargins(10, 10, 10, 10);
    root->setSpacing(8);

    // ---- recording group --------------------------------------------------
    auto* recordGroup = new QGroupBox(i18n::tr("宏录制", "Macro recording"), q);
    auto* recordLayout = new QVBoxLayout(recordGroup);

    auto* nameRow = new QHBoxLayout();
    nameRow->addWidget(new QLabel(i18n::tr("宏名称", "Macro name"), recordGroup));
    nameEdit = new QLineEdit(QStringLiteral("macro1"), recordGroup);
    nameEdit->setMaximumWidth(220);
    nameRow->addWidget(nameEdit);
    nameRow->addSpacing(12);
    nameRow->addWidget(new QLabel(i18n::tr("采样频率", "Sample rate"), recordGroup));
    sampleHzSpin = new QSpinBox(recordGroup);
    sampleHzSpin->setRange(1, 240);
    sampleHzSpin->setValue(recordOptions.sampleHz);
    sampleHzSpin->setSuffix(QStringLiteral(" Hz"));
    nameRow->addWidget(sampleHzSpin);
    nameRow->addStretch(1);
    recordLayout->addLayout(nameRow);

    auto* captureRow = new QHBoxLayout();
    captureKeysBox = new QCheckBox(i18n::tr("记录键盘", "Capture keyboard"), recordGroup);
    captureKeysBox->setChecked(recordOptions.captureKeys);
    captureMouseBox = new QCheckBox(i18n::tr("记录鼠标", "Capture mouse"), recordGroup);
    captureMouseBox->setChecked(recordOptions.captureMouse);
    captureTextBox = new QCheckBox(i18n::tr("记录文本输入", "Capture text input"), recordGroup);
    captureTextBox->setChecked(recordOptions.captureText);
    captureRow->addWidget(captureKeysBox);
    captureRow->addWidget(captureMouseBox);
    captureRow->addWidget(captureTextBox);
    captureRow->addStretch(1);
    recordLayout->addLayout(captureRow);

    auto* recordButtons = new QHBoxLayout();
    startRecordBtn = new QPushButton(i18n::tr("开始录制", "Start recording"), recordGroup);
    stopRecordBtn = new QPushButton(i18n::tr("停止并保存", "Stop & save"), recordGroup);
    recordInfoLabel = new QLabel(i18n::tr("事件: 0", "Events: 0"), recordGroup);
    recordButtons->addWidget(startRecordBtn);
    recordButtons->addWidget(stopRecordBtn);
    recordButtons->addStretch(1);
    recordButtons->addWidget(recordInfoLabel);
    recordLayout->addLayout(recordButtons);
    root->addWidget(recordGroup);

    // ---- saved macros group ----------------------------------------------
    auto* macroGroup = new QGroupBox(i18n::tr("已保存宏", "Saved macros"), q);
    auto* macroLayout = new QVBoxLayout(macroGroup);
    auto* listRow = new QHBoxLayout();
    macroList = new QListWidget(macroGroup);
    macroList->setMinimumHeight(90);
    macroList->setSelectionMode(QAbstractItemView::SingleSelection);
    listRow->addWidget(macroList, 1);
    auto* listButtons = new QVBoxLayout();
    refreshBtn = new QPushButton(i18n::tr("刷新", "Refresh"), macroGroup);
    deleteBtn = new QPushButton(i18n::tr("删除选中", "Delete selected"), macroGroup);
    listButtons->addWidget(refreshBtn);
    listButtons->addWidget(deleteBtn);
    listButtons->addStretch(1);
    listRow->addLayout(listButtons);
    macroLayout->addLayout(listRow);
    detailLabel = new QLabel(i18n::tr("宏: （未选择）", "Macro: (none selected)"), macroGroup);
    detailLabel->setWordWrap(true);
    macroLayout->addWidget(detailLabel);
    root->addWidget(macroGroup);

    // ---- replay group -----------------------------------------------------
    auto* replayGroup = new QGroupBox(i18n::tr("宏回放（会注入真实输入）", "Macro playback (injects real input)"), q);
    auto* replayLayout = new QVBoxLayout(replayGroup);
    auto* optionRow = new QHBoxLayout();
    optionRow->addWidget(new QLabel(i18n::tr("倍速", "Speed"), replayGroup));
    speedSpin = new QDoubleSpinBox(replayGroup);
    speedSpin->setRange(0.25, 4.0);
    speedSpin->setSingleStep(0.25);
    speedSpin->setDecimals(2);
    speedSpin->setValue(replayOptions.speed);
    optionRow->addWidget(speedSpin);
    optionRow->addSpacing(10);
    verifyCheckpointsBox = new QCheckBox(i18n::tr("验证检查点", "Verify checkpoints"), replayGroup);
    verifyCheckpointsBox->setChecked(replayOptions.verifyCheckpoints);
    stopOnUserInputBox = new QCheckBox(i18n::tr("用户输入即停止", "Stop on user input"), replayGroup);
    stopOnUserInputBox->setChecked(replayOptions.stopOnUserInput);
    optionRow->addWidget(verifyCheckpointsBox);
    optionRow->addWidget(stopOnUserInputBox);
    optionRow->addStretch(1);
    replayLayout->addLayout(optionRow);

    confirmReplayBox = new QCheckBox(i18n::tr("我确认回放会注入真实输入", "I understand playback injects real input"), replayGroup);
    confirmReplayBox->setStyleSheet(
        QStringLiteral("QCheckBox { color: #b35c00; font-weight: bold; }"));
    replayLayout->addWidget(confirmReplayBox);

    auto* replayButtons = new QHBoxLayout();
    replayBtn = new QPushButton(i18n::tr("回放选中宏", "Replay selected macro"), replayGroup);
    abortBtn = new QPushButton(i18n::tr("中止回放", "Abort playback"), replayGroup);
    replayButtons->addWidget(replayBtn);
    replayButtons->addWidget(abortBtn);
    replayButtons->addStretch(1);
    replayLayout->addLayout(replayButtons);

    resultLabel = new QLabel(i18n::tr("回放结果: —", "Playback result: —"), replayGroup);
    resultLabel->setWordWrap(true);
    replayLayout->addWidget(resultLabel);
    root->addWidget(replayGroup, 1);

    statusLabel = new QLabel(i18n::tr("未连接本地引擎", "Not connected to the local engine"), q);
    statusLabel->setWordWrap(true);
    root->addWidget(statusLabel);

    // ---- wiring -----------------------------------------------------------
    QObject::connect(startRecordBtn, &QPushButton::clicked, q, [this] { onStartRecord(); });
    QObject::connect(stopRecordBtn, &QPushButton::clicked, q, [this] { onStopRecord(); });
    QObject::connect(refreshBtn, &QPushButton::clicked, q, [this] { onRefresh(); });
    QObject::connect(deleteBtn, &QPushButton::clicked, q, [this] { onDelete(); });
    QObject::connect(replayBtn, &QPushButton::clicked, q, [this] { onReplay(); });
    QObject::connect(abortBtn, &QPushButton::clicked, q, [this] { onAbort(); });
    QObject::connect(confirmReplayBox, &QCheckBox::toggled, q, [this](bool checked) {
        replayArmed = checked;
        updateControls();
    });
    QObject::connect(macroList, &QListWidget::currentRowChanged, q, [this](int row) {
        if (row < 0 || row >= static_cast<int>(macros.size())) return;
        loadDetail(macros[static_cast<size_t>(row)]);
    });
    QObject::connect(sampleHzSpin, QOverload<int>::of(&QSpinBox::valueChanged), q,
                     [this](int value) { recordOptions.sampleHz = value; });
    QObject::connect(captureKeysBox, &QCheckBox::toggled, q,
                     [this](bool checked) { recordOptions.captureKeys = checked; });
    QObject::connect(captureMouseBox, &QCheckBox::toggled, q,
                     [this](bool checked) { recordOptions.captureMouse = checked; });
    QObject::connect(captureTextBox, &QCheckBox::toggled, q,
                     [this](bool checked) { recordOptions.captureText = checked; });
    QObject::connect(speedSpin, QOverload<double>::of(&QDoubleSpinBox::valueChanged), q,
                     [this](double value) { replayOptions.speed = value; });
    QObject::connect(verifyCheckpointsBox, &QCheckBox::toggled, q,
                     [this](bool checked) { replayOptions.verifyCheckpoints = checked; });
    QObject::connect(stopOnUserInputBox, &QCheckBox::toggled, q,
                     [this](bool checked) { replayOptions.stopOnUserInput = checked; });

    ticker = new QTimer(q);
    ticker->setInterval(120);
    QObject::connect(ticker, &QTimer::timeout, q, [this] { tick(); });
    ticker->start();

    updateControls();
}

void RecorderPanel::Impl::setStatus(const QString& message) {
    status = message;
    if (statusLabel != nullptr) statusLabel->setText(message);
    if (statusCb) statusCb(message);
}

void RecorderPanel::Impl::updateControls() {
    const bool haveBackend = backend != nullptr;
    const bool ready = haveBackend && backend->ready();
    const bool rec = haveBackend && backend->recording();
    const bool busy = replayRunning;

    if (startRecordBtn != nullptr) startRecordBtn->setEnabled(ready && !rec && !busy);
    if (stopRecordBtn != nullptr) stopRecordBtn->setEnabled(ready && rec);
    if (refreshBtn != nullptr) refreshBtn->setEnabled(ready && !busy);
    if (deleteBtn != nullptr) {
        deleteBtn->setEnabled(ready && !rec && !busy && macroList != nullptr &&
                              macroList->currentRow() >= 0);
    }
    if (replayBtn != nullptr) {
        replayBtn->setEnabled(ready && hasSelection && !rec && !busy && replayArmed);
        replayBtn->setToolTip(
            replayArmed ? i18n::tr("回放会注入真实输入", "Playback injects real input")
                        : i18n::tr("请先勾选“我确认回放会注入真实输入”", "Tick “I understand playback injects real input” first"));
    }
    if (abortBtn != nullptr) abortBtn->setEnabled(busy);
    if (nameEdit != nullptr) nameEdit->setEnabled(ready && !rec);
    if (macroList != nullptr) macroList->setEnabled(ready && !rec);
    if (speedSpin != nullptr) speedSpin->setEnabled(!busy);
}

void RecorderPanel::Impl::refreshMacroList(bool announce) {
    if (backend == nullptr) return;
    QString error;
    std::vector<std::string> names = backend->listMacros(&error);
    if (!error.isEmpty()) {
        setStatus(error);
        return;
    }
    macros = std::move(names);

    const QString keepSelected = selectedName;
    const QSignalBlocker blocker(macroList);
    macroList->clear();
    for (const std::string& name : macros) macroList->addItem(utf8ToQString(name));

    int restoreRow = -1;
    if (!keepSelected.isEmpty()) {
        for (size_t i = 0; i < macros.size(); ++i) {
            if (utf8ToQString(macros[i]) == keepSelected) {
                restoreRow = static_cast<int>(i);
                break;
            }
        }
    }
    if (restoreRow >= 0) {
        macroList->setCurrentRow(restoreRow);
        loadDetail(macros[static_cast<size_t>(restoreRow)]);
    } else if (!keepSelected.isEmpty()) {
        hasSelection = false;
        selectedName.clear();
        selectedMacro = pc::Macro{};
        detailLabel->setText(i18n::tr("宏: （未选择）", "Macro: (none selected)"));
    }
    if (announce) {
        setStatus(i18n::tr("已刷新宏列表（%1 个）", "Macro list refreshed (%1 macros)").arg(static_cast<int>(macros.size())));
    }
    updateControls();
}

void RecorderPanel::Impl::loadDetail(const std::string& name) {
    if (backend == nullptr) return;
    QString error;
    pc::Macro macro;
    if (!backend->loadMacro(name, &macro, &error)) {
        setStatus(error.isEmpty() ? i18n::tr("加载宏失败", "Could not load macros") : error);
        return;
    }
    selectedMacro = macro;
    selectedName = utf8ToQString(macro.name.empty() ? name : macro.name);
    hasSelection = true;
    QString detail = i18n::tr("宏: %1    时长 %2 ms    事件 %3    检查点 %4", "Macro: %1\nDuration %2 ms\nEvents %3\nCheckpoints %4")
                         .arg(selectedName)
                         .arg(macro.durationMs, 0, 'f', 1)
                         .arg(static_cast<int>(macro.events.size()))
                         .arg(static_cast<int>(macro.checkpoints.size()));
    if (!macro.appContext.empty()) {
        detail += i18n::tr("\n上下文: %1", "\nContext: %1").arg(utf8ToQString(macro.appContext));
    }
    detailLabel->setText(detail);
    updateControls();
}

bool RecorderPanel::Impl::ensureBackend(QString* error) const {
    if (backend == nullptr) {
        if (error != nullptr) *error = i18n::tr("引擎未就绪", "Engine not ready");
        return false;
    }
    if (!backend->ready()) {
        if (error != nullptr) *error = i18n::tr("引擎未就绪", "Engine not ready");
        return false;
    }
    return true;
}

void RecorderPanel::Impl::onStartRecord() {
    QString error;
    if (!ensureBackend(&error)) {
        setStatus(error);
        return;
    }
    if (backend->recording()) {
        setStatus(i18n::tr("已在录制中", "Already recording"));
        return;
    }
    if (replayRunning) {
        setStatus(i18n::tr("回放进行中，请先中止回放", "Playback is running. Abort it first."));
        return;
    }
    QString name = nameEdit->text().trimmed();
    if (name.isEmpty()) name = QStringLiteral("macro");
    recordOptions.name = qStringToUtf8(name);
    recordOptions.sampleHz = sampleHzSpin->value();
    recordOptions.captureKeys = captureKeysBox->isChecked();
    recordOptions.captureMouse = captureMouseBox->isChecked();
    recordOptions.captureText = captureTextBox->isChecked();

    if (!backend->startRecording(recordOptions, &error)) {
        setStatus(error.isEmpty() ? i18n::tr("无法开始录制", "Could not start recording") : error);
        return;
    }
    setStatus(i18n::tr("录制中…（%1 Hz）", "Recording… (%1 Hz)").arg(recordOptions.sampleHz));
    if (recordingCb) recordingCb(true);
    updateControls();
}

void RecorderPanel::Impl::onStopRecord() {
    if (backend == nullptr) {
        setStatus(i18n::tr("引擎未就绪", "Engine not ready"));
        return;
    }
    const pc::Macro macro = backend->stopRecording();
    if (recordingCb) recordingCb(false);
    if (macro.name.empty()) {
        setStatus(i18n::tr("录制为空，未保存", "The recording was empty, so nothing was saved"));
        updateControls();
        return;
    }

    pc::Macro saved = macro;
    QString name = nameEdit->text().trimmed();
    if (!name.isEmpty()) saved.name = qStringToUtf8(name);

    QString error;
    if (!backend->saveMacro(saved, &error)) {
        setStatus(error.isEmpty() ? i18n::tr("保存宏失败", "Could not save the macro") : error);
        updateControls();
        return;
    }
    refreshMacroList(false);
    setStatus(i18n::tr("宏已保存: %1", "Macro saved: %1").arg(utf8ToQString(saved.name)));
    updateControls();
}

void RecorderPanel::Impl::onRefresh() { refreshMacroList(true); }

void RecorderPanel::Impl::onDelete() {
    if (backend == nullptr) return;
    const int row = macroList->currentRow();
    if (row < 0 || row >= static_cast<int>(macros.size())) {
        setStatus(i18n::tr("请先选择一个宏", "Select a macro first"));
        return;
    }
    q->deleteMacro(utf8ToQString(macros[static_cast<size_t>(row)]));
}

void RecorderPanel::Impl::onReplay() { q->startReplay(); }

void RecorderPanel::Impl::onAbort() { q->abortReplay(); }

void RecorderPanel::Impl::tick() {
    if (replayRunning) {
        if (replayFinished.load(std::memory_order_acquire)) {
            if (replayThread.joinable()) replayThread.join();
            replayRunning = false;
            updateControls();
            const pc::ReplayResult result = replayResult;
            resultLabel->setText(i18n::tr("回放结果: %1", "Playback result: %1").arg(formatReplayResult(result)));
            QString text = result.completed
                               ? i18n::tr("回放完成", "Playback finished")
                               : (result.abortedByUser ? i18n::tr("回放已中止", "Playback aborted")
                                                       : i18n::tr("回放失败", "Playback failed"));
            if (!result.failureReason.empty()) {
                text += QStringLiteral("（%1）").arg(utf8ToQString(result.failureReason));
            }
            setStatus(text);
            if (replayFinishedCb) replayFinishedCb(result);
        }
    }
    if (backend == nullptr) return;
    if (backend->recording()) {
        recordInfoLabel->setText(
            i18n::tr("录制中，事件: %1", "Recording, events: %1").arg(backend->recordedEventCount()));
    } else {
        recordInfoLabel->setText(i18n::tr("事件: 0", "Events: 0"));
    }
}

RecorderPanel::RecorderPanel(QWidget* parent) : QWidget(parent), impl_(std::make_unique<Impl>()) {
    impl_->build(this);
}

RecorderPanel::~RecorderPanel() {
    if (!impl_) return;
    impl_->abort.store(true);
    if (impl_->ticker != nullptr) impl_->ticker->stop();
    if (impl_->replayThread.joinable()) impl_->replayThread.join();
}

void RecorderPanel::attachEngine(pc::VisionEngine* engine, std::mutex* engineMutex) {
    impl_->engine = engine;
    impl_->engineMutex = engineMutex;
    if (engine != nullptr) {
        setBackend(std::make_unique<VisionMacroBackend>(engine, engineMutex));
    } else {
        setBackend(nullptr);
    }
}

void RecorderPanel::setBackend(std::unique_ptr<MacroBackend> backend) {
    if (impl_->replayRunning) {
        impl_->abort.store(true);
        if (impl_->replayThread.joinable()) impl_->replayThread.join();
        impl_->replayRunning = false;
    }
    const bool wasEngine = impl_->backend && impl_->engine != nullptr &&
                           dynamic_cast<VisionMacroBackend*>(impl_->backend.get()) != nullptr;
    impl_->backend = std::move(backend);
    impl_->hasSelection = false;
    impl_->selectedMacro = pc::Macro{};
    impl_->selectedName.clear();
    impl_->macros.clear();
    {
        const QSignalBlocker blocker(impl_->macroList);
        impl_->macroList->clear();
    }
    impl_->detailLabel->setText(i18n::tr("宏: （未选择）", "Macro: (none selected)"));
    if (impl_->backend == nullptr) {
        impl_->setStatus(i18n::tr("未连接本地引擎", "Not connected to the local engine"));
    } else if (wasEngine) {
        impl_->setStatus(i18n::tr("已连接本地引擎", "Connected to the local engine"));
    } else {
        impl_->setStatus(i18n::tr("已注入宏后端", "Macro backend attached"));
    }
    impl_->updateControls();
    if (impl_->backend != nullptr && impl_->backend->ready()) {
        impl_->refreshMacroList(false);
        impl_->updateControls();
    }
}

MacroBackend* RecorderPanel::backend() const { return impl_->backend.get(); }

bool RecorderPanel::engineReady() const {
    return impl_->backend != nullptr && impl_->backend->ready();
}

bool RecorderPanel::recording() const {
    return impl_->backend != nullptr && impl_->backend->recording();
}

bool RecorderPanel::startRecording() {
    impl_->onStartRecord();
    return impl_->backend != nullptr && impl_->backend->recording();
}

bool RecorderPanel::stopRecording() {
    const bool wasRecording = impl_->backend != nullptr && impl_->backend->recording();
    if (!wasRecording) {
        if (impl_->backend == nullptr) {
            impl_->setStatus(i18n::tr("引擎未就绪", "Engine not ready"));
        } else {
            impl_->setStatus(i18n::tr("当前未在录制", "Not recording"));
        }
        return false;
    }
    impl_->onStopRecord();
    return impl_->status.startsWith(i18n::tr("宏已保存", "Macro saved"));
}

void RecorderPanel::refreshMacros() { impl_->onRefresh(); }

bool RecorderPanel::deleteMacro(const QString& name) {
    if (impl_->backend == nullptr) {
        impl_->setStatus(i18n::tr("引擎未就绪", "Engine not ready"));
        return false;
    }
    const QString wanted = name.trimmed();
    if (wanted.isEmpty()) return false;
    QString error;
    if (!impl_->backend->deleteMacro(qStringToUtf8(wanted), &error)) {
        impl_->setStatus(error.isEmpty() ? i18n::tr("删除宏失败", "Could not delete the macro") : error);
        return false;
    }
    if (impl_->selectedName == wanted) {
        impl_->selectedMacro = pc::Macro{};
        impl_->hasSelection = false;
        impl_->selectedName.clear();
        impl_->detailLabel->setText(i18n::tr("宏: （未选择）", "Macro: (none selected)"));
    }
    impl_->refreshMacroList(false);
    impl_->setStatus(i18n::tr("已删除宏: %1", "Macro deleted: %1").arg(wanted));
    impl_->updateControls();
    return true;
}

bool RecorderPanel::selectMacro(const QString& name) {
    if (impl_->backend == nullptr) {
        impl_->setStatus(i18n::tr("引擎未就绪", "Engine not ready"));
        return false;
    }
    const QString wanted = name.trimmed();
    if (wanted.isEmpty()) return false;
    for (size_t i = 0; i < impl_->macros.size(); ++i) {
        if (utf8ToQString(impl_->macros[i]) == wanted) {
            impl_->macroList->setCurrentRow(static_cast<int>(i));
            if (!impl_->hasSelection || impl_->selectedName != wanted) {
                impl_->loadDetail(impl_->macros[i]);
            }
            return impl_->hasSelection && impl_->selectedName == wanted;
        }
    }
    impl_->setStatus(i18n::tr("未找到宏: %1", "Macro not found: %1").arg(wanted));
    return false;
}

QStringList RecorderPanel::macroNames() const {
    QStringList names;
    for (const std::string& name : impl_->macros) names.append(utf8ToQString(name));
    return names;
}

QString RecorderPanel::selectedMacroName() const { return impl_->selectedName; }

QString RecorderPanel::macroDetailText() const { return impl_->detailLabel->text(); }

int RecorderPanel::recordedEventCount() const {
    return impl_->backend != nullptr ? impl_->backend->recordedEventCount() : 0;
}

void RecorderPanel::setReplayConfirmationArmed(bool armed) {
    impl_->replayArmed = armed;
    if (impl_->confirmReplayBox != nullptr) {
        const QSignalBlocker blocker(impl_->confirmReplayBox);
        impl_->confirmReplayBox->setChecked(armed);
    }
    impl_->updateControls();
}

bool RecorderPanel::replayConfirmationArmed() const { return impl_->replayArmed; }

void RecorderPanel::setReplayConfirmationHook(
    std::function<bool(const QString&, const QString&)> hook) {
    impl_->confirmHook = std::move(hook);
}

bool RecorderPanel::replayConfirmedByHost(const QString& macroName,
                                          const QString& summary) const {
    if (!impl_->confirmHook) return true;
    return impl_->confirmHook(macroName, summary);
}

bool RecorderPanel::startReplay() {
    if (impl_->replayRunning) {
        impl_->setStatus(i18n::tr("回放进行中", "Playback in progress"));
        return false;
    }
    QString error;
    if (!impl_->ensureBackend(&error)) {
        impl_->setStatus(error);
        return false;
    }
    if (impl_->backend->recording()) {
        impl_->setStatus(i18n::tr("请先停止录制", "Stop recording first"));
        return false;
    }
    if (!impl_->hasSelection) {
        impl_->setStatus(i18n::tr("请先选择一个宏", "Select a macro first"));
        return false;
    }
    if (!impl_->replayArmed) {
        impl_->setStatus(
            i18n::tr("回放会注入真实输入，请先勾选“我确认回放会注入真实输入”", "Playback injects real input. Tick “I understand playback injects real input” first."));
        return false;
    }

    const QString macroName = impl_->selectedName;
    const QString summary =
        i18n::tr("宏 %1，时长 %2 ms，事件 %3；将以 %4x 倍速回放并注入真实输入。", "Macro %1 · %2 ms · %3 events. It will replay at %4x speed and inject real input.")
            .arg(macroName)
            .arg(impl_->selectedMacro.durationMs, 0, 'f', 1)
            .arg(static_cast<int>(impl_->selectedMacro.events.size()))
            .arg(impl_->replayOptions.speed, 0, 'f', 2);
    if (!replayConfirmedByHost(macroName, summary)) {
        impl_->setStatus(i18n::tr("回放已取消（未确认）", "Playback cancelled (not confirmed)"));
        return false;
    }

    impl_->replayOptions.speed = impl_->speedSpin->value();
    impl_->replayOptions.verifyCheckpoints = impl_->verifyCheckpointsBox->isChecked();
    impl_->replayOptions.stopOnUserInput = impl_->stopOnUserInputBox->isChecked();

    impl_->abort.store(false);
    impl_->replayFinished.store(false);
    impl_->replayRunning = true;
    impl_->resultLabel->setText(i18n::tr("回放结果: 回放中…", "Playback result: replaying…"));
    impl_->setStatus(i18n::tr("回放中… 宏 %1，倍速 %2x", "Replaying… macro %1 at %2x speed")
                         .arg(macroName)
                         .arg(impl_->replayOptions.speed, 0, 'f', 2));

    const pc::Macro macro = impl_->selectedMacro;
    const pc::ReplayOptions options = impl_->replayOptions;
    if (impl_->replayThread.joinable()) impl_->replayThread.join();
    impl_->replayThread = std::thread([this, macro, options]() {
        pc::ReplayResult result;
        if (impl_->backend != nullptr) {
            result = impl_->backend->playMacro(macro, options, &impl_->abort);
        } else {
            result.failureReason = "backend-missing";
        }
        impl_->replayResult = result;
        impl_->hasReplayResult = true;
        impl_->replayFinished.store(true, std::memory_order_release);
    });
    impl_->updateControls();
    return true;
}

void RecorderPanel::abortReplay() {
    if (!impl_->replayRunning) return;
    impl_->abort.store(true);
    impl_->setStatus(i18n::tr("正在中止回放…", "Aborting playback…"));
}

bool RecorderPanel::replayRunning() const { return impl_->replayRunning; }

bool RecorderPanel::hasReplayResult() const { return impl_->hasReplayResult; }

pc::ReplayResult RecorderPanel::lastReplayResult() const { return impl_->replayResult; }

QString RecorderPanel::replayResultText() const { return impl_->resultLabel->text(); }

bool RecorderPanel::waitForReplay(int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (!impl_->replayRunning && impl_->replayFinished.load(std::memory_order_acquire)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return !impl_->replayRunning;
}

pc::RecordOptions RecorderPanel::recordOptions() const { return impl_->recordOptions; }

void RecorderPanel::setRecordOptions(const pc::RecordOptions& options) {
    impl_->recordOptions = options;
    impl_->sampleHzSpin->setValue(options.sampleHz);
    impl_->captureKeysBox->setChecked(options.captureKeys);
    impl_->captureMouseBox->setChecked(options.captureMouse);
    impl_->captureTextBox->setChecked(options.captureText);
    if (!options.name.empty() && impl_->nameEdit != nullptr) {
        impl_->nameEdit->setText(utf8ToQString(options.name));
    }
}

pc::ReplayOptions RecorderPanel::replayOptions() const {
    pc::ReplayOptions options = impl_->replayOptions;
    options.speed = impl_->speedSpin->value();
    options.verifyCheckpoints = impl_->verifyCheckpointsBox->isChecked();
    options.stopOnUserInput = impl_->stopOnUserInputBox->isChecked();
    return options;
}

void RecorderPanel::setReplayOptions(const pc::ReplayOptions& options) {
    impl_->replayOptions = options;
    impl_->speedSpin->setValue(options.speed >= 0.25 ? options.speed : 0.25);
    impl_->verifyCheckpointsBox->setChecked(options.verifyCheckpoints);
    impl_->stopOnUserInputBox->setChecked(options.stopOnUserInput);
}

QString RecorderPanel::statusMessage() const { return impl_->status; }

void RecorderPanel::setStatusMessage(const QString& message) { impl_->setStatus(message); }

void RecorderPanel::setStatusCallback(std::function<void(const QString&)> callback) {
    impl_->statusCb = std::move(callback);
}

void RecorderPanel::setRecordingStateCallback(std::function<void(bool)> callback) {
    impl_->recordingCb = std::move(callback);
}

void RecorderPanel::setReplayFinishedCallback(
    std::function<void(const pc::ReplayResult&)> callback) {
    impl_->replayFinishedCb = std::move(callback);
}

// ===========================================================================
// VisionBenchmarkBackend
// ===========================================================================

VisionBenchmarkBackend::VisionBenchmarkBackend(pc::VisionEngine* engine,
                                               std::mutex* engineMutex)
    : engine_(engine), engineMutex_(engineMutex) {}

VisionBenchmarkBackend::~VisionBenchmarkBackend() = default;

bool VisionBenchmarkBackend::ready() const {
    return engine_ != nullptr && engine_->ready();
}

bool VisionBenchmarkBackend::captureOnce(double* captureMs, QString* error) {
    if (!ready()) {
        if (error != nullptr) *error = i18n::tr("引擎未就绪", "Engine not ready");
        return false;
    }
    std::unique_lock<std::mutex> lock;
    if (engineMutex_ != nullptr) lock = std::unique_lock<std::mutex>(*engineMutex_);

    pc::Frame frame;
    const double started = steadyNowMs();
    const bool ok = engine_->capture().grab(frame, 0);
    const double elapsed = steadyNowMs() - started;
    if (captureMs != nullptr) *captureMs = elapsed;
    if (!ok) {
        if (error != nullptr) {
            const std::string lastError = engine_->capture().lastError();
            *error = lastError.empty()
                         ? i18n::tr("抓屏失败", "Screen capture failed")
                         : i18n::tr("抓屏失败: %1", "Screen capture failed: %1").arg(utf8ToQString(lastError));
        }
        return false;
    }
    return true;
}

bool VisionBenchmarkBackend::perceiveOnce(BenchmarkSample* sample, QString* error) {
    if (!ready()) {
        if (error != nullptr) *error = i18n::tr("引擎未就绪", "Engine not ready");
        return false;
    }
    std::unique_lock<std::mutex> lock;
    if (engineMutex_ != nullptr) lock = std::unique_lock<std::mutex>(*engineMutex_);

    const pc::Snapshot snapshot = engine_->perceiveQuick();
    if (sample != nullptr) {
        sample->captureMs = snapshot.captureMs;
        sample->uiaMs = snapshot.uiaMs;
        sample->cvMs = snapshot.cvMs;
        sample->ocrMs = snapshot.ocrMs;
        sample->totalMs = snapshot.totalMs;
    }
    return true;
}

// ===========================================================================
// BenchmarkPanel
// ===========================================================================

struct BenchmarkPanel::Impl {
    BenchmarkPanel* q = nullptr;

    std::unique_ptr<BenchmarkBackend> backend;
    pc::VisionEngine* engine = nullptr;
    std::mutex* engineMutex = nullptr;

    // Widgets.
    QSpinBox* captureFramesSpin = nullptr;
    QSpinBox* perceiveFramesSpin = nullptr;
    QPushButton* runCaptureBtn = nullptr;
    QPushButton* runPerceiveBtn = nullptr;
    QPushButton* abortBtn = nullptr;
    QProgressBar* progressBar = nullptr;
    QLabel* statusLabel = nullptr;
    QTableWidget* table = nullptr;

    QLineEdit* exeEdit = nullptr;
    QLineEdit* argsEdit = nullptr;
    QPushButton* runSubprocessBtn = nullptr;
    QPushButton* stopSubprocessBtn = nullptr;
    QLabel* subprocessSummaryLabel = nullptr;
    QPlainTextEdit* subprocessLog = nullptr;

    QTimer* ticker = nullptr;

    // Benchmark state (worker writes, GUI reads after `finished` acquire).
    QString mode;
    QString benchError;
    QString timestamp;
    bool hasResult = false;
    int sampleCount = 0;
    BenchmarkStats statsCapture;
    BenchmarkStats statsUia;
    BenchmarkStats statsCv;
    BenchmarkStats statsOcr;
    BenchmarkStats statsTotal;
    std::atomic<bool> abort{false};
    std::atomic<bool> finished{true};
    std::atomic<int> progress{0};
    std::atomic<int> total{0};
    std::thread worker;
    bool running = false;

    // Subprocess state.
    std::unique_ptr<QProcess> process;
    QStringList arguments;
    QString explicitExecutable;
    bool processRunning = false;
    bool processCrashed = false;
    int exitCode = -1;
    std::vector<BenchCheck> checks;
    QString summary;
    QString outputBuffer;
    QStringList rawLines;
    QString subprocessError;
    QString status = i18n::tr("未连接本地引擎", "Not connected to the local engine");

    std::function<void(const QString&)> statusCb;
    std::function<void(const QString&)> benchFinishedCb;
    std::function<void(int, bool)> subprocessFinishedCb;

    void build(BenchmarkPanel* panel);
    void setStatus(const QString& message);
    void updateControls();
    void updateProgress();
    void applyStatsToTable();
    void startBench(const QString& newMode, int samples, bool perceive);
    void tick();
    void finishBench();
    void appendOutput(const QString& chunk);
    void parseLine(const QString& line);
};

void BenchmarkPanel::Impl::build(BenchmarkPanel* panel) {
    q = panel;

    auto* root = new QVBoxLayout(q);
    root->setContentsMargins(10, 10, 10, 10);
    root->setSpacing(8);

    // ---- local engine benchmark ------------------------------------------
    auto* localGroup = new QGroupBox(i18n::tr("本地引擎基准", "Local engine benchmark"), q);
    auto* localLayout = new QVBoxLayout(localGroup);

    auto* framesRow = new QHBoxLayout();
    framesRow->addWidget(new QLabel(i18n::tr("抓屏帧数", "Capture frames"), localGroup));
    captureFramesSpin = new QSpinBox(localGroup);
    captureFramesSpin->setRange(5, 600);
    captureFramesSpin->setValue(60);
    framesRow->addWidget(captureFramesSpin);
    framesRow->addSpacing(12);
    framesRow->addWidget(new QLabel(i18n::tr("感知帧数", "Perception frames"), localGroup));
    perceiveFramesSpin = new QSpinBox(localGroup);
    perceiveFramesSpin->setRange(1, 200);
    perceiveFramesSpin->setValue(10);
    framesRow->addWidget(perceiveFramesSpin);
    framesRow->addStretch(1);
    localLayout->addLayout(framesRow);

    auto* localButtons = new QHBoxLayout();
    runCaptureBtn = new QPushButton(i18n::tr("运行抓屏基准", "Run capture benchmark"), localGroup);
    runPerceiveBtn = new QPushButton(i18n::tr("运行感知基准", "Run perception benchmark"), localGroup);
    abortBtn = new QPushButton(i18n::tr("中止", "Abort"), localGroup);
    localButtons->addWidget(runCaptureBtn);
    localButtons->addWidget(runPerceiveBtn);
    localButtons->addWidget(abortBtn);
    localButtons->addStretch(1);
    localLayout->addLayout(localButtons);

    progressBar = new QProgressBar(localGroup);
    progressBar->setRange(0, 1);
    progressBar->setValue(0);
    localLayout->addWidget(progressBar);

    table = new QTableWidget(localGroup);
    table->setColumnCount(6);
    table->setHorizontalHeaderLabels(QStringList({i18n::tr("指标", "Metric"),
                                                  QStringLiteral("avg"),
                                                  QStringLiteral("p50"),
                                                  QStringLiteral("p95"),
                                                  QStringLiteral("min"),
                                                  QStringLiteral("max")}));
    table->setRowCount(5);
    const QStringList rowLabels({QStringLiteral("capture"), QStringLiteral("uia"),
                                 QStringLiteral("cv"), QStringLiteral("ocr"),
                                 QStringLiteral("total")});
    for (int row = 0; row < rowLabels.size(); ++row) {
        auto* item = new QTableWidgetItem(rowLabels.at(row));
        item->setFlags(item->flags() & ~Qt::ItemIsEditable);
        table->setItem(row, 0, item);
        for (int column = 1; column < 6; ++column) {
            auto* cell = new QTableWidgetItem(QStringLiteral("—"));
            cell->setFlags(cell->flags() & ~Qt::ItemIsEditable);
            table->setItem(row, column, cell);
        }
    }
    table->horizontalHeader()->setStretchLastSection(true);
    table->verticalHeader()->setVisible(false);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setMinimumHeight(170);
    localLayout->addWidget(table);
    root->addWidget(localGroup);

    // ---- subprocess acceptance benchmark ---------------------------------
    auto* subprocessGroup =
        new QGroupBox(i18n::tr("验收基准（子进程，显式参数，不会自行驱动应用）", "Acceptance benchmark (child process with explicit arguments — it never drives the app itself)"), q);
    auto* subprocessLayout = new QVBoxLayout(subprocessGroup);

    auto* exeRow = new QHBoxLayout();
    exeRow->addWidget(new QLabel(i18n::tr("可执行文件", "Executable"), subprocessGroup));
    exeEdit = new QLineEdit(subprocessGroup);
    exeEdit->setPlaceholderText(i18n::tr("paperclip_benchmark.exe 的完整路径", "Full path to paperclip_benchmark.exe"));
    exeRow->addWidget(exeEdit, 1);
    subprocessLayout->addLayout(exeRow);

    auto* argsRow = new QHBoxLayout();
    argsRow->addWidget(new QLabel(i18n::tr("参数", "Arguments"), subprocessGroup));
    argsEdit = new QLineEdit(subprocessGroup);
    argsEdit->setPlaceholderText(i18n::tr("留空 = --frames 3；例：--frames 5 --no-ocr", "Leave empty for --frames 3; for example --frames 5 --no-ocr"));
    argsRow->addWidget(argsEdit, 1);
    subprocessLayout->addLayout(argsRow);

    auto* subprocessButtons = new QHBoxLayout();
    runSubprocessBtn = new QPushButton(i18n::tr("运行验收基准", "Run acceptance benchmark"), subprocessGroup);
    stopSubprocessBtn = new QPushButton(i18n::tr("停止", "Stop"), subprocessGroup);
    subprocessButtons->addWidget(runSubprocessBtn);
    subprocessButtons->addWidget(stopSubprocessBtn);
    subprocessButtons->addStretch(1);
    subprocessLayout->addLayout(subprocessButtons);

    subprocessSummaryLabel = new QLabel(i18n::tr("尚未运行", "Not run yet"), subprocessGroup);
    subprocessSummaryLabel->setWordWrap(true);
    subprocessLayout->addWidget(subprocessSummaryLabel);

    subprocessLog = new QPlainTextEdit(subprocessGroup);
    subprocessLog->setReadOnly(true);
    subprocessLog->setMaximumBlockCount(500);
    subprocessLog->setMinimumHeight(90);
    subprocessLayout->addWidget(subprocessLog);
    root->addWidget(subprocessGroup, 1);

    statusLabel = new QLabel(i18n::tr("未连接本地引擎", "Not connected to the local engine"), q);
    statusLabel->setWordWrap(true);
    root->addWidget(statusLabel);

    // ---- wiring ----------------------------------------------------------
    QObject::connect(runCaptureBtn, &QPushButton::clicked, q, [this] { q->runCaptureBench(); });
    QObject::connect(runPerceiveBtn, &QPushButton::clicked, q,
                     [this] { q->runPerceiveBench(); });
    QObject::connect(abortBtn, &QPushButton::clicked, q, [this] { q->abortBench(); });
    QObject::connect(runSubprocessBtn, &QPushButton::clicked, q,
                     [this] { q->startSubprocessBench(); });
    QObject::connect(stopSubprocessBtn, &QPushButton::clicked, q,
                     [this] { q->stopSubprocessBench(); });

    ticker = new QTimer(q);
    ticker->setInterval(100);
    QObject::connect(ticker, &QTimer::timeout, q, [this] { tick(); });
    ticker->start();

    updateControls();
    updateProgress();
}

void BenchmarkPanel::Impl::setStatus(const QString& message) {
    status = message;
    if (statusLabel != nullptr) statusLabel->setText(message);
    if (statusCb) statusCb(message);
}

void BenchmarkPanel::Impl::updateControls() {
    const bool ready = backend != nullptr && backend->ready();
    if (runCaptureBtn != nullptr) runCaptureBtn->setEnabled(ready && !running);
    if (runPerceiveBtn != nullptr) runPerceiveBtn->setEnabled(ready && !running);
    if (abortBtn != nullptr) abortBtn->setEnabled(running);
    if (captureFramesSpin != nullptr) captureFramesSpin->setEnabled(!running);
    if (perceiveFramesSpin != nullptr) perceiveFramesSpin->setEnabled(!running);
    if (runSubprocessBtn != nullptr) runSubprocessBtn->setEnabled(!processRunning);
    if (stopSubprocessBtn != nullptr) stopSubprocessBtn->setEnabled(processRunning);
    if (exeEdit != nullptr) exeEdit->setEnabled(!processRunning);
    if (argsEdit != nullptr) argsEdit->setEnabled(!processRunning);
}

void BenchmarkPanel::Impl::updateProgress() {
    if (progressBar == nullptr) return;
    const int maxValue = std::max(1, total.load(std::memory_order_relaxed));
    progressBar->setRange(0, maxValue);
    progressBar->setValue(progress.load(std::memory_order_relaxed));
    progressBar->setFormat(QStringLiteral("%1 / %2").arg(progressBar->value()).arg(maxValue));
}

void BenchmarkPanel::Impl::applyStatsToTable() {
    if (table == nullptr) return;
    const BenchmarkStats stats[5] = {statsCapture, statsUia, statsCv, statsOcr, statsTotal};
    for (int row = 0; row < 5; ++row) {
        const double cells[5] = {stats[row].avg, stats[row].p50, stats[row].p95,
                                 stats[row].min, stats[row].max};
        for (int column = 0; column < 5; ++column) {
            if (QTableWidgetItem* item = table->item(row, column + 1)) {
                item->setText(stats[row].count > 0 ? statsCell(cells[column])
                                                   : QStringLiteral("—"));
            }
        }
    }
}

void BenchmarkPanel::Impl::startBench(const QString& newMode, int samples, bool perceive) {
    if (backend == nullptr || !backend->ready()) {
        setStatus(i18n::tr("引擎未就绪", "Engine not ready"));
        return;
    }
    if (running) return;
    mode = newMode;
    benchError.clear();
    timestamp = timestampNow();
    sampleCount = 0;
    hasResult = false;
    statsCapture = BenchmarkStats{};
    statsUia = BenchmarkStats{};
    statsCv = BenchmarkStats{};
    statsOcr = BenchmarkStats{};
    statsTotal = BenchmarkStats{};
    abort.store(false);
    finished.store(false);
    progress.store(0);
    total.store(samples);
    running = true;
    updateControls();
    updateProgress();
    applyStatsToTable();
    setStatus(i18n::tr("正在运行%1基准（%2 次采样）…", "Running the %1 benchmark (%2 samples)…")
                  .arg(perceive ? i18n::tr("感知", "perception") : i18n::tr("抓屏", "capture"))
                  .arg(samples));

    if (worker.joinable()) worker.join();
    worker = std::thread([this, samples, perceive]() {
        std::vector<double> captureValues;
        std::vector<double> uiaValues;
        std::vector<double> cvValues;
        std::vector<double> ocrValues;
        std::vector<double> totalValues;
        QString error;

        for (int i = 0; i < samples; ++i) {
            if (abort.load(std::memory_order_relaxed)) break;
            if (perceive) {
                BenchmarkSample sample;
                if (!backend->perceiveOnce(&sample, &error)) break;
                captureValues.push_back(sample.captureMs);
                uiaValues.push_back(sample.uiaMs);
                cvValues.push_back(sample.cvMs);
                ocrValues.push_back(sample.ocrMs);
                totalValues.push_back(sample.totalMs);
            } else {
                double captureMs = -1.0;
                if (!backend->captureOnce(&captureMs, &error)) break;
                captureValues.push_back(captureMs);
            }
            progress.store(i + 1, std::memory_order_relaxed);
        }

        statsCapture = computeBenchmarkStats(captureValues);
        if (perceive) {
            statsUia = computeBenchmarkStats(uiaValues);
            statsCv = computeBenchmarkStats(cvValues);
            statsOcr = computeBenchmarkStats(ocrValues);
            statsTotal = computeBenchmarkStats(totalValues);
        }
        sampleCount = static_cast<int>(captureValues.size());
        benchError = error;
        hasResult = sampleCount > 0;
        finished.store(true, std::memory_order_release);
    });
}

void BenchmarkPanel::Impl::finishBench() {
    if (worker.joinable()) worker.join();
    running = false;
    updateControls();
    updateProgress();
    applyStatsToTable();
    if (!hasResult) {
        setStatus(i18n::tr("基准未产生数据：%1", "The benchmark produced no data: %1")
                      .arg(benchError.isEmpty() ? i18n::tr("没有采样", "no samples collected") : benchError));
    } else {
        QString text = i18n::tr("%1 基准完成：%2 次采样", "%1 benchmark finished: %2 samples").arg(mode).arg(sampleCount);
        if (!benchError.isEmpty()) text += QStringLiteral("（%1）").arg(benchError);
        setStatus(text);
    }
    if (benchFinishedCb) benchFinishedCb(mode);
}

void BenchmarkPanel::Impl::tick() {
    if (!running) return;
    updateProgress();
    if (finished.load(std::memory_order_acquire)) finishBench();
}

void BenchmarkPanel::Impl::appendOutput(const QString& chunk) {
    outputBuffer += chunk;
    int newline = -1;
    while ((newline = outputBuffer.indexOf(QLatin1Char('\n'))) >= 0) {
        QString line = outputBuffer.left(newline);
        outputBuffer.remove(0, newline + 1);
        if (line.endsWith(QLatin1Char('\r'))) line.chop(1);
        rawLines.append(line);
        if (rawLines.size() > 2000) rawLines.removeFirst();
        parseLine(line);
    }
    if (subprocessLog != nullptr) {
        const int start = std::max(0, static_cast<int>(rawLines.size()) - 200);
        subprocessLog->setPlainText(rawLines.mid(start).join(QLatin1Char('\n')));
    }
}

void BenchmarkPanel::Impl::parseLine(const QString& line) {
    const QString trimmed = line.trimmed();
    if (trimmed.isEmpty()) return;

    static const struct {
        const char* token;
        bool ok;
        bool skipped;
    } markers[] = {{"[PASS]", true, false},
                   {"[SKIP]", false, true},
                   {"[FAIL]", false, false},
                   {"[WARN]", false, false},
                   {"[FATAL]", false, false}};

    for (const auto& marker : markers) {
        const int position = trimmed.indexOf(QLatin1String(marker.token));
        if (position < 0) continue;
        BenchCheck check;
        check.ok = marker.ok;
        check.skipped = marker.skipped;
        QString rest = trimmed.mid(position + static_cast<int>(std::strlen(marker.token)));
        if (rest.startsWith(QLatin1Char(' '))) rest.remove(0, 1);
        // Legacy printf format: "  [PASS] %-50s %s" (name padded to 50 columns,
        // then the detail). Fall back to "whole rest is the name" for shorter
        // lines that carry no detail.
        if (rest.size() > 50) {
            check.name = rest.left(50).trimmed();
            check.detail = rest.mid(50).trimmed();
        } else {
            check.name = rest.trimmed();
        }
        if (check.name.isEmpty()) check.name = QLatin1String(marker.token);
        if (!marker.ok && !marker.skipped && std::strcmp(marker.token, "[FATAL]") == 0 &&
            subprocessError.isEmpty()) {
            subprocessError = check.detail.isEmpty() ? check.name : check.detail;
        }
        checks.push_back(check);
        return;
    }

    if (trimmed.contains(QStringLiteral("=== benchmark:")) ||
        (trimmed.contains(QStringLiteral("checks passed")) &&
         trimmed.contains(QStringLiteral("benchmark")))) {
        summary = trimmed;
    }
}

BenchmarkPanel::BenchmarkPanel(QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>()) {
    impl_->build(this);
}

BenchmarkPanel::~BenchmarkPanel() {
    if (!impl_) return;
    impl_->abort.store(true);
    if (impl_->ticker != nullptr) impl_->ticker->stop();
    if (impl_->worker.joinable()) impl_->worker.join();
    if (impl_->process != nullptr && impl_->processRunning) {
        impl_->process->kill();
        impl_->process->waitForFinished(3000);
        impl_->processRunning = false;
    }
}

void BenchmarkPanel::attachEngine(pc::VisionEngine* engine, std::mutex* engineMutex) {
    impl_->engine = engine;
    impl_->engineMutex = engineMutex;
    if (engine != nullptr) {
        setBackend(std::make_unique<VisionBenchmarkBackend>(engine, engineMutex));
    } else {
        setBackend(nullptr);
    }
}

void BenchmarkPanel::setBackend(std::unique_ptr<BenchmarkBackend> backend) {
    if (impl_->running) {
        impl_->abort.store(true);
        if (impl_->worker.joinable()) impl_->worker.join();
        impl_->running = false;
    }
    impl_->backend = std::move(backend);
    if (impl_->backend == nullptr) {
        impl_->setStatus(i18n::tr("未连接本地引擎", "Not connected to the local engine"));
    } else {
        impl_->setStatus(i18n::tr("已连接基准后端", "Benchmark backend connected"));
    }
    impl_->updateControls();
}

BenchmarkBackend* BenchmarkPanel::backend() const { return impl_->backend.get(); }

bool BenchmarkPanel::engineReady() const {
    return impl_->backend != nullptr && impl_->backend->ready();
}

void BenchmarkPanel::setCaptureFrames(int frames) {
    impl_->captureFramesSpin->setValue(std::max(5, std::min(600, frames)));
}

int BenchmarkPanel::captureFrames() const { return impl_->captureFramesSpin->value(); }

void BenchmarkPanel::setPerceiveFrames(int frames) {
    impl_->perceiveFramesSpin->setValue(std::max(1, std::min(200, frames)));
}

int BenchmarkPanel::perceiveFrames() const { return impl_->perceiveFramesSpin->value(); }

bool BenchmarkPanel::runCaptureBench(int frames) {
    const int count = frames > 0 ? frames : impl_->captureFramesSpin->value();
    impl_->startBench(QStringLiteral("capture"), std::max(5, std::min(600, count)), false);
    return impl_->running;
}

bool BenchmarkPanel::runPerceiveBench(int frames) {
    const int count = frames > 0 ? frames : impl_->perceiveFramesSpin->value();
    impl_->startBench(QStringLiteral("perceive"), std::max(1, std::min(200, count)), true);
    return impl_->running;
}

void BenchmarkPanel::abortBench() {
    if (!impl_->running) return;
    impl_->abort.store(true);
    impl_->setStatus(i18n::tr("正在中止基准…", "Aborting the benchmark…"));
}

bool BenchmarkPanel::benchRunning() const { return impl_->running; }

int BenchmarkPanel::benchProgress() const { return impl_->progress.load(); }

int BenchmarkPanel::benchTotal() const { return impl_->total.load(); }

QString BenchmarkPanel::benchMode() const { return impl_->mode; }

bool BenchmarkPanel::hasBenchResult() const { return impl_->hasResult; }

BenchmarkStats BenchmarkPanel::statsFor(const QString& metric) const {
    const QString key = metric.trimmed().toLower();
    if (key == QStringLiteral("capture")) return impl_->statsCapture;
    if (key == QStringLiteral("uia")) return impl_->statsUia;
    if (key == QStringLiteral("cv")) return impl_->statsCv;
    if (key == QStringLiteral("ocr")) return impl_->statsOcr;
    if (key == QStringLiteral("total")) return impl_->statsTotal;
    return BenchmarkStats{};
}

QString BenchmarkPanel::lastBenchError() const { return impl_->benchError; }

QString BenchmarkPanel::lastBenchTimestamp() const { return impl_->timestamp; }

QString BenchmarkPanel::lastResultJsonText() const {
    if (!impl_->hasResult) return QString();
    QJsonObject root;
    root.insert(QStringLiteral("mode"), impl_->mode);
    root.insert(QStringLiteral("timestamp"), impl_->timestamp);
    root.insert(QStringLiteral("samples"), impl_->sampleCount);
    auto addStats = [&root](const QString& key, const BenchmarkStats& stats) {
        QJsonObject object;
        object.insert(QStringLiteral("avg"), stats.avg);
        object.insert(QStringLiteral("p50"), stats.p50);
        object.insert(QStringLiteral("p95"), stats.p95);
        object.insert(QStringLiteral("min"), stats.min);
        object.insert(QStringLiteral("max"), stats.max);
        root.insert(key, object);
    };
    addStats(QStringLiteral("capture"), impl_->statsCapture);
    addStats(QStringLiteral("uia"), impl_->statsUia);
    addStats(QStringLiteral("cv"), impl_->statsCv);
    addStats(QStringLiteral("ocr"), impl_->statsOcr);
    addStats(QStringLiteral("total"), impl_->statsTotal);
    root.insert(QStringLiteral("error"), impl_->benchError);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Indented));
}

bool BenchmarkPanel::saveLastResultJson(const QString& path, QString* error) {
    if (!impl_->hasResult) {
        if (error != nullptr) *error = i18n::tr("没有可保存的基准结果", "There is no benchmark result to save");
        return false;
    }
    const QString target = path.trimmed().isEmpty() ? defaultJsonPath() : path;
    QDir().mkpath(QFileInfo(target).absolutePath());
    QSaveFile file(target);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        if (error != nullptr) *error = file.errorString();
        return false;
    }
    file.write(lastResultJsonText().toUtf8());
    if (!file.commit()) {
        if (error != nullptr) *error = file.errorString();
        return false;
    }
    return true;
}

QString BenchmarkPanel::defaultJsonPath() const {
    return QDir(QDir::currentPath())
        .filePath(QStringLiteral("UserData/bench_%1.json").arg(timestampNow()));
}

bool BenchmarkPanel::waitForBench(int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (!impl_->running) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return !impl_->running;
}

void BenchmarkPanel::setBenchmarkExecutable(const QString& executablePath) {
    impl_->explicitExecutable = executablePath.trimmed();
    if (impl_->exeEdit != nullptr) impl_->exeEdit->setText(impl_->explicitExecutable);
}

QString BenchmarkPanel::benchmarkExecutable() const {
    if (!impl_->explicitExecutable.isEmpty()) return impl_->explicitExecutable;
    return defaultBenchmarkExecutable();
}

void BenchmarkPanel::setSubprocessArguments(const QStringList& arguments) {
    impl_->arguments = arguments;
    if (impl_->argsEdit != nullptr) {
        impl_->argsEdit->setText(arguments.join(QLatin1Char(' ')));
    }
}

QStringList BenchmarkPanel::subprocessArguments() const {
    if (!impl_->arguments.isEmpty()) return impl_->arguments;
    return QStringList({QStringLiteral("--frames"), QStringLiteral("3")});
}

bool BenchmarkPanel::startSubprocessBench() {
    if (impl_->processRunning) return false;
    const QString executable = benchmarkExecutable();
    if (executable.isEmpty()) {
        impl_->subprocessError =
            i18n::tr("找不到 paperclip_benchmark.exe：请先设置基准测试可执行文件", "paperclip_benchmark.exe was not found. Set the benchmark executable first.");
        impl_->setStatus(impl_->subprocessError);
        return false;
    }
    if (!QFileInfo(executable).isFile()) {
        impl_->subprocessError = i18n::tr("可执行文件不存在: %1", "Executable not found: %1").arg(executable);
        impl_->setStatus(impl_->subprocessError);
        return false;
    }

    const QStringList arguments = subprocessArguments();
    impl_->checks.clear();
    impl_->rawLines.clear();
    impl_->outputBuffer.clear();
    impl_->summary.clear();
    impl_->subprocessError.clear();
    impl_->processCrashed = false;
    impl_->exitCode = -1;
    if (impl_->subprocessLog != nullptr) impl_->subprocessLog->clear();

    impl_->process = std::make_unique<QProcess>();
    QProcess* process = impl_->process.get();
    process->setProgram(executable);
    process->setArguments(arguments);
    process->setProcessChannelMode(QProcess::MergedChannels);
    process->setWorkingDirectory(QFileInfo(executable).absolutePath());

    QObject::connect(process, &QProcess::readyReadStandardOutput, this, [this] {
        impl_->appendOutput(QString::fromLocal8Bit(impl_->process->readAllStandardOutput()));
    });
    QObject::connect(process, &QProcess::errorOccurred, this,
                     [this](QProcess::ProcessError processError) {
                         if (processError != QProcess::FailedToStart) return;
                         if (impl_->process != nullptr) {
                             impl_->subprocessError = i18n::tr("进程启动失败: %1", "Could not start the process: %1")
                                                          .arg(impl_->process->errorString());
                         } else {
                             impl_->subprocessError = i18n::tr("进程启动失败", "Could not start the process");
                         }
                         impl_->processRunning = false;
                         impl_->setStatus(impl_->subprocessError);
                         impl_->updateControls();
                     });
    QObject::connect(
        process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
        [this](int exitCode, QProcess::ExitStatus exitStatus) {
            if (impl_->process != nullptr) {
                impl_->appendOutput(
                    QString::fromLocal8Bit(impl_->process->readAllStandardOutput()));
            }
            impl_->processRunning = false;
            impl_->exitCode = exitCode;
            impl_->processCrashed = exitStatus == QProcess::CrashExit;
            const bool crashed = impl_->processCrashed;
            if (!impl_->summary.isEmpty()) {
                impl_->subprocessSummaryLabel->setText(impl_->summary);
                impl_->setStatus(i18n::tr("验收基准结束：%1", "Acceptance benchmark finished: %1").arg(impl_->summary));
            } else {
                impl_->subprocessSummaryLabel->setText(
                    i18n::tr("退出码 %1", "Exit code %1").arg(exitCode));
                impl_->setStatus(crashed ? i18n::tr("验收基准进程崩溃", "The acceptance benchmark process crashed")
                                         : i18n::tr("验收基准结束（exit %1）", "Acceptance benchmark finished (exit %1)")
                                               .arg(exitCode));
            }
            impl_->updateControls();
            if (impl_->subprocessFinishedCb) {
                impl_->subprocessFinishedCb(exitCode, crashed);
            }
        });

    impl_->processRunning = true;
    impl_->updateControls();
    impl_->setStatus(i18n::tr("正在启动验收基准…", "Starting the acceptance benchmark…"));
    process->start();
    if (!process->waitForStarted(5000)) {
        impl_->processRunning = false;
        impl_->subprocessError = i18n::tr("无法启动进程: %1", "Could not launch the process: %1").arg(process->errorString());
        impl_->setStatus(impl_->subprocessError);
        impl_->updateControls();
        return false;
    }
    impl_->setStatus(i18n::tr("验收基准运行中（%1 %2）", "Acceptance benchmark running (%1 %2)")
                         .arg(QFileInfo(executable).fileName())
                         .arg(arguments.join(QLatin1Char(' '))));
    return true;
}

void BenchmarkPanel::stopSubprocessBench() {
    if (!impl_->processRunning || impl_->process == nullptr) return;
    impl_->process->kill();
    impl_->process->waitForFinished(3000);
    impl_->processRunning = false;
    impl_->setStatus(i18n::tr("已停止验收基准进程", "Stopped the acceptance benchmark process"));
    impl_->updateControls();
}

bool BenchmarkPanel::subprocessRunning() const { return impl_->processRunning; }

const std::vector<BenchCheck>& BenchmarkPanel::subprocessChecks() const {
    return impl_->checks;
}

QString BenchmarkPanel::subprocessSummary() const { return impl_->summary; }

int BenchmarkPanel::subprocessExitCode() const { return impl_->exitCode; }

QString BenchmarkPanel::subprocessOutputText() const {
    return impl_->rawLines.join(QLatin1Char('\n'));
}

bool BenchmarkPanel::waitForSubprocess(int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (!impl_->processRunning) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return !impl_->processRunning;
}

QString BenchmarkPanel::lastSubprocessError() const { return impl_->subprocessError; }

QString BenchmarkPanel::statusMessage() const { return impl_->status; }

void BenchmarkPanel::setStatusMessage(const QString& message) { impl_->setStatus(message); }

QString BenchmarkPanel::defaultBenchmarkExecutable() {
    const QString path =
        QDir(QCoreApplication::applicationDirPath())
            .filePath(QStringLiteral("paperclip_benchmark.exe"));
    return QFileInfo(path).isFile() ? path : QString();
}

void BenchmarkPanel::setStatusCallback(std::function<void(const QString&)> callback) {
    impl_->statusCb = std::move(callback);
}

void BenchmarkPanel::setBenchFinishedCallback(std::function<void(const QString&)> callback) {
    impl_->benchFinishedCb = std::move(callback);
}

void BenchmarkPanel::setSubprocessFinishedCallback(std::function<void(int, bool)> callback) {
    impl_->subprocessFinishedCb = std::move(callback);
}

// ===========================================================================
// DiagnosticsPanel
// ===========================================================================

struct DiagnosticsPanel::Impl {
    QTabWidget* tabs = nullptr;
    RecorderPanel* recorder = nullptr;
    BenchmarkPanel* benchmark = nullptr;
};

DiagnosticsPanel::DiagnosticsPanel(QWidget* parent)
    : QWidget(parent), impl_(std::make_unique<Impl>()) {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    impl_->tabs = new QTabWidget(this);
    impl_->recorder = new RecorderPanel(impl_->tabs);
    impl_->benchmark = new BenchmarkPanel(impl_->tabs);
    impl_->tabs->addTab(impl_->recorder, i18n::tr("录制器", "Recorder"));
    impl_->tabs->addTab(impl_->benchmark, i18n::tr("基准测试", "Benchmarks"));
    layout->addWidget(impl_->tabs);
}

DiagnosticsPanel::~DiagnosticsPanel() = default;

void DiagnosticsPanel::attachEngine(pc::VisionEngine* engine, std::mutex* engineMutex) {
    impl_->recorder->attachEngine(engine, engineMutex);
    impl_->benchmark->attachEngine(engine, engineMutex);
}

RecorderPanel* DiagnosticsPanel::recorderPanel() const { return impl_->recorder; }

BenchmarkPanel* DiagnosticsPanel::benchmarkPanel() const { return impl_->benchmark; }

bool DiagnosticsPanel::engineReady() const {
    return impl_->recorder->engineReady() || impl_->benchmark->engineReady();
}

}  // namespace pc::qtstudio
