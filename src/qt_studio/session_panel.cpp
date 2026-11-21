// paperclip/src/qt_studio/session_panel.cpp
//
// Implementation of the standalone Qt session store + list panel. See
// session_panel.h for the public contract and the legacy schema notes.
//
// Safety rules enforced here:
//   * An unconfigured store/panel (empty directory) performs no disk access.
//   * Session ids are validated before being turned into paths; only the
//     literal "<id>.json" file is ever read, written or deleted.
//   * Writes are atomic through QSaveFile and never touch unrelated keys.
#include "qt_studio/session_panel.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMessageBox>
#include <QPushButton>
#include <QSaveFile>
#include <QVBoxLayout>

#include <algorithm>

namespace pc::qtstudio {
namespace {

constexpr int kMaxTitleChars = 18;      // legacy truncateUtf8(title, 18)
constexpr int kMaxSessionIdChars = 128;
constexpr int kRowHeight = 46;

void setError(QString* error, const QString& message) {
    if (error) *error = message;
}

QString normalizedDirectory(const QString& directory) {
    if (directory.trimmed().isEmpty()) return QString();
    return QDir(directory).absolutePath();
}

bool ensureDirectory(const QString& directory, QString* error) {
    if (directory.isEmpty()) {
        setError(error, QStringLiteral("会话目录未设置"));
        return false;
    }
    if (!QDir().mkpath(directory)) {
        setError(error, QStringLiteral("无法创建会话目录: %1").arg(directory));
        return false;
    }
    return true;
}

bool readJsonFile(const QString& path, QJsonObject* out, QString* error) {
    QFile file(path);
    if (!file.exists()) {
        setError(error, QStringLiteral("会话文件不存在: %1").arg(path));
        return false;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        setError(error, QStringLiteral("无法读取会话文件: %1 (%2)")
                            .arg(path, file.errorString()));
        return false;
    }
    const QByteArray bytes = file.readAll();
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        setError(error, QStringLiteral("会话 JSON 解析失败: %1 (%2)")
                            .arg(path, parseError.errorString()));
        return false;
    }
    if (!document.isObject()) {
        setError(error, QStringLiteral("会话 JSON 不是对象: %1").arg(path));
        return false;
    }
    *out = document.object();
    return true;
}

bool writeJsonFile(const QString& path, const QJsonObject& document, QString* error) {
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        setError(error, QStringLiteral("无法写入会话文件: %1 (%2)")
                            .arg(path, file.errorString()));
        return false;
    }
    QByteArray bytes = QJsonDocument(document).toJson(QJsonDocument::Indented);
    if (!bytes.endsWith('\n')) bytes.append('\n');
    if (file.write(bytes) != bytes.size()) {
        setError(error, QStringLiteral("写入会话文件失败: %1 (%2)")
                            .arg(path, file.errorString()));
        file.cancelWriting();
        return false;
    }
    if (!file.commit()) {
        setError(error, QStringLiteral("提交会话文件失败: %1 (%2)")
                            .arg(path, file.errorString()));
        return false;
    }
    return true;
}

QString deriveTitle(const QJsonObject& document) {
    QString title = document.value(QStringLiteral("title")).toString().trimmed();
    if (title.isEmpty() || title == QStringLiteral("未命名会话")) {
        const QJsonArray messages = document.value(QStringLiteral("messages")).toArray();
        for (const QJsonValue& value : messages) {
            if (!value.isObject()) continue;
            const QJsonObject message = value.toObject();
            if (message.value(QStringLiteral("role")).toString() !=
                QStringLiteral("user")) {
                continue;
            }
            QString text = message.value(QStringLiteral("text")).toString().trimmed();
            text = text.simplified();
            if (!text.isEmpty()) {
                title = text.left(kMaxTitleChars);
                break;
            }
        }
    }
    if (title.isEmpty()) title = QStringLiteral("未命名会话");
    return title;
}

int tokensFromDocument(const QJsonObject& document) {
    if (document.contains(QStringLiteral("tokens"))) {
        return document.value(QStringLiteral("tokens")).toInt();
    }
    const QJsonObject usage = document.value(QStringLiteral("usage")).toObject();
    const int prompt = usage.value(QStringLiteral("prompt")).toInt();
    const int completion = usage.value(QStringLiteral("completion")).toInt();
    return prompt + completion;
}

}  // namespace

// ---------------------------------------------------------------------------
// SessionStore
// ---------------------------------------------------------------------------

SessionStore::SessionStore(QString directory)
    : m_directory(normalizedDirectory(directory)) {}

void SessionStore::setDirectory(const QString& directory) {
    m_directory = normalizedDirectory(directory);
}

QString SessionStore::directory() const { return m_directory; }

QString SessionStore::pathFor(const QString& id) const {
    if (m_directory.isEmpty() || !isSafeSessionId(id)) return QString();
    return QDir(m_directory).absoluteFilePath(id + QStringLiteral(".json"));
}

bool SessionStore::isSafeSessionId(const QString& id) {
    if (id.isEmpty() || id.size() > kMaxSessionIdChars) return false;
    if (id == QStringLiteral(".") || id == QStringLiteral("..")) return false;
    for (const QChar character : id) {
        const ushort code = character.unicode();
        const bool alphaNumeric = (code >= 'a' && code <= 'z') ||
                                  (code >= 'A' && code <= 'Z') ||
                                  (code >= '0' && code <= '9');
        if (!alphaNumeric && code != '_' && code != '-' && code != '.') {
            return false;
        }
    }
    // A leading dot would make a hidden file and is not a legacy id.
    return !id.startsWith('.');
}

bool SessionStore::exists(const QString& id) const {
    const QString path = pathFor(id);
    if (path.isEmpty()) return false;
    const QFileInfo info(path);
    return info.exists() && info.isFile();
}

QVector<SessionInfo> SessionStore::list(QString* error) const {
    if (error) error->clear();
    QVector<SessionInfo> sessions;
    if (m_directory.isEmpty()) {
        setError(error, QStringLiteral("会话目录未设置"));
        return sessions;
    }
    const QDir directory(m_directory);
    if (!directory.exists()) {
        setError(error, QStringLiteral("会话目录不存在: %1").arg(m_directory));
        return sessions;
    }
    QString firstError;
    const QFileInfoList entries =
        directory.entryInfoList(QStringList() << QStringLiteral("*.json"),
                                QDir::Files | QDir::Readable, QDir::NoSort);
    sessions.reserve(entries.size());
    for (const QFileInfo& entry : entries) {
        const QString id = entry.completeBaseName();
        if (!isSafeSessionId(id)) continue;
        QJsonObject document;
        QString readError;
        if (!readJsonFile(entry.absoluteFilePath(), &document, &readError)) {
            if (firstError.isEmpty()) firstError = readError;
            continue;
        }
        SessionInfo info;
        info.id = id;
        info.title = deriveTitle(document);
        info.createdMs =
            static_cast<qint64>(document.value(QStringLiteral("createdMs")).toDouble());
        if (info.createdMs <= 0) {
            info.createdMs = entry.lastModified().toMSecsSinceEpoch();
        }
        info.tokens = tokensFromDocument(document);
        const QJsonArray messages = document.value(QStringLiteral("messages")).toArray();
        info.messageCount = messages.size();
        info.hasMessages = info.messageCount > 0;
        info.filePath = entry.absoluteFilePath();
        sessions.push_back(info);
    }
    std::sort(sessions.begin(), sessions.end(),
              [](const SessionInfo& left, const SessionInfo& right) {
                  if (left.createdMs != right.createdMs) {
                      return left.createdMs > right.createdMs;
                  }
                  return left.id > right.id;
              });
    if (error && firstError.size() > 0) *error = firstError;
    return sessions;
}

QJsonObject SessionStore::load(const QString& id, QString* error) const {
    if (error) error->clear();
    const QString path = pathFor(id);
    if (path.isEmpty()) {
        setError(error, QStringLiteral("会话 id 无效或目录未设置: %1").arg(id));
        return QJsonObject();
    }
    QJsonObject document;
    if (!readJsonFile(path, &document, error)) return QJsonObject();
    return document;
}

bool SessionStore::save(const QString& id, const QJsonObject& document,
                        QString* error) {
    if (error) error->clear();
    const QString path = pathFor(id);
    if (path.isEmpty()) {
        setError(error, QStringLiteral("会话 id 无效或目录未设置: %1").arg(id));
        return false;
    }
    if (!ensureDirectory(m_directory, error)) return false;
    return writeJsonFile(path, document, error);
}

QString SessionStore::create(const QString& title, QString* error) {
    if (error) error->clear();
    if (!ensureDirectory(m_directory, error)) return QString();

    const QString stamp =
        QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"));
    QString id;
    for (int suffix = 1; suffix <= 999; ++suffix) {
        id = QStringLiteral("s_") + stamp;
        if (suffix > 1) id += QStringLiteral("-%1").arg(suffix);
        if (!exists(id)) break;
        id.clear();
    }
    if (id.isEmpty()) {
        setError(error, QStringLiteral("无法生成唯一会话 id"));
        return QString();
    }

    QJsonObject usage;
    usage.insert(QStringLiteral("prompt"), 0);
    usage.insert(QStringLiteral("completion"), 0);
    usage.insert(QStringLiteral("requests"), 0);
    usage.insert(QStringLiteral("lastLatencyMs"), 0.0);

    QJsonObject document;
    document.insert(QStringLiteral("id"), id);
    document.insert(QStringLiteral("title"),
                    title.trimmed().isEmpty() ? QStringLiteral("新会话")
                                              : title.trimmed());
    document.insert(QStringLiteral("createdMs"),
                    static_cast<double>(QDateTime::currentMSecsSinceEpoch()));
    document.insert(QStringLiteral("tokens"), 0);
    document.insert(QStringLiteral("usage"), usage);
    document.insert(QStringLiteral("messages"), QJsonArray());
    if (!save(id, document, error)) return QString();
    return id;
}

bool SessionStore::rename(const QString& id, const QString& title, QString* error) {
    if (error) error->clear();
    QJsonObject document = load(id, error);
    if (document.isEmpty()) return false;
    const QString trimmed = title.trimmed();
    document.insert(QStringLiteral("title"),
                    trimmed.isEmpty() ? QStringLiteral("未命名会话") : trimmed);
    return save(id, document, error);
}

bool SessionStore::remove(const QString& id, QString* error) {
    if (error) error->clear();
    const QString path = pathFor(id);
    if (path.isEmpty()) {
        setError(error, QStringLiteral("会话 id 无效或目录未设置: %1").arg(id));
        return false;
    }
    if (!QFileInfo::exists(path)) {
        setError(error, QStringLiteral("会话不存在: %1").arg(path));
        return false;
    }
    if (!QFile::remove(path)) {
        setError(error, QStringLiteral("无法删除会话: %1").arg(path));
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// SessionPanel
// ---------------------------------------------------------------------------

SessionPanel::SessionPanel(QWidget* parent) : QWidget(parent) {
    buildUi();
    refreshList();
}

SessionPanel::~SessionPanel() = default;

void SessionPanel::buildUi() {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 8, 10, 8);
    layout->setSpacing(6);

    auto* header = new QHBoxLayout();
    header->setSpacing(4);
    m_headerLabel = new QLabel(QStringLiteral("会话"), this);
    QFont headerFont = m_headerLabel->font();
    headerFont.setBold(true);
    headerFont.setPointSizeF(headerFont.pointSizeF() + 0.5);
    m_headerLabel->setFont(headerFont);
    header->addWidget(m_headerLabel);
    header->addStretch(1);

    auto makeButton = [this, header](const QString& text) {
        auto* button = new QPushButton(text, this);
        button->setFixedHeight(24);
        button->setCursor(Qt::PointingHandCursor);
        header->addWidget(button);
        return button;
    };
    m_newButton = makeButton(QStringLiteral("新建"));
    m_openButton = makeButton(QStringLiteral("打开"));
    m_renameButton = makeButton(QStringLiteral("重命名"));
    m_deleteButton = makeButton(QStringLiteral("删除"));
    m_refreshButton = makeButton(QStringLiteral("刷新"));
    layout->addLayout(header);

    m_filterEdit = new QLineEdit(this);
    m_filterEdit->setPlaceholderText(QStringLiteral("过滤会话标题"));
    m_filterEdit->setClearButtonEnabled(true);
    layout->addWidget(m_filterEdit);

    m_list = new QListWidget(this);
    m_list->setUniformItemSizes(true);
    m_list->setAlternatingRowColors(true);
    m_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_list->setEditTriggers(QAbstractItemView::NoEditTriggers);
    layout->addWidget(m_list, 1);

    m_emptyLabel = new QLabel(this);
    m_emptyLabel->setWordWrap(true);
    m_emptyLabel->setStyleSheet(QStringLiteral("color: palette(mid);"));
    layout->addWidget(m_emptyLabel);

    connect(m_newButton, &QPushButton::clicked, this, &SessionPanel::createSession);
    connect(m_openButton, &QPushButton::clicked, this, &SessionPanel::openSelected);
    connect(m_renameButton, &QPushButton::clicked, this, &SessionPanel::renameSelected);
    connect(m_deleteButton, &QPushButton::clicked, this, &SessionPanel::deleteSelected);
    connect(m_refreshButton, &QPushButton::clicked, this, &SessionPanel::reload);
    connect(m_filterEdit, &QLineEdit::textChanged, this,
            [this](const QString&) { onFilterChanged(); });
    // itemActivated covers both double-click (Windows default) and Enter;
    // connecting itemDoubleClicked as well would fire open() twice per click.
    connect(m_list, &QListWidget::itemActivated, this,
            [this](QListWidgetItem*) { openSelected(); });
    connect(m_list, &QListWidget::currentRowChanged, this,
            [this](int) { updateButtonStates(); });
}

void SessionPanel::setSessionsDirectory(const QString& directory) {
    m_store.setDirectory(directory);
    reload();
}

QString SessionPanel::sessionsDirectory() const { return m_store.directory(); }

void SessionPanel::reload() {
    refreshList();
}

void SessionPanel::refreshList() {
    const QString previousId = selectedSessionId();
    m_list->clear();
    m_sessions.clear();

    if (m_store.directory().isEmpty()) {
        m_emptyLabel->setText(
            QStringLiteral("未设置会话目录。此组件默认只读且不会访问真实会话；"
                           "由宿主调用 setSessionsDirectory() 指定目录后即可使用。"));
        m_emptyLabel->setVisible(true);
        m_list->setVisible(false);
        m_refreshButton->setEnabled(false);
        m_newButton->setEnabled(false);
        updateButtonStates();
        return;
    }

    m_list->setVisible(true);
    m_refreshButton->setEnabled(true);
    m_newButton->setEnabled(true);
    QString error;
    m_sessions = m_store.list(&error);
    for (const SessionInfo& info : m_sessions) {
        auto* item = new QListWidgetItem(m_list);
        item->setData(Qt::UserRole, info.id);
        item->setSizeHint(QSize(0, kRowHeight));
        QString tooltip = QStringLiteral("%1\n%2\n%3 条消息 · %4 tokens")
                              .arg(info.title, info.filePath)
                              .arg(info.messageCount)
                              .arg(info.tokens);
        if (info.createdMs > 0) {
            tooltip += QStringLiteral("\n创建于 %1")
                           .arg(QDateTime::fromMSecsSinceEpoch(info.createdMs)
                                    .toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));
        }
        item->setToolTip(tooltip);
    }
    updateRowTexts();

    if (!m_sessions.isEmpty()) {
        int row = -1;
        const QString target =
            previousId.isEmpty() ? m_currentSessionId : previousId;
        if (!target.isEmpty()) {
            for (int i = 0; i < m_list->count(); ++i) {
                if (m_list->item(i)->data(Qt::UserRole).toString() == target) {
                    row = i;
                    break;
                }
            }
        }
        if (row < 0 && !m_sessions.isEmpty()) row = 0;
        if (row >= 0) m_list->setCurrentRow(row);
    }

    if (m_sessions.isEmpty()) {
        m_emptyLabel->setText(error.isEmpty()
                                  ? QStringLiteral("还没有会话，点击「新建」开始。")
                                  : QStringLiteral("没有可读取的会话：%1").arg(error));
        m_emptyLabel->setVisible(true);
    } else {
        m_emptyLabel->setVisible(false);
    }
    onFilterChanged();
    updateButtonStates();
}

QString SessionPanel::subtitleFor(const SessionInfo& info) const {
    QString state;
    if (!m_runningSessionId.isEmpty() && info.id == m_runningSessionId) {
        state = QStringLiteral("运行中");
    } else if (!m_currentSessionId.isEmpty() && info.id == m_currentSessionId) {
        state = QStringLiteral("当前会话");
    } else {
        state = QStringLiteral("已保存");
    }
    QString subtitle = state;
    if (!info.hasMessages) {
        subtitle = (state == QStringLiteral("已保存") ? QStringLiteral("空会话")
                                                      : state + QStringLiteral(" · 空会话"));
    }
    subtitle += QStringLiteral(" · %1 tokens").arg(info.tokens);
    return subtitle;
}

void SessionPanel::updateRowTexts() {
    for (int i = 0; i < m_list->count() && i < m_sessions.size(); ++i) {
        const SessionInfo& info = m_sessions.at(i);
        QListWidgetItem* item = m_list->item(i);
        item->setText(info.title + QStringLiteral("\n") + subtitleFor(info));
    }
}

void SessionPanel::onFilterChanged() {
    const QString filter = m_filterEdit->text().trimmed();
    int visible = 0;
    for (int i = 0; i < m_list->count(); ++i) {
        QListWidgetItem* item = m_list->item(i);
        const QString id = item->data(Qt::UserRole).toString();
        bool matches = filter.isEmpty() || item->text().contains(filter, Qt::CaseInsensitive);
        if (!matches && !id.isEmpty()) {
            matches = id.contains(filter, Qt::CaseInsensitive);
        }
        if (!matches && i < m_sessions.size()) {
            matches = m_sessions.at(i).title.contains(filter, Qt::CaseInsensitive);
        }
        item->setHidden(!matches);
        if (matches) ++visible;
    }
    if (!m_store.directory().isEmpty() && !m_sessions.isEmpty()) {
        if (visible == 0) {
            m_emptyLabel->setText(QStringLiteral("没有匹配的会话。"));
            m_emptyLabel->setVisible(true);
        } else {
            m_emptyLabel->setVisible(false);
        }
    }
}

void SessionPanel::updateButtonStates() {
    const bool configured = !m_store.directory().isEmpty();
    const bool hasSelection = configured && m_list->currentItem() != nullptr;
    const QString selected = selectedSessionId();
    m_openButton->setEnabled(hasSelection);
    m_renameButton->setEnabled(hasSelection);
    m_deleteButton->setEnabled(hasSelection && !selected.isEmpty() &&
                               selected != m_runningSessionId);
    m_refreshButton->setEnabled(configured);
    m_newButton->setEnabled(configured);
}

void SessionPanel::setCurrentSessionId(const QString& id) {
    m_currentSessionId = id;
    updateRowTexts();
    updateButtonStates();
}

QString SessionPanel::currentSessionId() const { return m_currentSessionId; }

void SessionPanel::setRunningSessionId(const QString& id) {
    m_runningSessionId = id;
    updateRowTexts();
    updateButtonStates();
}

QString SessionPanel::selectedSessionId() const {
    if (!m_list || !m_list->currentItem()) return QString();
    return m_list->currentItem()->data(Qt::UserRole).toString();
}

void SessionPanel::openSession(const QString& id) {
    if (id.isEmpty()) return;
    setCurrentSessionId(id);
    for (int i = 0; i < m_list->count(); ++i) {
        if (m_list->item(i)->data(Qt::UserRole).toString() == id) {
            m_list->setCurrentRow(i);
            break;
        }
    }
    if (m_openCallback) m_openCallback(id);
}

void SessionPanel::openSelected() {
    const QString id = selectedSessionId();
    if (!id.isEmpty()) openSession(id);
}

void SessionPanel::setOpenCallback(std::function<void(const QString&)> callback) {
    m_openCallback = std::move(callback);
}

void SessionPanel::setSessionsChangedCallback(std::function<void()> callback) {
    m_changedCallback = std::move(callback);
}

void SessionPanel::notifyChanged() {
    if (m_changedCallback) m_changedCallback();
}

void SessionPanel::createSession() {
    if (m_store.directory().isEmpty()) return;
    QString error;
    const QString id = m_store.create(QStringLiteral("新会话"), &error);
    if (id.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("新建会话失败"),
                             error.isEmpty() ? QStringLiteral("未知错误") : error);
        return;
    }
    reload();
    openSession(id);
    notifyChanged();
}

void SessionPanel::renameSelected() {
    const QString id = selectedSessionId();
    if (id.isEmpty()) return;
    QString currentTitle;
    for (const SessionInfo& info : m_sessions) {
        if (info.id == id) {
            currentTitle = info.title;
            break;
        }
    }
    bool ok = false;
    const QString title =
        QInputDialog::getText(this, QStringLiteral("重命名会话"),
                              QStringLiteral("会话标题："), QLineEdit::Normal,
                              currentTitle, &ok)
            .trimmed();
    if (!ok || title.isEmpty() || title == currentTitle) return;
    QString error;
    if (!m_store.rename(id, title, &error)) {
        QMessageBox::warning(this, QStringLiteral("重命名失败"), error);
        return;
    }
    reload();  // selection/current ids are preserved; no transcript reload needed.
    notifyChanged();
}

void SessionPanel::deleteSelected() {
    const QString id = selectedSessionId();
    if (id.isEmpty()) return;
    if (!m_runningSessionId.isEmpty() && id == m_runningSessionId) {
        QMessageBox::information(this, QStringLiteral("无法删除"),
                                 QStringLiteral("运行中的会话不能删除。"));
        return;
    }
    QString title;
    for (const SessionInfo& info : m_sessions) {
        if (info.id == id) {
            title = info.title;
            break;
        }
    }
    const auto answer = QMessageBox::question(
        this, QStringLiteral("删除会话"),
        QStringLiteral("确定删除会话「%1」？\n此操作不可撤销。").arg(title),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes) return;
    QString error;
    if (!m_store.remove(id, &error)) {
        QMessageBox::warning(this, QStringLiteral("删除失败"), error);
        return;
    }
    if (m_currentSessionId == id) m_currentSessionId.clear();
    reload();
    notifyChanged();
}

SessionStore& SessionPanel::store() { return m_store; }
const SessionStore& SessionPanel::store() const { return m_store; }

int SessionPanel::visibleSessionCount() const {
    if (!m_list) return 0;
    int count = 0;
    for (int i = 0; i < m_list->count(); ++i) {
        if (!m_list->item(i)->isHidden()) ++count;
    }
    return count;
}

}  // namespace pc::qtstudio
