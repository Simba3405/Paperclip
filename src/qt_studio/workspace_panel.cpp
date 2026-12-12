// paperclip/src/qt_studio/workspace_panel.cpp
//
// See workspace_panel.h for the constructor contracts and integration notes.
// Legacy parity references:
//   * FilesPanel  — src/studio/studio_chat.cpp:3985-4048
//   * LogPanel    — src/studio/panels.cpp:391-451
//     (level filter, auto-scroll, clear, filter box, ring buffer, colors)
//
// This translation unit is self-contained: it includes only Qt and the module
// header, and never writes to the filesystem.
#include "qt_studio/workspace_panel.h"
#include "qt_studio/i18n.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSplitter>
#include <QTextCursor>
#include <QTextEdit>
#include <QVBoxLayout>

#include <algorithm>
#include <deque>

// Localisation short-hand (see qt_studio/i18n.h).
namespace i18n = pc::qtstudio;

namespace pc::qtstudio {
namespace {

QFont monospaceFont() {
    QFont font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    if (font.pointSize() > 0) font.setPointSize(std::max(9, font.pointSize()));
    return font;
}

// Legacy caps: 60 directories, 200 files, 64 KiB preview, 800 log records.
constexpr int kMaxDirectories = 60;
constexpr int kMaxFiles = 200;
constexpr qint64 kMaxPreviewBytes = 64 * 1024;
constexpr int kDefaultLogEntries = 800;
constexpr int kMinLogEntries = 16;

QString elided(const QString& text, int pixels, const QFont& font) {
    return QFontMetrics(font).elidedText(text, Qt::ElideMiddle, pixels);
}

QColor logColor(LogSeverity severity, bool darkUi, const QColor& bodyColor) {
    switch (severity) {
    case LogSeverity::Trace:
        return darkUi ? QColor(100, 116, 139) : QColor(148, 163, 184);
    case LogSeverity::Debug:
        return darkUi ? QColor(148, 163, 184) : QColor(100, 116, 139);
    case LogSeverity::Info:
        return bodyColor;
    case LogSeverity::Warn:
        return darkUi ? QColor(251, 191, 36) : QColor(180, 83, 9);
    case LogSeverity::Error:
        return darkUi ? QColor(248, 113, 113) : QColor(185, 28, 28);
    }
    return bodyColor;
}

LogSeverity guessSeverity(const QString& lower) {
    if (lower.contains(QStringLiteral("error")) || lower.contains(QStringLiteral("failed")) ||
        lower.contains(QStringLiteral("失败")) || lower.contains(QStringLiteral("异常"))) {
        return LogSeverity::Error;
    }
    if (lower.contains(QStringLiteral("warn")) || lower.contains(QStringLiteral("警告"))) {
        return LogSeverity::Warn;
    }
    if (lower.contains(QStringLiteral("debug"))) return LogSeverity::Debug;
    if (lower.contains(QStringLiteral("trace"))) return LogSeverity::Trace;
    return LogSeverity::Info;
}

QString severityName(LogSeverity severity) {
    switch (severity) {
    case LogSeverity::Trace:
        return QStringLiteral("Trace");
    case LogSeverity::Debug:
        return QStringLiteral("Debug");
    case LogSeverity::Info:
        return QStringLiteral("Info");
    case LogSeverity::Warn:
        return QStringLiteral("Warn");
    case LogSeverity::Error:
        return QStringLiteral("Error");
    }
    return QStringLiteral("Info");
}

QString htmlEscapedWithBreaks(const QString& text) {
    QString escaped = text.toHtmlEscaped();
    escaped.replace(QLatin1Char('\n'), QStringLiteral("<br/>"));
    return escaped;
}

}  // namespace

// ===========================================================================
// WorkspacePanel
// ===========================================================================

WorkspacePanel::WorkspacePanel(QWidget* parent) : QWidget(parent), m_rootPath(QDir::currentPath()) {
    buildUi();
    refresh();
}

WorkspacePanel::~WorkspacePanel() = default;

void WorkspacePanel::buildUi() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(10, 10, 10, 10);
    root->setSpacing(6);

    auto* topRow = new QHBoxLayout();
    topRow->setSpacing(6);
    m_pathLabel = new QLabel(this);
    m_pathLabel->setFont(monospaceFont());
    m_pathLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_pathLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_refreshButton = new QPushButton(i18n::tr("刷新目录", "Refresh"), this);
    m_insertButton = new QPushButton(i18n::tr("插入到对话", "Insert into chat"), this);
    m_insertButton->setEnabled(false);
    topRow->addWidget(m_pathLabel, 1);
    topRow->addWidget(m_refreshButton);
    topRow->addWidget(m_insertButton);
    root->addLayout(topRow);

    m_splitter = new QSplitter(Qt::Vertical, this);
    m_list = new QListWidget(m_splitter);
    m_list->setUniformItemSizes(true);
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setAlternatingRowColors(false);
    m_list->setMinimumHeight(80);
    m_list->setToolTip(i18n::tr("单击文件即可在下方只读预览（最多 64KB）", "Select a file to preview it read-only below (up to 64 KB)"));

    auto* previewWrap = new QWidget(m_splitter);
    auto* previewLayout = new QVBoxLayout(previewWrap);
    previewLayout->setContentsMargins(0, 0, 0, 0);
    previewLayout->setSpacing(4);
    m_previewPathLabel = new QLabel(previewWrap);
    m_previewPathLabel->setFont(monospaceFont());
    m_previewPathLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_previewPathLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_statusLabel = new QLabel(previewWrap);
    m_statusLabel->setWordWrap(true);
    m_preview = new QPlainTextEdit(previewWrap);
    m_preview->setReadOnly(true);
    m_preview->setFont(monospaceFont());
    m_preview->setLineWrapMode(QPlainTextEdit::WidgetWidth);
    m_preview->setPlaceholderText(
        i18n::tr("点击上方文件进行只读预览（最多读取 64KB）；文件内容不会被打包或上传。", "Select a file above for a read-only preview (up to 64 KB). Nothing is packaged or uploaded."));
    previewLayout->addWidget(m_previewPathLabel);
    previewLayout->addWidget(m_statusLabel);
    previewLayout->addWidget(m_preview, 1);

    m_splitter->addWidget(m_list);
    m_splitter->addWidget(previewWrap);
    m_splitter->setStretchFactor(0, 0);
    m_splitter->setStretchFactor(1, 1);
    m_splitter->setSizes({160, 380});
    root->addWidget(m_splitter, 1);

    connect(m_refreshButton, &QPushButton::clicked, this, [this]() { refresh(); });
    connect(m_insertButton, &QPushButton::clicked, this, [this]() { triggerInsert(); });
    connect(m_list, &QListWidget::currentItemChanged, this,
            [this](QListWidgetItem* current, QListWidgetItem*) {
                if (current == nullptr) return;
                const QString path = current->data(Qt::UserRole).toString();
                if (path.isEmpty()) return;  // directory row or placeholder
                loadPreview(path);
            });
    connect(m_list, &QListWidget::itemActivated, this, [this](QListWidgetItem* item) {
        if (item == nullptr) return;
        const QString path = item->data(Qt::UserRole).toString();
        if (!path.isEmpty()) loadPreview(path);
    });
}

void WorkspacePanel::setRootPath(const QString& absolutePath) {
    const QString cleaned = absolutePath.trimmed();
    const QString resolved =
        cleaned.isEmpty() ? QDir::currentPath() : QDir::cleanPath(QDir(cleaned).absolutePath());
    if (resolved == m_rootPath && m_list->count() > 0) return;
    m_rootPath = resolved;
    clearPreview();
    refresh();
}

QString WorkspacePanel::rootPath() const { return m_rootPath; }

void WorkspacePanel::refresh() {
    if (m_rootPath.isEmpty()) m_rootPath = QDir::currentPath();
    m_pathLabel->setText(elided(m_rootPath, 620, m_pathLabel->font()));
    m_pathLabel->setToolTip(m_rootPath);
    populateList();
}

void WorkspacePanel::populateList() {
    m_list->clear();
    const QDir dir(m_rootPath);
    if (!dir.exists()) {
        auto* placeholder = new QListWidgetItem(i18n::tr("目录不存在或无法读取", "Folder not found or unreadable"), m_list);
        placeholder->setFlags(Qt::NoItemFlags);
        m_pathLabel->setToolTip(m_rootPath + i18n::tr("\n（目录不存在）", "\n(folder not found)"));
        return;
    }

    const QFileInfoList entries =
        dir.entryInfoList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot,
                          QDir::Name | QDir::IgnoreCase | QDir::DirsFirst);
    int dirs = 0;
    int files = 0;
    for (const QFileInfo& info : entries) {
        if (info.isDir()) {
            if (dirs >= kMaxDirectories) continue;
            ++dirs;
            auto* item = new QListWidgetItem(QStringLiteral("+ ") + info.fileName(), m_list);
            // Directories are listed for context only; the legacy panel does not
            // recurse, so they show a hint instead of pretending to navigate.
            item->setFlags(Qt::ItemIsEnabled);
            item->setForeground(palette().color(QPalette::Mid));
            item->setToolTip(i18n::tr("子目录（本面板只浏览当前目录，不递归）", "Subfolder (this panel lists the current folder only, no recursion)"));
        } else {
            if (files >= kMaxFiles) continue;
            ++files;
            auto* item = new QListWidgetItem(info.fileName(), m_list);
            item->setData(Qt::UserRole, info.absoluteFilePath());
            const QString sizeText = info.size() >= 1024
                                         ? QStringLiteral("%1 KB").arg(info.size() / 1024)
                                         : QStringLiteral("%1 B").arg(info.size());
            item->setToolTip(QStringLiteral("%1\n%2 · %3")
                                 .arg(info.absoluteFilePath(), sizeText,
                                      info.lastModified().toString(QStringLiteral("yyyy-MM-dd HH:mm"))));
        }
    }
    if (m_list->count() == 0) {
        auto* placeholder = new QListWidgetItem(i18n::tr("目录为空或无法读取", "Folder is empty or unreadable"), m_list);
        placeholder->setFlags(Qt::NoItemFlags);
    } else {
        m_pathLabel->setToolTip(
            i18n::tr("%1\n目录 %2 个（上限 %3）· 文件 %4 个（上限 %5）", "%1\n%2 folders (limit %3) · %4 files (limit %5)")
                .arg(m_rootPath)
                .arg(dirs)
                .arg(kMaxDirectories)
                .arg(files)
                .arg(kMaxFiles));
    }
}

void WorkspacePanel::loadPreview(const QString& absolutePath) {
    m_previewPath = absolutePath;
    m_previewText.clear();
    m_previewIsError = false;
    m_statusLabel->clear();
    m_preview->clear();

    QFileInfo info(absolutePath);
    if (!info.exists() || !info.isFile()) {
        m_previewIsError = true;
        m_statusLabel->setText(i18n::tr("无法读取（空文件或不存在）", "Cannot read (empty or missing)"));
        m_statusLabel->setStyleSheet(QStringLiteral("color:#B91C1C;"));
        updatePreviewChrome();
        return;
    }
    if (info.size() <= 0) {
        m_previewIsError = true;
        m_statusLabel->setText(i18n::tr("无法读取（空文件或不存在）", "Cannot read (empty or missing)"));
        m_statusLabel->setStyleSheet(QStringLiteral("color:#B91C1C;"));
        updatePreviewChrome();
        return;
    }

    QFile file(absolutePath);
    if (!file.open(QIODevice::ReadOnly)) {
        m_previewIsError = true;
        m_statusLabel->setText(i18n::tr("无法读取: %1", "Cannot read: %1").arg(file.errorString()));
        m_statusLabel->setStyleSheet(QStringLiteral("color:#B91C1C;"));
        updatePreviewChrome();
        return;
    }
    QByteArray bytes = file.read(kMaxPreviewBytes + 1);
    const bool truncated = bytes.size() > kMaxPreviewBytes;
    if (truncated) bytes.truncate(kMaxPreviewBytes);

    const bool binary = bytes.left(4096).contains('\0');
    if (binary) {
        m_previewIsError = true;
        m_statusLabel->setText(i18n::tr("二进制文件，未预览（%1 字节）", "Binary file, not previewed (%1 bytes)").arg(info.size()));
        m_statusLabel->setStyleSheet(QStringLiteral("color:#B45309;"));
        updatePreviewChrome();
        return;
    }

    QString text = QString::fromUtf8(bytes);
    if (text.contains(QChar::ReplacementCharacter)) {
        // Fall back to the local 8-bit encoding for legacy/GBK sources.
        text = QString::fromLocal8Bit(bytes);
    }
    if (truncated) text += QStringLiteral("\n... (truncated at 64KB)");
    m_previewText = text;
    m_preview->setPlainText(text);
    m_statusLabel->setStyleSheet(QString());
    m_statusLabel->setText(
        truncated ? i18n::tr("只读预览 · 文件 %1 字节，仅显示前 64KB", "Read-only preview · %1 bytes, first 64 KB shown").arg(info.size())
                  : i18n::tr("只读预览 · %1 字节", "Read-only preview · %1 bytes").arg(info.size()));
    updatePreviewChrome();
}

void WorkspacePanel::updatePreviewChrome() {
    if (m_previewPath.isEmpty()) {
        m_previewPathLabel->clear();
        m_insertButton->setEnabled(false);
        return;
    }
    m_previewPathLabel->setText(elided(m_previewPath, 620, m_previewPathLabel->font()));
    m_previewPathLabel->setToolTip(m_previewPath);
    m_insertButton->setEnabled(!m_previewIsError && !m_previewText.isEmpty() &&
                               static_cast<bool>(m_insertCallback));
}

void WorkspacePanel::clearPreview() {
    m_previewPath.clear();
    m_previewText.clear();
    m_previewIsError = false;
    m_preview->clear();
    m_previewPathLabel->clear();
    m_statusLabel->clear();
    m_list->clearSelection();
    m_insertButton->setEnabled(false);
}

QString WorkspacePanel::currentPreviewPath() const { return m_previewPath; }
QString WorkspacePanel::currentPreviewText() const { return m_previewText; }

bool WorkspacePanel::showFile(const QString& absolutePath) {
    const QString cleaned = absolutePath.trimmed();
    if (cleaned.isEmpty()) return false;
    const QString resolved = QDir::cleanPath(QDir(cleaned).absolutePath());
    if (!QFileInfo(resolved).isFile()) {
        m_previewPath = resolved;
        m_previewText.clear();
        m_previewIsError = true;
        m_statusLabel->setText(i18n::tr("无法读取（空文件或不存在）", "Cannot read (empty or missing)"));
        m_statusLabel->setStyleSheet(QStringLiteral("color:#B91C1C;"));
        m_preview->clear();
        updatePreviewChrome();
        return false;
    }
    // A read/write outside the selected root still needs a clickable target, so the
    // panel follows the file into its own folder instead of refusing to show it.
    const QString folder = QFileInfo(resolved).absolutePath();
    if (QDir::cleanPath(m_rootPath) != folder) setRootPath(folder);
    else if (m_list->count() == 0) refresh();
    for (int row = 0; row < m_list->count(); ++row) {
        auto* item = m_list->item(row);
        if (item == nullptr) continue;
        if (item->data(Qt::UserRole).toString() == resolved) {
            m_list->setCurrentItem(item);
            m_list->scrollToItem(item);
            loadPreview(resolved);
            return !m_previewIsError;
        }
    }
    // Outside the list's caps (deep folders, >200 files): preview directly anyway.
    loadPreview(resolved);
    return !m_previewIsError;
}

void WorkspacePanel::setInsertCallback(
    std::function<void(const QString& path, const QString& content)> callback) {
    m_insertCallback = std::move(callback);
    updatePreviewChrome();
}

void WorkspacePanel::triggerInsert() {
    if (!m_insertCallback || m_previewPath.isEmpty() || m_previewIsError || m_previewText.isEmpty()) {
        return;
    }
    m_insertCallback(m_previewPath, m_previewText);
}

// ===========================================================================
// LogPanel
// ===========================================================================

LogPanel::LogPanel(QWidget* parent) : QWidget(parent) {
    buildUi();
    rebuildView();
}

LogPanel::~LogPanel() = default;

void LogPanel::buildUi() {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(10, 10, 10, 10);
    root->setSpacing(6);

    auto* topRow = new QHBoxLayout();
    topRow->setSpacing(6);

    m_levelCombo = new QComboBox(this);
    m_levelCombo->addItems({QStringLiteral("Trace"), QStringLiteral("Debug"), QStringLiteral("Info"),
                            QStringLiteral("Warn"), QStringLiteral("Error")});
    m_levelCombo->setCurrentIndex(1);  // legacy default: Debug
    m_levelCombo->setToolTip(i18n::tr("只看不低于该等级（对照 pc::LogLevel）", "Show this level and above (matches pc::LogLevel)"));

    m_autoScroll = new QCheckBox(i18n::tr("自动滚动", "Auto-scroll"), this);
    m_autoScroll->setChecked(true);

    m_clearButton = new QPushButton(i18n::tr("清空", "Clear"), this);
    m_clearButton->setToolTip(i18n::tr("清空本面板的内存日志（不影响正在运行的进程）", "Clear this panel's in-memory log (the running process is unaffected)"));

    m_countLabel = new QLabel(this);
    m_countLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);

    topRow->addWidget(m_levelCombo);
    topRow->addWidget(m_autoScroll);
    topRow->addWidget(m_clearButton);
    topRow->addStretch(1);
    topRow->addWidget(m_countLabel);
    root->addLayout(topRow);

    m_filterEdit = new QLineEdit(this);
    m_filterEdit->setPlaceholderText(i18n::tr("过滤 tag / 文本", "Filter by tag or text"));
    root->addWidget(m_filterEdit);

    m_view = new QTextEdit(this);
    m_view->setReadOnly(true);
    m_view->setAcceptRichText(true);
    m_view->setFont(monospaceFont());
    m_view->setLineWrapMode(QTextEdit::NoWrap);
    m_view->setPlaceholderText(i18n::tr("暂无日志：运行任务后 CLI stdout/stderr 会实时显示在这里。", "No log output yet. CLI stdout/stderr appears here live once a task is running."));
    root->addWidget(m_view, 1);

    connect(m_clearButton, &QPushButton::clicked, this, [this]() { clear(); });
    connect(m_levelCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) { rebuildView(); });
    connect(m_filterEdit, &QLineEdit::textChanged, this,
            [this](const QString&) { onFilterChanged(); });

    updateCountLabel();
}

void LogPanel::setTheme(const QColor& ink, const QColor& accent) {
    m_bodyColor = ink;
    m_tagColor = accent;
    m_hasTheme = true;
    rebuildView();  // repaint existing entries with the new ink
}

void LogPanel::setMaxEntries(int maxEntries) {
    m_maxEntries = std::max(kMinLogEntries, maxEntries);
    bool trimmed = false;
    while (static_cast<int>(m_entries.size()) > m_maxEntries) {
        m_entries.pop_front();
        trimmed = true;
    }
    if (trimmed) rebuildView();
    updateCountLabel();
}

int LogPanel::maxEntries() const { return m_maxEntries; }
int LogPanel::entryCount() const { return static_cast<int>(m_entries.size()); }

bool LogPanel::passesFilter(const Entry& entry) const {
    const int minSeverity = std::max(0, m_levelCombo->currentIndex());
    if (static_cast<int>(entry.severity) < minSeverity) return false;
    const QString filter = m_filterEdit->text().trimmed();
    if (filter.isEmpty()) return true;
    return entry.tag.contains(filter, Qt::CaseInsensitive) ||
           entry.text.contains(filter, Qt::CaseInsensitive);
}

void LogPanel::appendLine(LogSeverity severity, const QString& tag, const QString& text) {
    Entry entry;
    entry.severity = severity;
    entry.tag = tag;
    entry.text = text;
    entry.timestampMs = QDateTime::currentMSecsSinceEpoch();
    m_entries.push_back(entry);
    const bool trimmed = static_cast<int>(m_entries.size()) > m_maxEntries;
    while (static_cast<int>(m_entries.size()) > m_maxEntries) m_entries.pop_front();

    if (trimmed) {
        rebuildView();
        return;
    }
    const bool atBottom = isAtBottom();
    if (passesFilter(entry)) appendEntryToView(entry);
    if (m_autoScroll->isChecked() && atBottom) {
        auto* bar = m_view->verticalScrollBar();
        bar->setValue(bar->maximum());
    }
    updateCountLabel();
}

void LogPanel::appendRawLine(const QString& rawLine) {
    QString line = rawLine;
    while (line.endsWith(QLatin1Char('\r')) || line.endsWith(QLatin1Char('\n'))) {
        line.chop(1);
    }
    if (line.trimmed().isEmpty()) return;

    QString tag = QStringLiteral("cli");
    QString text = line;
    static const QRegularExpression kTagPattern(QStringLiteral("^\\[([^\\]]{1,32})\\]\\s*(.*)$"));
    const QRegularExpressionMatch match = kTagPattern.match(line);
    if (match.hasMatch()) {
        tag = match.captured(1);
        text = match.captured(2);
    }
    const LogSeverity severity = guessSeverity(line.toLower());
    appendLine(severity, tag, text);
}

void LogPanel::clear() {
    m_entries.clear();
    m_partialOutput.clear();
    m_view->clear();
    updateCountLabel();
}

void LogPanel::appendOutputChunk(const QString& chunk) {
    m_partialOutput += chunk;
    int newline = m_partialOutput.indexOf(QLatin1Char('\n'));
    while (newline >= 0) {
        const QString line = m_partialOutput.left(newline);
        m_partialOutput.remove(0, newline + 1);
        appendRawLine(line);
        newline = m_partialOutput.indexOf(QLatin1Char('\n'));
    }
    // Do not let a process without newlines grow the buffer forever.
    if (m_partialOutput.size() > 16 * 1024) {
        appendRawLine(m_partialOutput);
        m_partialOutput.clear();
    }
}

void LogPanel::flushOutput() {
    if (!m_partialOutput.trimmed().isEmpty()) appendRawLine(m_partialOutput);
    m_partialOutput.clear();
}

void LogPanel::rebuildView() {
    const bool atBottom = isAtBottom();
    m_view->clear();
    for (const Entry& entry : m_entries) {
        if (passesFilter(entry)) appendEntryToView(entry);
    }
    if (m_autoScroll->isChecked() && atBottom) {
        auto* bar = m_view->verticalScrollBar();
        bar->setValue(bar->maximum());
    }
    updateCountLabel();
}

void LogPanel::appendEntryToView(const Entry& entry) {
    const bool darkUi = palette().color(QPalette::Window).lightness() < 128;
    // Fall back to the palette only when no theme was pushed: capturing it once at
    // construction is what made light-theme entries invisible in the dark theme.
    const QColor body = logColor(entry.severity, darkUi,
                                 m_hasTheme ? m_bodyColor : m_view->palette().color(QPalette::Text));
    const QColor tagColor = m_hasTheme ? m_tagColor : QColor(0x25, 0x63, 0xEB);
    const QString timestamp =
        QDateTime::fromMSecsSinceEpoch(entry.timestampMs).toString(QStringLiteral("HH:mm:ss.zzz"));
    const QString tag = entry.tag.isEmpty() ? QStringLiteral("-") : entry.tag;
    const QString line =
        QStringLiteral(
            "<span style='color:%5;'>%1</span> "
            "<span style='color:%6;font-weight:600;'>[%2]</span> "
            "<span style='color:%3;'>%4</span><br/>")
            .arg(timestamp, htmlEscapedWithBreaks(tag), body.name(), htmlEscapedWithBreaks(entry.text),
                 darkUi ? QStringLiteral("#94A3B8") : QStringLiteral("#7C8A88"),
                 tagColor.name());
    QTextCursor cursor(m_view->document());
    cursor.movePosition(QTextCursor::End);
    cursor.insertHtml(line);
}

void LogPanel::updateCountLabel() {
    if (m_countLabel == nullptr) return;
    int visible = 0;
    for (const Entry& entry : m_entries) {
        if (passesFilter(entry)) ++visible;
    }
    m_countLabel->setText(i18n::tr("显示 %1/%2 条", "Showing %1/%2 lines")
                              .arg(visible)
                              .arg(m_entries.size()));
    m_countLabel->setToolTip(
        i18n::tr("日志来自内存环缓冲（不写盘），超过上限后最早的行会被覆盖。",
                 "Logs come from an in-memory ring buffer (never written to disk); the oldest lines are dropped at the limit."));
}

bool LogPanel::isAtBottom() const {
    if (m_view == nullptr) return true;
    auto* bar = m_view->verticalScrollBar();
    return bar->value() >= bar->maximum() - 4;
}

void LogPanel::onFilterChanged() { rebuildView(); }

}  // namespace pc::qtstudio
