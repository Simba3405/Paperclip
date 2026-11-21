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
    m_refreshButton = new QPushButton(QStringLiteral("刷新目录"), this);
    m_insertButton = new QPushButton(QStringLiteral("插入到对话"), this);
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
    m_list->setToolTip(QStringLiteral("单击文件即可在下方只读预览（最多 64KB）"));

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
        QStringLiteral("点击上方文件进行只读预览（最多读取 64KB）；文件内容不会被打包或上传。"));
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
        auto* placeholder = new QListWidgetItem(QStringLiteral("目录不存在或无法读取"), m_list);
        placeholder->setFlags(Qt::NoItemFlags);
        m_pathLabel->setToolTip(m_rootPath + QStringLiteral("\n（目录不存在）"));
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
            item->setToolTip(QStringLiteral("子目录（本面板只浏览当前目录，不递归）"));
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
        auto* placeholder = new QListWidgetItem(QStringLiteral("目录为空或无法读取"), m_list);
        placeholder->setFlags(Qt::NoItemFlags);
    } else {
        m_pathLabel->setToolTip(
            QStringLiteral("%1\n目录 %2 个（上限 %3）· 文件 %4 个（上限 %5）")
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
        m_statusLabel->setText(QStringLiteral("无法读取（空文件或不存在）"));
        m_statusLabel->setStyleSheet(QStringLiteral("color:#B91C1C;"));
        updatePreviewChrome();
        return;
    }
    if (info.size() <= 0) {
        m_previewIsError = true;
        m_statusLabel->setText(QStringLiteral("无法读取（空文件或不存在）"));
        m_statusLabel->setStyleSheet(QStringLiteral("color:#B91C1C;"));
        updatePreviewChrome();
        return;
    }

    QFile file(absolutePath);
    if (!file.open(QIODevice::ReadOnly)) {
        m_previewIsError = true;
        m_statusLabel->setText(QStringLiteral("无法读取: %1").arg(file.errorString()));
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
        m_statusLabel->setText(QStringLiteral("二进制文件，未预览（%1 字节）").arg(info.size()));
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
        truncated ? QStringLiteral("只读预览 · 文件 %1 字节，仅显示前 64KB").arg(info.size())
                  : QStringLiteral("只读预览 · %1 字节").arg(info.size()));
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
    m_levelCombo->setToolTip(QStringLiteral("只看不低于该等级（对照 pc::LogLevel）"));

    m_autoScroll = new QCheckBox(QStringLiteral("自动滚动"), this);
    m_autoScroll->setChecked(true);

    m_clearButton = new QPushButton(QStringLiteral("清空"), this);
    m_clearButton->setToolTip(QStringLiteral("清空本面板的内存日志（不影响正在运行的进程）"));

    m_countLabel = new QLabel(this);
    m_countLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);

    topRow->addWidget(m_levelCombo);
    topRow->addWidget(m_autoScroll);
    topRow->addWidget(m_clearButton);
    topRow->addStretch(1);
    topRow->addWidget(m_countLabel);
    root->addLayout(topRow);

    m_filterEdit = new QLineEdit(this);
    m_filterEdit->setPlaceholderText(QStringLiteral("过滤 tag / 文本"));
    root->addWidget(m_filterEdit);

    m_view = new QTextEdit(this);
    m_view->setReadOnly(true);
    m_view->setAcceptRichText(true);
    m_view->setFont(monospaceFont());
    m_view->setLineWrapMode(QTextEdit::NoWrap);
    m_view->setPlaceholderText(QStringLiteral("暂无日志：运行任务后 CLI stdout/stderr 会实时显示在这里。"));
    root->addWidget(m_view, 1);

    connect(m_clearButton, &QPushButton::clicked, this, [this]() { clear(); });
    connect(m_levelCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) { rebuildView(); });
    connect(m_filterEdit, &QLineEdit::textChanged, this,
            [this](const QString&) { onFilterChanged(); });

    m_bodyColor = m_view->palette().color(QPalette::Text);
    updateCountLabel();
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
    const QColor body = logColor(entry.severity, darkUi, m_bodyColor);
    const QString timestamp =
        QDateTime::fromMSecsSinceEpoch(entry.timestampMs).toString(QStringLiteral("HH:mm:ss.zzz"));
    const QString tag = entry.tag.isEmpty() ? QStringLiteral("-") : entry.tag;
    const QString line =
        QStringLiteral(
            "<span style='color:#94A3B8;'>%1</span> "
            "<span style='color:#2563EB;font-weight:600;'>[%2]</span> "
            "<span style='color:%3;'>%4</span><br/>")
            .arg(timestamp, htmlEscapedWithBreaks(tag), body.name(), htmlEscapedWithBreaks(entry.text));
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
    m_countLabel->setText(QStringLiteral("显示 %1 / %2 条日志（内存环缓冲）")
                              .arg(visible)
                              .arg(m_entries.size()));
}

bool LogPanel::isAtBottom() const {
    if (m_view == nullptr) return true;
    auto* bar = m_view->verticalScrollBar();
    return bar->value() >= bar->maximum() - 4;
}

void LogPanel::onFilterChanged() { rebuildView(); }

}  // namespace pc::qtstudio
