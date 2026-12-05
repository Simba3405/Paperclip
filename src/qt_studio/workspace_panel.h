// paperclip/src/qt_studio/workspace_panel.h
//
// Reusable Qt6 Widgets panels: workspace file browser/preview + local log viewer.
//
// This module is a Widgets-native port of the legacy ImGui Studio panels
// (`FilesPanel` in src/studio/studio_chat.cpp and `LogPanel` in
// src/studio/panels.cpp). It intentionally has no dependency on ImGui, on the
// legacy desktop app or on pc::core, so any Qt Widgets frontend can drop it in:
//
//     #include "qt_studio/workspace_panel.h"
//     auto* files = new pc::qtstudio::WorkspacePanel(splitter);
//     files->setRootPath(QDir::currentPath());
//     auto* logs = new pc::qtstudio::LogPanel(splitter);
//     QObject::connect(cliProcess, &QProcess::readyReadStandardOutput, ...);
//
// No Q_OBJECT is used (host hooks are std::function callbacks), therefore the
// target does NOT need AUTOMOC. Link only Qt6::Widgets (Core/Gui transitive).
//
// Task notes: read-only by design. The workspace panel never writes/deletes/
// renames files; it only lists a directory and previews one file at a time.
#pragma once

#include <QWidget>

#include <QColor>
#include <QString>

#include <deque>
#include <functional>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
class QSplitter;
class QTextEdit;

namespace pc::qtstudio {

// Mirrors pc::LogLevel ordering so hosts can cast the core enum directly.
enum class LogSeverity : int {
    Trace = 0,
    Debug = 1,
    Info = 2,
    Warn = 3,
    Error = 4,
};

// ---------------------------------------------------------------------------
// WorkspacePanel
//
// Constructor contract:
//   explicit WorkspacePanel(QWidget* parent = nullptr);
//     * starts at QDir::currentPath(); call setRootPath() to point it elsewhere;
//     * lists at most 60 directories and 200 files (legacy parity), sorted
//       case-insensitively with directories first;
//     * previews at most 64 KiB of the selected file (truncation notice
//       appended); binary files are reported instead of rendered;
//     * setInsertCallback() lets the host receive (absolutePath, previewText)
//       when the user presses 「插入到对话」 — the module itself never writes
//       to the chat or to disk. Callback may be null (button stays disabled).
//   The widget owns its child widgets and is safe to delete with its parent.
// ---------------------------------------------------------------------------
class WorkspacePanel final : public QWidget {
public:
    explicit WorkspacePanel(QWidget* parent = nullptr);
    ~WorkspacePanel() override;

    // Absolute, cleaned path. Empty input falls back to QDir::currentPath().
    void setRootPath(const QString& absolutePath);
    QString rootPath() const;

    // Re-scan the root directory; also called by setRootPath() and constructor.
    void refresh();

    // Host hook for 「插入到对话」. Receives the absolute path and the preview
    // text exactly as shown (already truncated to 64 KiB by the panel).
    void setInsertCallback(std::function<void(const QString& path, const QString& content)> callback);

    QString currentPreviewPath() const;
    QString currentPreviewText() const;
    void clearPreview();

    // Point the panel at `absolutePath` and preview it. A file outside the current
    // root reparents the panel to its folder, so chat file links stay clickable even
    // when the agent edits a path outside the selected workspace. Returns false when
    // the file cannot be previewed (missing, binary or unreadable) - the panel still
    // navigates and reports the reason in its status line.
    bool showFile(const QString& absolutePath);

private:
    void buildUi();
    void populateList();
    void loadPreview(const QString& absolutePath);
    void updatePreviewChrome();
    void triggerInsert();

    QLabel* m_pathLabel = nullptr;
    QPushButton* m_refreshButton = nullptr;
    QPushButton* m_insertButton = nullptr;
    QLabel* m_previewPathLabel = nullptr;
    QLabel* m_statusLabel = nullptr;
    QSplitter* m_splitter = nullptr;
    QListWidget* m_list = nullptr;
    QPlainTextEdit* m_preview = nullptr;

    QString m_rootPath;
    QString m_previewPath;
    QString m_previewText;
    bool m_previewIsError = false;
    std::function<void(const QString&, const QString&)> m_insertCallback;
};

// ---------------------------------------------------------------------------
// LogPanel
//
// Constructor contract:
//   explicit LogPanel(QWidget* parent = nullptr);
//     * in-memory ring buffer, default 800 entries (setMaxEntries to change);
//     * level filter defaults to Debug (Trace is hidden), matching legacy;
//     * auto-scroll is on and only sticks when the view was already at the
//       bottom before the update, so manual scrolling is never fought;
//     * host feeds data with
//           appendLine(LogSeverity::Info, "agent", "started");
//       or appendRawLine("[cli] raw QProcess line") which guesses severity
//       (error/failed/失败 => Error, warn/警告 => Warn, debug => Debug,
//       trace => Trace, otherwise Info) and tag (leading "[tag]" if present);
//     * clear() empties only this panel's ring/view; it does not touch the
//       process or the core logger. The host may also clear pc::Logger itself.
//   The widget owns its child widgets and is safe to delete with its parent.
// ---------------------------------------------------------------------------
class LogPanel final : public QWidget {
public:
    explicit LogPanel(QWidget* parent = nullptr);
    ~LogPanel() override;

    void appendLine(LogSeverity severity, const QString& tag, const QString& text);
    void appendRawLine(const QString& rawLine);

    // Convenience for QProcess streams whose readyRead chunk is not line
    // aligned: buffers a trailing partial line internally and flushes it on the
    // next chunk. Call flushOutput() when the process finishes so the last
    // unterminated line is still shown.
    void appendOutputChunk(const QString& chunk);
    void flushOutput();

    void clear();
    void setMaxEntries(int maxEntries);
    int maxEntries() const;
    int entryCount() const;

    // Theme hook: the log body colour used to be captured from the palette at construction,
    // i.e. before the paper theme (and especially the dark theme) was applied, so every
    // INFO line stayed near-black on a #2A3033 pane. The window now pushes the theme inks.
    void setTheme(const QColor& ink, const QColor& accent);

    // Applies current filter/level to the view (called automatically).
    void rebuildView();

private:
    struct Entry {
        LogSeverity severity = LogSeverity::Info;
        QString tag;
        QString text;
        qint64 timestampMs = 0;
    };

    void buildUi();
    bool passesFilter(const Entry& entry) const;
    void appendEntryToView(const Entry& entry);
    void updateCountLabel();
    bool isAtBottom() const;
    void onFilterChanged();

    QComboBox* m_levelCombo = nullptr;
    QCheckBox* m_autoScroll = nullptr;
    QLineEdit* m_filterEdit = nullptr;
    QLabel* m_countLabel = nullptr;
    QPushButton* m_clearButton = nullptr;
    QTextEdit* m_view = nullptr;

    std::deque<Entry> m_entries;
    QString m_partialOutput;
    int m_maxEntries = 800;
    QColor m_bodyColor;  // theme ink, resolved per paint when no theme hook has run yet
    QColor m_tagColor;   // theme accent for the [tag] column
    bool m_hasTheme = false;
};

}  // namespace pc::qtstudio
