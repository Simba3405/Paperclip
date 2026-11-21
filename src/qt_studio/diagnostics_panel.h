// paperclip/src/qt_studio/diagnostics_panel.h
// =============================================================================
// Independent Qt Widgets diagnostics: macro recorder/replay + benchmark.
//
// Migrated from the legacy Studio panels (src/studio/panels_ops.cpp:314-837)
// into self-contained widgets so any Qt host (the Studio or an isolated test
// fixture) can embed them without the Studio shell.
//
// Constructor contract
// --------------------
//   RecorderPanel(QWidget* parent = nullptr)
//   BenchmarkPanel(QWidget* parent = nullptr)
//   DiagnosticsPanel(QWidget* parent = nullptr)
//     Container with "Recorder" and "Benchmark" tabs; parent uses the usual Qt
//     ownership. Any backend injected with setBackend() is owned by the panel.
//
// No Q_OBJECT in this header on purpose: like the other qt_studio panels this
// widget uses std::function host hooks and lambda connections, so the target
// that compiles diagnostics_panel.cpp does NOT need AUTOMOC.
//
// Replay injects REAL input. RecorderPanel will not replay unless
//   (a) the inline confirmation checkbox is armed (replayConfirmationArmed()),
//   (b) the optional host hook setReplayConfirmationHook() (e.g. a QMessageBox)
//       returns true when one is installed.
// The injectable MacroBackend/BenchmarkBackend interfaces let tests replace the
// engine entirely. BenchmarkPanel's subprocess mode never drives applications
// by itself: it only launches the explicit executable + arguments the host
// passes. The legacy acceptance tool (paperclip_benchmark.exe) does drive a real
// target, so running it stays an explicit, opt-in action.
//
// Integration: compile diagnostics_panel.cpp into the Qt host target and link
// pc_vision ("paperclip/vision/*.h" headers). That is the only wiring needed;
// this header owns no global state and registers no MetaTypes.
// =============================================================================
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <QString>
#include <QStringList>
#include <QWidget>

#include "paperclip/vision/memory.h"
#include "paperclip/vision/recorder.h"

class QCheckBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QProcess;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTabWidget;
class QTimer;

namespace pc {
class VisionEngine;
}  // namespace pc

namespace pc::qtstudio {

// ---------------------------------------------------------------------------
// Benchmark data
// ---------------------------------------------------------------------------

// One perception pass: per-phase timings copied from pc::Snapshot. A negative
// value means "phase not measured / not available".
struct BenchmarkSample {
    double captureMs = -1.0;
    double uiaMs = -1.0;
    double cvMs = -1.0;
    double ocrMs = -1.0;
    double totalMs = -1.0;
};

// Aggregate timings over the samples collected by one benchmark run.
struct BenchmarkStats {
    int count = 0;
    double avg = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double min = 0.0;
    double max = 0.0;
};

// One parsed line of the subprocess acceptance tool output.
struct BenchCheck {
    bool ok = false;
    bool skipped = false;
    QString name;
    QString detail;
};

// ---------------------------------------------------------------------------
// Macro backend
// ---------------------------------------------------------------------------

// Engine-independent recorder/replay surface used by RecorderPanel. The real
// implementation (VisionMacroBackend) wraps pc::VisionEngine; tests inject a
// fake so the panel can be exercised without touching a desktop.
class MacroBackend {
public:
    virtual ~MacroBackend() = default;

    virtual bool ready() const = 0;
    virtual bool recording() const = 0;

    virtual bool startRecording(const pc::RecordOptions& options, QString* error) = 0;
    // Always returns the captured macro; empty name means "nothing recorded".
    virtual pc::Macro stopRecording() = 0;
    virtual int recordedEventCount() const = 0;

    virtual std::vector<std::string> listMacros(QString* error) = 0;
    virtual bool loadMacro(const std::string& name, pc::Macro* macro, QString* error) = 0;
    virtual bool saveMacro(const pc::Macro& macro, QString* error) = 0;
    virtual bool deleteMacro(const std::string& name, QString* error) = 0;

    // May block for the macro duration; called from the panel's replay thread.
    // Implementations must stop at the next step boundary when *abort is true.
    virtual pc::ReplayResult playMacro(const pc::Macro& macro,
                                       const pc::ReplayOptions& options,
                                       std::atomic<bool>* abort) = 0;
};

// Real backend: recorder(), memory() and MacroPlayer over a pc::VisionEngine.
// All engine access is serialised with the optional engine mutex the host also
// uses for its own engine calls: read-only UI operations use try_lock (and
// report "引擎忙，稍后重试"), replay takes the lock blocking on its worker
// thread.
class VisionMacroBackend final : public MacroBackend {
public:
    explicit VisionMacroBackend(pc::VisionEngine* engine,
                                std::mutex* engineMutex = nullptr);
    ~VisionMacroBackend() override;

    bool ready() const override;
    bool recording() const override;
    bool startRecording(const pc::RecordOptions& options, QString* error) override;
    pc::Macro stopRecording() override;
    int recordedEventCount() const override;
    std::vector<std::string> listMacros(QString* error) override;
    bool loadMacro(const std::string& name, pc::Macro* macro, QString* error) override;
    bool saveMacro(const pc::Macro& macro, QString* error) override;
    bool deleteMacro(const std::string& name, QString* error) override;
    pc::ReplayResult playMacro(const pc::Macro& macro,
                               const pc::ReplayOptions& options,
                               std::atomic<bool>* abort) override;

private:
    bool lockIdle(std::unique_lock<std::mutex>& lock, QString* error);
    bool checkReady(QString* error) const;

    pc::VisionEngine* engine_ = nullptr;
    std::mutex* engineMutex_ = nullptr;
};

// ---------------------------------------------------------------------------
// RecorderPanel
// ---------------------------------------------------------------------------

// Records a macro through the local engine, lists/deletes saved macros, and
// replays one with speed / checkpoint / user-input options. Replay runs on a
// background thread and is polled on the GUI thread, so the window stays
// responsive. All mutating methods return false with statusMessage() set when
// they refuse (not ready, recorder busy, replay not confirmed, ...).
class RecorderPanel final : public QWidget {
public:
    explicit RecorderPanel(QWidget* parent = nullptr);
    ~RecorderPanel() override;

    // Host wiring. attachEngine(nullptr, nullptr) detaches; the panel then
    // stays disabled until a backend is available.
    void attachEngine(pc::VisionEngine* engine, std::mutex* engineMutex = nullptr);
    void setBackend(std::unique_ptr<MacroBackend> backend);
    MacroBackend* backend() const;
    bool engineReady() const;
    bool recording() const;

    // Programmatic equivalents of the buttons (also used by tests).
    bool startRecording();
    bool stopRecording();
    bool deleteMacro(const QString& name);
    void refreshMacros();
    bool selectMacro(const QString& name);
    QStringList macroNames() const;
    QString selectedMacroName() const;
    QString macroDetailText() const;
    int recordedEventCount() const;

    // Replay gating: both the checkbox arm and, when installed, the host hook
    // must approve. The hook receives (macro name, human summary) and owns the
    // actual dialog (default UI uses the inline checkbox only).
    void setReplayConfirmationArmed(bool armed);
    bool replayConfirmationArmed() const;
    void setReplayConfirmationHook(
        std::function<bool(const QString& macroName, const QString& summary)> hook);
    bool replayConfirmedByHost(const QString& macroName, const QString& summary) const;

    bool startReplay();
    void abortReplay();
    bool replayRunning() const;
    bool hasReplayResult() const;
    pc::ReplayResult lastReplayResult() const;
    QString replayResultText() const;
    // Spins the Qt event loop until the replay thread finishes (tests).
    bool waitForReplay(int timeoutMs = 15000);

    // Options edited by the widgets. RecordOptions::name is kept in sync with
    // the macro-name input when startRecording() is called.
    pc::RecordOptions recordOptions() const;
    void setRecordOptions(const pc::RecordOptions& options);
    pc::ReplayOptions replayOptions() const;
    void setReplayOptions(const pc::ReplayOptions& options);

    QString statusMessage() const;
    void setStatusMessage(const QString& message);

    // Host callbacks (all invoked on the GUI thread).
    void setStatusCallback(std::function<void(const QString&)> callback);
    void setRecordingStateCallback(std::function<void(bool recording)> callback);
    void setReplayFinishedCallback(std::function<void(const pc::ReplayResult&)> callback);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// Benchmark backend
// ---------------------------------------------------------------------------

// Engine-independent benchmark surface used by BenchmarkPanel.
class BenchmarkBackend {
public:
    virtual ~BenchmarkBackend() = default;

    virtual bool ready() const = 0;
    // Timed single screen grab. Called from the panel's benchmark thread.
    virtual bool captureOnce(double* captureMs, QString* error) = 0;
    // One perceiveQuick() pass; fills per-phase timings.
    virtual bool perceiveOnce(BenchmarkSample* sample, QString* error) = 0;
};

// Real backend over a local pc::VisionEngine. capture()/perceiveQuick() are
// called from the benchmark worker thread; the optional host engine mutex (if
// any) is taken around those calls.
class VisionBenchmarkBackend final : public BenchmarkBackend {
public:
    explicit VisionBenchmarkBackend(pc::VisionEngine* engine,
                                    std::mutex* engineMutex = nullptr);
    ~VisionBenchmarkBackend() override;

    bool ready() const override;
    bool captureOnce(double* captureMs, QString* error) override;
    bool perceiveOnce(BenchmarkSample* sample, QString* error) override;

private:
    pc::VisionEngine* engine_ = nullptr;
    std::mutex* engineMutex_ = nullptr;
};

// ---------------------------------------------------------------------------
// BenchmarkPanel
// ---------------------------------------------------------------------------

// Two independent benchmark modes:
//  1) Local-engine benchmark: timed screen grabs and perceiveQuick() passes on
//     a background thread, with avg/p50/p95/min/max rows for capture/uia/cv/
//     ocr/total. JSON export reuses the legacy Studio schema (mode, timestamp,
//     samples, five stat objects, error) but is only written when the host
//     calls saveLastResultJson(); nothing is auto-saved to disk.
//  2) Subprocess acceptance benchmark: runs the explicit executable + explicit
//     argument list through QProcess (no shell), parses the legacy
//     "[PASS]/[SKIP]/[FAIL]" lines plus the "=== benchmark: N/M checks passed"
//     summary, and keeps a capped output tail. This mode never selects a
//     target application itself, so the host stays in control of what runs.
class BenchmarkPanel final : public QWidget {
public:
    explicit BenchmarkPanel(QWidget* parent = nullptr);
    ~BenchmarkPanel() override;

    void attachEngine(pc::VisionEngine* engine, std::mutex* engineMutex = nullptr);
    void setBackend(std::unique_ptr<BenchmarkBackend> backend);
    BenchmarkBackend* backend() const;
    bool engineReady() const;

    // ---- local benchmark ---------------------------------------------------
    void setCaptureFrames(int frames);
    int captureFrames() const;
    void setPerceiveFrames(int frames);
    int perceiveFrames() const;

    bool runCaptureBench(int frames = -1);
    bool runPerceiveBench(int frames = -1);
    void abortBench();
    bool benchRunning() const;
    int benchProgress() const;
    int benchTotal() const;
    QString benchMode() const;
    bool hasBenchResult() const;
    BenchmarkStats statsFor(const QString& metric) const;
    QString lastBenchError() const;
    QString lastBenchTimestamp() const;
    QString lastResultJsonText() const;
    bool saveLastResultJson(const QString& path, QString* error = nullptr);
    // Suggested default path (UserData/bench_<mode>_<stamp>.json); never written
    // unless the host calls saveLastResultJson().
    QString defaultJsonPath() const;
    // Spins the Qt event loop until the benchmark thread finishes (tests).
    bool waitForBench(int timeoutMs = 120000);

    // ---- subprocess acceptance benchmark ----------------------------------
    void setBenchmarkExecutable(const QString& executablePath);
    QString benchmarkExecutable() const;
    // The exact argument list; an empty list means "use the safe default"
    // (--frames 3, no OCR/CV/UIA toggles touched). Pass e.g. {"--frames","5"}.
    void setSubprocessArguments(const QStringList& arguments);
    QStringList subprocessArguments() const;
    bool startSubprocessBench();
    void stopSubprocessBench();
    bool subprocessRunning() const;
    const std::vector<BenchCheck>& subprocessChecks() const;
    QString subprocessSummary() const;
    int subprocessExitCode() const;
    QString subprocessOutputText() const;
    bool waitForSubprocess(int timeoutMs = 30000);
    QString lastSubprocessError() const;

    QString statusMessage() const;
    void setStatusMessage(const QString& message);

    // Resolves <app dir>/paperclip_benchmark.exe when present, else "".
    static QString defaultBenchmarkExecutable();

    // Host callbacks (all invoked on the GUI thread).
    void setStatusCallback(std::function<void(const QString&)> callback);
    void setBenchFinishedCallback(std::function<void(const QString& mode)> callback);
    void setSubprocessFinishedCallback(
        std::function<void(int exitCode, bool crashed)> callback);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// DiagnosticsPanel
// ---------------------------------------------------------------------------

// Tab container that hosts both diagnostic panels; attachEngine() forwards to
// both so the host only wires the engine once.
class DiagnosticsPanel final : public QWidget {
public:
    explicit DiagnosticsPanel(QWidget* parent = nullptr);
    ~DiagnosticsPanel() override;

    void attachEngine(pc::VisionEngine* engine, std::mutex* engineMutex = nullptr);
    RecorderPanel* recorderPanel() const;
    BenchmarkPanel* benchmarkPanel() const;
    bool engineReady() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace pc::qtstudio
