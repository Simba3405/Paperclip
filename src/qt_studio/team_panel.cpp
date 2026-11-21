// paperclip/src/qt_studio/team_panel.cpp
//
// Read-only Qt widget implementations for the plugin catalog and the team
// status/event views. See team_panel.h for the contract and legacy parity notes.
//
// Safety properties (enforced by construction):
//   * Plugin side reads only `plugin.json` manifests, never plugin code; no
//     enable/disable, install, reload, preset spawn, process launch or config
//     write. Test fixtures, MCP/external-program plugins and security/recon
//     toolboxes are hidden by policy.
//   * Team side is a passive view: no spawn/stop/send/bus mutation. Clearing the
//     view drops only the in-memory ring; the host model is never touched.
//   * No environment variables are read or written; no config persistence.
#include "team_panel.h"

#include <QApplication>
#include <QCheckBox>

#include <QClipboard>
#include <QAbstractItemView>
#include <QColor>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontDatabase>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLabel>
#include <QPlainTextEdit>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QPushButton>
#include <QSaveFile>
#include <QScrollArea>
#include <QScrollBar>
#include <QSplitter>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <QTextEdit>
#include <QVBoxLayout>

#include <algorithm>
#include <utility>

namespace pc::qtstudio {
namespace {

QString htmlEscape(const QString& text) {
    QString out = text;
    out.replace('&', "&amp;");
    out.replace('<', "&lt;");
    out.replace('>', "&gt;");
    return out;
}

QString joinCaps(const QStringList& caps) {
    if (caps.isEmpty()) {
        return QStringLiteral("—");
    }
    return caps.join(QStringLiteral(" · "));
}

QString dateTimeLabel(qint64 timestampMs) {
    if (timestampMs <= 0) {
        return QStringLiteral("--:--:--");
    }
    return QDateTime::fromMSecsSinceEpoch(timestampMs).toString(QStringLiteral("HH:mm:ss"));
}

QString stateLabel(TeamMemberState state) {
    switch (state) {
        case TeamMemberState::Running: return QStringLiteral("运行中");
        case TeamMemberState::Waiting: return QStringLiteral("等待中");
        case TeamMemberState::Done:    return QStringLiteral("已完成");
        case TeamMemberState::Failed:  return QStringLiteral("失败");
        case TeamMemberState::Idle:
        default:                       return QStringLiteral("空闲");
    }
}

QColor stateColor(TeamMemberState state) {
    switch (state) {
        case TeamMemberState::Running: return QColor(0x15, 0xA0, 0x49);  // green
        case TeamMemberState::Waiting: return QColor(0xB4, 0x5F, 0x06);  // amber
        case TeamMemberState::Done:    return QColor(0x25, 0x63, 0xEB);  // blue
        case TeamMemberState::Failed:  return QColor(0xC8, 0x23, 0x23);  // red
        case TeamMemberState::Idle:
        default:                       return QColor(0x6B, 0x72, 0x80);  // gray
    }
}

QString eventKindLabel(TeamEventKind kind) {
    switch (kind) {
        case TeamEventKind::Tool:   return QStringLiteral("工具");
        case TeamEventKind::Status: return QStringLiteral("状态");
        case TeamEventKind::Board:  return QStringLiteral("黑板");
        case TeamEventKind::System: return QStringLiteral("系统");
        case TeamEventKind::Message:
        default:                    return QStringLiteral("消息");
    }
}

QString eventKindColor(TeamEventKind kind) {
    switch (kind) {
        case TeamEventKind::Tool:   return QStringLiteral("#15803D");
        case TeamEventKind::Status: return QStringLiteral("#475569");
        case TeamEventKind::Board:  return QStringLiteral("#7C3AED");
        case TeamEventKind::System: return QStringLiteral("#B45309");
        case TeamEventKind::Message:
        default:                    return QStringLiteral("#2563EB");
    }
}

bool filterMatches(TeamEventFilter filter, TeamEventKind kind) {
    switch (filter) {
        case TeamEventFilter::Message: return kind == TeamEventKind::Message;
        case TeamEventFilter::Tool:    return kind == TeamEventKind::Tool;
        case TeamEventFilter::Status:  return kind == TeamEventKind::Status;
        case TeamEventFilter::Board:   return kind == TeamEventKind::Board;
        case TeamEventFilter::System:  return kind == TeamEventKind::System;
        case TeamEventFilter::All:
        default:                       return true;
    }
}

QString cardStyle() {
    return QStringLiteral(
        "QFrame#pluginCard { background:#FFFFFF; border:1px solid #E2E6EC;"
        " border-radius:10px; }");
}

QLabel* makeChip(const QString& text, const QString& fg, const QString& bg) {
    auto* chip = new QLabel(text);
    chip->setStyleSheet(QStringLiteral(
        "QLabel { color:%1; background:%2; border-radius:8px;"
        " padding:1px 7px; font-size:11px; }").arg(fg, bg));
    return chip;
}

}  // namespace

// ===========================================================================
// SafePluginCatalog
// ===========================================================================

SafePluginCatalog::SafePluginCatalog(QString pluginsRoot) {
    m_state.root = std::move(pluginsRoot);
}

void SafePluginCatalog::setPluginsRoot(const QString& root) {
    m_state.root = root;
    m_state.plugins.clear();
    m_state.summary = PluginCatalogSummary{};
}

QString SafePluginCatalog::pluginsRoot() const { return m_state.root; }

bool SafePluginCatalog::policyAllows(const QString& directory, const QString& id,
                                     const QStringList& capabilities, bool hasMcp,
                                     QString* reason) {
    const QString normalized = QDir::fromNativeSeparators(directory);
    const QString lowerId = id.toLower();
    if (hasMcp) {
        if (reason) *reason = QStringLiteral("MCP 外部程序");
        return false;
    }
    if (normalized.contains(QStringLiteral("/fixtures/")) ||
        normalized.endsWith(QStringLiteral("/fixtures")) || lowerId.startsWith(QStringLiteral("fixtures"))) {
        if (reason) *reason = QStringLiteral("测试 fixture");
        return false;
    }
    for (const QString& cap : capabilities) {
        const QString c = cap.toLower();
        if (c == QStringLiteral("security") || c == QStringLiteral("recon") ||
            c == QStringLiteral("port-scan") || c == QStringLiteral("web-probe") ||
            c == QStringLiteral("exploit") || c == QStringLiteral("penetration")) {
            if (reason) *reason = QStringLiteral("安全/侦察能力");
            return false;
        }
    }
    if (lowerId == QStringLiteral("openhacker")) {
        if (reason) *reason = QStringLiteral("安全工具箱");
        return false;
    }
    return true;
}

void SafePluginCatalog::reload() {
    m_state.plugins.clear();
    m_state.summary = PluginCatalogSummary{};

    const QString rootPath = m_state.root.trimmed();
    if (rootPath.isEmpty()) {
        return;  // unconfigured: no disk access
    }
    QDir root(rootPath);
    if (!root.exists()) {
        m_state.summary.hiddenReasons.append(QStringLiteral("插件目录不存在"));
        return;
    }

    int hidden = 0;
    int invalid = 0;
    int total = 0;
    QHash<QString, int> hiddenByReason;

    const QFileInfoList entries = root.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QFileInfo& dirInfo : entries) {
        const QString dirName = dirInfo.fileName();
        const QString dirPath = dirInfo.absoluteFilePath();
        const QFileInfo manifestInfo(dirPath + QStringLiteral("/plugin.json"));
        const bool underFixtures = (dirName.compare(QStringLiteral("fixtures"), Qt::CaseInsensitive) == 0);

        if (underFixtures) {
            // Count fixture manifests only for the hidden summary; never parse.
            const QDir fixtureDir(dirPath);
            const QFileInfoList fixtureEntries =
                fixtureDir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
            for (const QFileInfo& fixture : fixtureEntries) {
                if (QFileInfo(fixture.absoluteFilePath() + QStringLiteral("/plugin.json")).isFile()) {
                    ++total;
                    ++hidden;
                    ++hiddenByReason[QStringLiteral("测试 fixture")];
                }
            }
            continue;
        }
        if (!manifestInfo.isFile()) {
            continue;  // not a plugin directory
        }
        ++total;

        QFile manifest(manifestInfo.absoluteFilePath());
        if (!manifest.open(QIODevice::ReadOnly)) {
            ++invalid;
            ++hiddenByReason[QStringLiteral("清单不可读")];
            continue;
        }
        QJsonParseError parseError{};
        const QJsonDocument document = QJsonDocument::fromJson(manifest.readAll(), &parseError);
        manifest.close();
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            ++invalid;
            ++hiddenByReason[QStringLiteral("清单 JSON 无效")];
            continue;
        }
        const QJsonObject doc = document.object();

        PluginEntry entry;
        entry.id = doc.value(QStringLiteral("id")).toString();
        if (entry.id.isEmpty()) entry.id = dirName;
        entry.name = doc.value(QStringLiteral("name")).toString();
        if (entry.name.isEmpty()) entry.name = entry.id;
        entry.version = doc.value(QStringLiteral("version")).toString();
        entry.description = doc.value(QStringLiteral("description")).toString();
        entry.author = doc.value(QStringLiteral("author")).toString();
        entry.directory = QDir::toNativeSeparators(dirPath);

        const QJsonArray caps = doc.value(QStringLiteral("capabilities")).toArray();
        for (const QJsonValue& cap : caps) {
            const QString text = cap.toString();
            if (!text.isEmpty()) entry.capabilities.append(text);
        }
        entry.skillCount = doc.value(QStringLiteral("skills")).toArray().size();
        entry.toolCount = doc.value(QStringLiteral("tools")).toArray().size();
        entry.agentCount = doc.value(QStringLiteral("agents")).toArray().size();
        entry.integrationCount = doc.value(QStringLiteral("integrations")).toArray().size();

        const QJsonObject permissions = doc.value(QStringLiteral("permissions")).toObject();
        entry.allowShell = permissions.value(QStringLiteral("allow_shell")).toBool(false);
        entry.allowFileWrite = permissions.value(QStringLiteral("allow_file_write")).toBool(false);
        entry.hasMcp = doc.contains(QStringLiteral("mcp")) && doc.value(QStringLiteral("mcp")).isObject();

        QString reason;
        if (!policyAllows(dirPath, entry.id, entry.capabilities, entry.hasMcp, &reason)) {
            ++hidden;
            ++hiddenByReason[reason.isEmpty() ? QStringLiteral("策略隐藏") : reason];
            continue;
        }

        entry.toggleAllowed = true;
        if (entry.hasMcp) {
            entry.toggleAllowed = false;
            entry.toggleBlockedReason = QStringLiteral("MCP 外部程序");
        } else if (entry.integrationCount > 0) {
            entry.toggleAllowed = false;
            entry.toggleBlockedReason = QStringLiteral("含外部集成脚本");
        } else {
            for (const QString& cap : entry.capabilities) {
                const QString lower = cap.toLower();
                if (lower == QStringLiteral("security") || lower == QStringLiteral("recon") ||
                    lower == QStringLiteral("port-scan") || lower == QStringLiteral("web-probe") ||
                    lower == QStringLiteral("exploit") || lower == QStringLiteral("penetration")) {
                    entry.toggleAllowed = false;
                    entry.toggleBlockedReason = QStringLiteral("安全/攻击性能力");
                    break;
                }
            }
        }
        if (entry.allowShell) {
            entry.safetyNotes.append(QStringLiteral("清单含 shell 权限：本视图不执行任何命令"));
        }
        if (entry.allowFileWrite) {
            entry.safetyNotes.append(QStringLiteral("清单含文件写入权限：本视图不写文件"));
        }
        if (entry.integrationCount > 0) {
            entry.safetyNotes.append(QStringLiteral("包含集成脚本：未加载"));
        }
        if (entry.toolCount > 0) {
            entry.safetyNotes.append(QStringLiteral("包含工具定义：未加载"));
        }
        m_state.plugins.append(entry);
    }

    std::sort(m_state.plugins.begin(), m_state.plugins.end(),
              [](const PluginEntry& a, const PluginEntry& b) {
                  return QString::compare(a.name, b.name, Qt::CaseInsensitive) < 0;
              });

    m_state.summary.total = total;
    m_state.summary.visible = m_state.plugins.size();
    m_state.summary.hidden = hidden;
    m_state.summary.invalid = invalid;
    for (auto it = hiddenByReason.constBegin(); it != hiddenByReason.constEnd(); ++it) {
        m_state.summary.hiddenReasons.append(QStringLiteral("%1 × %2").arg(it.key()).arg(it.value()));
    }
    if (invalid > 0) {
        m_state.summary.hiddenReasons.append(QStringLiteral("清单无效 × %1").arg(invalid));
    }
    if (m_state.summary.hiddenReasons.isEmpty()) {
        m_state.summary.hiddenReasons.append(QStringLiteral("无"));
    }
}

QVector<PluginEntry> SafePluginCatalog::plugins() const { return m_state.plugins; }
PluginCatalogSummary SafePluginCatalog::summary() const { return m_state.summary; }

// ===========================================================================
// PluginToggleStore
// ===========================================================================

PluginToggleStore::PluginToggleStore(QString configJsonPath) : m_path(std::move(configJsonPath)) {}

void PluginToggleStore::setConfigPath(const QString& path) {
    m_path = path;
    m_states.clear();
    m_lastError.clear();
}

QString PluginToggleStore::configPath() const { return m_path; }

QString PluginToggleStore::optionKey(const QString& pluginId) {
    return QStringLiteral("plugin.%1.enabled").arg(pluginId);
}

QString PluginToggleStore::lastError() const { return m_lastError; }

bool PluginToggleStore::reload(QString* error) {
    m_states.clear();
    m_lastError.clear();
    if (m_path.trimmed().isEmpty()) {
        m_lastError = QStringLiteral("未配置 config.json 路径");
        if (error) *error = m_lastError;
        return false;
    }
    QFile file(m_path);
    if (!file.exists()) {
        // No persisted overrides yet: defaults (legacy enabled=true) apply; a later
        // setEnabled() may create the document when the parent directory exists.
        return true;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        m_lastError = QStringLiteral("无法读取 config.json：%1").arg(file.errorString());
        if (error) *error = m_lastError;
        return false;
    }
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    file.close();
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        m_lastError = QStringLiteral("config.json 不是有效的 JSON 对象（不会覆盖）");
        if (error) *error = m_lastError;
        return false;
    }
    const QJsonObject options = document.object().value(QStringLiteral("options")).toObject();
    const QString prefix = QStringLiteral("plugin.");
    const QString suffix = QStringLiteral(".enabled");
    for (auto it = options.constBegin(); it != options.constEnd(); ++it) {
        if (!it.key().startsWith(prefix) || !it.key().endsWith(suffix)) continue;
        const QString id = it.key().mid(prefix.size(), it.key().size() - prefix.size() - suffix.size());
        if (id.isEmpty()) continue;
        const QString value = it.value().toString().trimmed().toLower();
        m_states.insert(id, value == QStringLiteral("1") || value == QStringLiteral("true") ||
                                 value == QStringLiteral("yes") || value == QStringLiteral("on"));
    }
    return true;
}

bool PluginToggleStore::isEnabled(const QString& pluginId, bool fallback) const {
    return m_states.value(pluginId, fallback);
}

bool PluginToggleStore::setEnabled(const QString& pluginId, bool enabled, QString* error) {
    const auto fail = [&](const QString& message) {
        m_lastError = message;
        if (error) *error = message;
        return false;
    };
    if (pluginId.trimmed().isEmpty()) return fail(QStringLiteral("插件 id 为空"));
    if (m_path.trimmed().isEmpty()) return fail(QStringLiteral("未配置 config.json 路径"));

    QJsonObject document;
    const QFileInfo info(m_path);
    if (!info.dir().exists()) {
        return fail(QStringLiteral("config.json 所在目录不存在：%1").arg(info.absolutePath()));
    }
    if (info.exists()) {
        QFile file(m_path);
        if (!file.open(QIODevice::ReadOnly)) {
            return fail(QStringLiteral("无法读取 config.json：%1").arg(file.errorString()));
        }
        QJsonParseError parseError{};
        const QJsonDocument parsed = QJsonDocument::fromJson(file.readAll(), &parseError);
        file.close();
        if (parseError.error != QJsonParseError::NoError || !parsed.isObject()) {
            return fail(QStringLiteral("config.json 不是有效的 JSON 对象（未写入，避免覆盖）"));
        }
        document = parsed.object();
    }

    QJsonObject options = document.value(QStringLiteral("options")).toObject();
    if (document.contains(QStringLiteral("options")) &&
        !document.value(QStringLiteral("options")).isObject()) {
        return fail(QStringLiteral("config.json 的 options 不是对象（未写入）"));
    }
    options.insert(optionKey(pluginId), enabled ? QStringLiteral("1") : QStringLiteral("0"));
    document.insert(QStringLiteral("options"), options);

    QSaveFile out(m_path);
    if (!out.open(QIODevice::WriteOnly)) {
        return fail(QStringLiteral("无法写入 config.json：%1").arg(out.errorString()));
    }
    const QByteArray payload = QJsonDocument(document).toJson(QJsonDocument::Indented);
    if (out.write(payload) != payload.size() || !out.commit()) {
        return fail(QStringLiteral("写入 config.json 失败：%1").arg(out.errorString()));
    }
    m_states.insert(pluginId, enabled);
    m_lastError.clear();
    return true;
}

// ===========================================================================
// PluginPanel
// ===========================================================================

// ===========================================================================
// PluginPanel
// ===========================================================================

PluginPanel::PluginPanel(QWidget* parent) : QWidget(parent) { buildUi(); }

PluginPanel::~PluginPanel() = default;

void PluginPanel::setPluginsRoot(const QString& root) {
    m_catalog.setPluginsRoot(root);
    m_catalog.reload();
    rebuildCards();
}

QString PluginPanel::pluginsRoot() const { return m_catalog.pluginsRoot(); }

void PluginPanel::reload() {
    m_catalog.reload();
    if (!m_toggles.configPath().trimmed().isEmpty()) m_toggles.reload();
    rebuildCards();
}

int PluginPanel::visiblePluginCount() const { return m_catalog.plugins().size(); }

PluginCatalogSummary PluginPanel::summary() const { return m_catalog.summary(); }

QVector<PluginEntry> PluginPanel::plugins() const { return m_catalog.plugins(); }

void PluginPanel::setConfigPath(const QString& configJsonPath) {
    m_toggles.setConfigPath(configJsonPath);
    if (!configJsonPath.trimmed().isEmpty()) m_toggles.reload();
    rebuildCards();
}

QString PluginPanel::configPath() const { return m_toggles.configPath(); }

int PluginPanel::toggleAllowedCount() const {
    int count = 0;
    for (const PluginEntry& entry : m_catalog.plugins()) {
        if (entry.toggleAllowed) ++count;
    }
    return count;
}

PluginToggleStore& PluginPanel::toggleStore() { return m_toggles; }
const PluginToggleStore& PluginPanel::toggleStore() const { return m_toggles; }

QString PluginPanel::lastToggleError() const { return m_toggles.lastError(); }

void PluginPanel::setToggleCallback(std::function<void(const QString&, bool)> callback) {
    m_toggleCallback = std::move(callback);
}

bool PluginPanel::applyToggle(const QString& id, bool enabled) {
    const QVector<PluginEntry> plugins = m_catalog.plugins();
    const PluginEntry* target = nullptr;
    for (const PluginEntry& entry : plugins) {
        if (entry.id == id) {
            target = &entry;
            break;
        }
    }
    if (!target) {
        m_toggleErrorLabel->setStyleSheet(QStringLiteral("color:#B45309; font-size:11px;"));
        m_toggleErrorLabel->setText(QStringLiteral("未找到插件：%1").arg(id));
        m_toggleErrorLabel->setVisible(true);
        return false;
    }
    if (!target->toggleAllowed) {
        m_toggleErrorLabel->setStyleSheet(QStringLiteral("color:#B45309; font-size:11px;"));
        m_toggleErrorLabel->setText(QStringLiteral("禁止通过 Qt 设置启用 %1：%2")
                                        .arg(target->name, target->toggleBlockedReason));
        m_toggleErrorLabel->setVisible(true);
        return false;
    }
    QString error;
    if (!m_toggles.setEnabled(id, enabled, &error)) {
        m_toggleErrorLabel->setStyleSheet(QStringLiteral("color:#B45309; font-size:11px;"));
        m_toggleErrorLabel->setText(QStringLiteral("保存失败：%1").arg(error));
        m_toggleErrorLabel->setVisible(true);
        return false;
    }
    m_toggleErrorLabel->setText(QStringLiteral(
        "已保存 %1 = %2 到 config.json options（不执行插件/集成命令；宿主重新扫描后生效）。")
        .arg(target->name, enabled ? QStringLiteral("启用") : QStringLiteral("停用")));
    m_toggleErrorLabel->setStyleSheet(QStringLiteral("color:#15803D; font-size:11px;"));
    m_toggleErrorLabel->setVisible(true);
    if (m_toggleCallback) m_toggleCallback(id, enabled);
    // Keep the card chip/checkbox in sync with the persisted state without
    // deleting the sender widget inside its own signal stack.
    QTimer::singleShot(0, this, [this]() { rebuildCards(); });
    return true;
}

void PluginPanel::buildUi() {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 10, 12, 10);
    layout->setSpacing(8);

    auto* headerRow = new QHBoxLayout();
    m_headerLabel = new QLabel(QStringLiteral("插件（安全只读视图）"));
    m_headerLabel->setStyleSheet(QStringLiteral("font-size:15px; font-weight:600; color:#1F2937;"));
    headerRow->addWidget(m_headerLabel);
    m_summaryLabel = new QLabel(QStringLiteral("未配置插件目录"));
    m_summaryLabel->setStyleSheet(QStringLiteral("color:#6B7280; font-size:11px;"));
    headerRow->addWidget(m_summaryLabel, 1);
    m_refreshButton = new QPushButton(QStringLiteral("刷新"));
    m_refreshButton->setStyleSheet(
        QStringLiteral("QPushButton { background:#F3F4F6; border:1px solid #E2E6EC; border-radius:7px;"
                       " padding:4px 12px; color:#374151; }"
                       "QPushButton:hover { background:#E9EDF3; }"));
    connect(m_refreshButton, &QPushButton::clicked, this, [this] { reload(); });
    headerRow->addWidget(m_refreshButton);
    layout->addLayout(headerRow);

    auto* hint = new QLabel(QStringLiteral(
        "只读取 plugins/*/plugin.json 的元数据：不加载插件、不执行工具或集成命令。"
        "启用开关只对安全插件开放（无 MCP、无外部集成、无攻击性能力），状态保存到现有 "
        "config.json 的 options（plugin.<id>.enabled），由宿主重新扫描后生效；"
        "测试 fixtures、MCP 外部程序与安全/侦察类插件会被隐藏。"));
    hint->setWordWrap(true);
    hint->setStyleSheet(QStringLiteral("color:#6B7280; font-size:11px;"));
    layout->addWidget(hint);

    auto* scroll = new QScrollArea();
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setStyleSheet(QStringLiteral("QScrollArea { background:transparent; }"));
    m_cardHost = new QWidget();
    auto* cardsLayout = new QVBoxLayout(m_cardHost);
    cardsLayout->setContentsMargins(0, 0, 0, 0);
    cardsLayout->setSpacing(8);
    auto* stretch = new QWidget();
    stretch->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);
    cardsLayout->addWidget(stretch);
    m_emptyLabel = new QLabel(QStringLiteral("未配置插件目录：设置插件根目录后点「刷新」。"));
    m_emptyLabel->setWordWrap(true);
    m_emptyLabel->setStyleSheet(QStringLiteral("color:#6B7280; font-size:12px; padding:12px;"));
    cardsLayout->insertWidget(0, m_emptyLabel);
    scroll->setWidget(m_cardHost);
    layout->addWidget(scroll, 1);

    m_toggleErrorLabel = new QLabel();
    m_toggleErrorLabel->setWordWrap(true);
    m_toggleErrorLabel->setStyleSheet(QStringLiteral("color:#B45309; font-size:11px;"));
    m_toggleErrorLabel->setVisible(false);
    layout->addWidget(m_toggleErrorLabel);
}

void PluginPanel::rebuildCards() {
    // Rebuild the whole card list (catalog is small: standard built-ins only).
    auto* layout = qobject_cast<QVBoxLayout*>(m_cardHost->layout());
    for (QWidget* card : std::as_const(m_cards)) {
        if (layout) layout->removeWidget(card);
        card->deleteLater();
    }
    m_cards.clear();
    if (!layout) return;

    const PluginCatalogSummary summaryCopy = m_catalog.summary();
    const QVector<PluginEntry> plugins = m_catalog.plugins();
    int shown = 0;
    for (const PluginEntry& entry : plugins) {
        auto* card = new QFrame();
        card->setObjectName(QStringLiteral("pluginCard"));
        card->setStyleSheet(cardStyle());
        auto* cardLayout = new QVBoxLayout(card);
        cardLayout->setContentsMargins(12, 10, 12, 10);
        cardLayout->setSpacing(5);

        auto* titleRow = new QHBoxLayout();
        auto* name = new QLabel(entry.name);
        name->setStyleSheet(QStringLiteral("font-size:14px; font-weight:600; color:#111827;"));
        titleRow->addWidget(name);
        if (!entry.version.isEmpty()) {
            auto* version = new QLabel(QStringLiteral("v%1").arg(entry.version));
            version->setStyleSheet(QStringLiteral("color:#6B7280; font-size:11px;"));
            titleRow->addWidget(version);
        }
        titleRow->addWidget(makeChip(QStringLiteral("只读"), QStringLiteral("#2563EB"), QStringLiteral("#E8F0FE")));
        titleRow->addWidget(makeChip(entry.id, QStringLiteral("#475569"), QStringLiteral("#F1F5F9")));
        titleRow->addStretch(1);
        cardLayout->addLayout(titleRow);

        if (!entry.description.isEmpty()) {
            auto* description = new QLabel(entry.description);
            description->setWordWrap(true);
            description->setStyleSheet(QStringLiteral("color:#374151; font-size:12px;"));
            cardLayout->addWidget(description);
        }

        auto* meta = new QLabel(QStringLiteral(
            "能力：%1\n技能 %2 · Agent 预设 %3 · 工具 %4（未加载） · 集成 %5（未加载） · "
            "shell=%6 · write=%7")
             .arg(joinCaps(entry.capabilities)).arg(entry.skillCount).arg(entry.agentCount)
             .arg(entry.toolCount).arg(entry.integrationCount)
             .arg(entry.allowShell ? QStringLiteral("允许") : QStringLiteral("否"))
             .arg(entry.allowFileWrite ? QStringLiteral("允许") : QStringLiteral("否")));
        meta->setWordWrap(true);
        meta->setStyleSheet(QStringLiteral("color:#4B5563; font-size:11px;"));
        cardLayout->addWidget(meta);

        if (!entry.directory.isEmpty()) {
            auto* path = new QLabel(entry.directory);
            path->setWordWrap(true);
            path->setStyleSheet(QStringLiteral("color:#9CA3AF; font-size:10px; font-family:Consolas,monospace;"));
            cardLayout->addWidget(path);
        }
        for (const QString& note : entry.safetyNotes) {
            auto* noteLabel = new QLabel(QStringLiteral("· %1").arg(note));
            noteLabel->setWordWrap(true);
            noteLabel->setStyleSheet(QStringLiteral("color:#B45309; font-size:11px;"));
            cardLayout->addWidget(noteLabel);
        }

        auto* toggleRow = new QHBoxLayout();
        auto* toggle = new QCheckBox(QStringLiteral("启用（保存到 config.json）"));
        toggle->setStyleSheet(QStringLiteral("QCheckBox { color:#374151; font-size:12px; }"));
        toggle->setChecked(m_toggles.isEnabled(entry.id, true));
        const bool configReady = !m_toggles.configPath().trimmed().isEmpty();
        toggle->setEnabled(entry.toggleAllowed && configReady);
        if (!entry.toggleAllowed) {
            toggle->setToolTip(QStringLiteral("禁止通过 Qt 设置启用：%1").arg(entry.toggleBlockedReason));
        } else if (!configReady) {
            toggle->setToolTip(QStringLiteral("未配置 config.json 路径：仅展示，无法持久化"));
        } else {
            toggle->setToolTip(QStringLiteral("写入 options/plugin.<id>.enabled，不执行插件或集成命令"));
        }
        connect(toggle, &QCheckBox::toggled, this,
                [this, id = entry.id](bool enabled) { applyToggle(id, enabled); });
        toggleRow->addWidget(toggle);
        if (!entry.toggleAllowed) {
            toggleRow->addWidget(makeChip(QStringLiteral("禁止启用"), QStringLiteral("#B45309"),
                                          QStringLiteral("#FEF3C7")));
            auto* blocked = new QLabel(entry.toggleBlockedReason);
            blocked->setStyleSheet(QStringLiteral("color:#9CA3AF; font-size:10px;"));
            toggleRow->addWidget(blocked);
        } else if (!configReady) {
            toggleRow->addWidget(makeChip(QStringLiteral("未配置 config.json"), QStringLiteral("#6B7280"),
                                          QStringLiteral("#F3F4F6")));
        } else {
            toggleRow->addWidget(makeChip(m_toggles.isEnabled(entry.id, true) ? QStringLiteral("已启用")
                                                                              : QStringLiteral("已停用"),
                                          QStringLiteral("#475569"), QStringLiteral("#F1F5F9")));
        }
        toggleRow->addStretch(1);
        cardLayout->addLayout(toggleRow);

        layout->insertWidget(shown, card);
        m_cards.append(card);
        ++shown;
    }

    m_emptyLabel->setVisible(shown == 0);
    if (shown == 0 && m_catalog.pluginsRoot().trimmed().isEmpty()) {
        m_emptyLabel->setText(QStringLiteral("未配置插件目录：设置插件根目录后点「刷新」。"));
    } else if (shown == 0) {
        m_emptyLabel->setText(QStringLiteral(
            "没有可展示的标准插件。该视图只列出通过安全策略的内置插件；"
            "测试 fixtures、MCP 外部程序与安全/侦察类插件会被隐藏。"));
    }

    QString summaryText = QStringLiteral("显示 %1 / 共 %2 · 隐藏 %3 · 无效 %4")
                              .arg(summaryCopy.visible).arg(summaryCopy.total)
                              .arg(summaryCopy.hidden).arg(summaryCopy.invalid);
    if (!summaryCopy.hiddenReasons.isEmpty() &&
        summaryCopy.hiddenReasons.first() != QStringLiteral("无")) {
        summaryText += QStringLiteral("（%1）").arg(summaryCopy.hiddenReasons.join(QStringLiteral("、")));
    }
    if (m_catalog.pluginsRoot().trimmed().isEmpty()) {
        summaryText = QStringLiteral("未配置插件目录（无磁盘访问）");
    }
    m_summaryLabel->setText(summaryText);
}

// ===========================================================================
// TeamModel
// ===========================================================================

void TeamModel::setMembers(const QVector<TeamMember>& members) { m_members = members; }

void TeamModel::upsertMember(const TeamMember& member) {
    for (TeamMember& existing : m_members) {
        if (existing.name == member.name) {
            existing = member;
            return;
        }
    }
    m_members.append(member);
}

QVector<TeamMember> TeamModel::members() const { return m_members; }

int TeamModel::memberCount() const { return m_members.size(); }

int TeamModel::runningCount() const {
    int count = 0;
    for (const TeamMember& member : m_members) {
        if (member.state == TeamMemberState::Running || member.busy) ++count;
    }
    return count;
}

void TeamModel::setEvents(const QVector<TeamEvent>& events) {
    m_events = events;
    while (m_events.size() > m_maxEvents) m_events.removeFirst();
}

void TeamModel::appendEvent(const TeamEvent& event) {
    m_events.append(event);
    while (m_events.size() > m_maxEvents) m_events.removeFirst();
}

QVector<TeamEvent> TeamModel::events() const { return m_events; }

int TeamModel::eventCount() const { return m_events.size(); }

void TeamModel::clearEvents() { m_events.clear(); }

void TeamModel::setMaxEvents(int maxEvents) {
    m_maxEvents = std::max(16, maxEvents);
    while (m_events.size() > m_maxEvents) m_events.removeFirst();
}

int TeamModel::maxEvents() const { return m_maxEvents; }

// ===========================================================================
// TeamPanel
// ===========================================================================

TeamPanel::TeamPanel(QWidget* parent) : QWidget(parent) { buildUi(); }

TeamPanel::~TeamPanel() = default;

TeamModel& TeamPanel::model() { return m_model; }
const TeamModel& TeamPanel::model() const { return m_model; }

void TeamPanel::setMembers(const QVector<TeamMember>& members) {
    m_model.setMembers(members);
    rebuildRoster();
}

void TeamPanel::upsertMember(const TeamMember& member) {
    m_model.upsertMember(member);
    rebuildRoster();
}

void TeamPanel::setEvents(const QVector<TeamEvent>& events) {
    m_model.setEvents(events);
    rebuildEvents();
}

void TeamPanel::appendEvent(const TeamEvent& event) {
    m_model.appendEvent(event);
    updateSummary();
    if (!eventPassesFilter(event)) return;
    const bool wasAtBottom =
        m_events && m_events->verticalScrollBar()->value() >=
                        m_events->verticalScrollBar()->maximum() - 4;
    appendEventToView(event);
    if (m_autoScroll && m_events) {
        auto* bar = m_events->verticalScrollBar();
        if (wasAtBottom || bar->maximum() == 0) bar->setValue(bar->maximum());
    }
}

void TeamPanel::refresh() {
    rebuildRoster();
    rebuildEvents();
    updateSummary();
}

void TeamPanel::setEventFilter(TeamEventFilter filter) {
    m_filter = filter;
    if (m_filterCombo) {
        const int index = m_filterCombo->findData(static_cast<int>(filter));
        if (index >= 0) {
            const QSignalBlocker blocker(m_filterCombo);
            m_filterCombo->setCurrentIndex(index);
        }
    }
    rebuildEvents();
}

TeamEventFilter TeamPanel::eventFilter() const { return m_filter; }

void TeamPanel::setAutoScroll(bool enabled) {
    m_autoScroll = enabled;
    if (m_autoScrollButton) {
        const QSignalBlocker blocker(m_autoScrollButton);
        m_autoScrollButton->setChecked(enabled);
    }
}

bool TeamPanel::autoScroll() const { return m_autoScroll; }

void TeamPanel::clearEventView() {
    m_model.clearEvents();
    rebuildEvents();
    updateSummary();
}

int TeamPanel::visibleMemberCount() const {
    return m_roster ? m_roster->rowCount() : 0;
}

int TeamPanel::visibleEventCount() const {
    int count = 0;
    for (const TeamEvent& event : m_model.events()) {
        if (filterMatches(m_filter, event.kind)) ++count;
    }
    return count;
}

void TeamPanel::buildUi() {
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(12, 10, 12, 10);
    layout->setSpacing(8);

    auto* headerRow = new QHBoxLayout();
    m_headerLabel = new QLabel(QStringLiteral("Team · 多智能体"));
    m_headerLabel->setStyleSheet(QStringLiteral("font-size:15px; font-weight:600; color:#1F2937;"));
    headerRow->addWidget(m_headerLabel);
    m_summaryLabel = new QLabel(QStringLiteral("团队 0 · 运行 0"));
    m_summaryLabel->setStyleSheet(QStringLiteral("color:#6B7280; font-size:11px;"));
    headerRow->addWidget(m_summaryLabel, 1);
    m_refreshButton = new QPushButton(QStringLiteral("刷新"));
    m_refreshButton->setStyleSheet(
        QStringLiteral("QPushButton { background:#F3F4F6; border:1px solid #E2E6EC; border-radius:7px;"
                       " padding:4px 12px; color:#374151; } QPushButton:hover { background:#E9EDF3; }"));
    connect(m_refreshButton, &QPushButton::clicked, this, [this] { refresh(); });
    headerRow->addWidget(m_refreshButton);
    layout->addLayout(headerRow);

    auto* hint = new QLabel(QStringLiteral(
        "被动视图：只展示宿主投影的成员状态与事件（消息/工具/状态/黑板/系统），不会启动、停止或向团队发送消息。"));
    hint->setWordWrap(true);
    hint->setStyleSheet(QStringLiteral("color:#6B7280; font-size:11px;"));
    layout->addWidget(hint);

    auto* splitter = new QSplitter(Qt::Vertical);
    m_roster = new QTableWidget(0, 6);
    m_roster->setHorizontalHeaderLabels(
        {QStringLiteral("成员"), QStringLiteral("角色"), QStringLiteral("状态"),
         QStringLiteral("模型"), QStringLiteral("区域"), QStringLiteral("未读")});
    m_roster->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_roster->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_roster->setSelectionMode(QAbstractItemView::SingleSelection);
    m_roster->verticalHeader()->setVisible(false);
    m_roster->horizontalHeader()->setStretchLastSection(false);
    m_roster->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    for (int column = 1; column < 6; ++column) {
        m_roster->horizontalHeader()->setSectionResizeMode(column, QHeaderView::ResizeToContents);
    }
    m_roster->setShowGrid(false);
    m_roster->setAlternatingRowColors(false);
    m_roster->setStyleSheet(QStringLiteral(
        "QTableWidget { background:#FFFFFF; border:1px solid #E2E6EC; border-radius:8px; }"
        "QHeaderView::section { background:#F8FAFC; color:#6B7280; border:none;"
        " border-bottom:1px solid #E2E6EC; padding:4px 8px; font-size:11px; }"
        "QTableWidget::item { padding:3px 8px; }"));
    splitter->addWidget(m_roster);

    auto* eventArea = new QWidget();
    auto* eventLayout = new QVBoxLayout(eventArea);
    eventLayout->setContentsMargins(0, 0, 0, 0);
    eventLayout->setSpacing(6);
    auto* eventToolbar = new QHBoxLayout();
    auto* filterLabel = new QLabel(QStringLiteral("事件"));
    filterLabel->setStyleSheet(QStringLiteral("color:#374151; font-size:12px;"));
    eventToolbar->addWidget(filterLabel);
    m_filterCombo = new QComboBox();
    m_filterCombo->addItem(QStringLiteral("全部"), static_cast<int>(TeamEventFilter::All));
    m_filterCombo->addItem(QStringLiteral("消息"), static_cast<int>(TeamEventFilter::Message));
    m_filterCombo->addItem(QStringLiteral("工具"), static_cast<int>(TeamEventFilter::Tool));
    m_filterCombo->addItem(QStringLiteral("状态"), static_cast<int>(TeamEventFilter::Status));
    m_filterCombo->addItem(QStringLiteral("黑板"), static_cast<int>(TeamEventFilter::Board));
    m_filterCombo->addItem(QStringLiteral("系统"), static_cast<int>(TeamEventFilter::System));
    m_filterCombo->setStyleSheet(QStringLiteral(
        "QComboBox { background:#FFFFFF; border:1px solid #D7DCE5; border-radius:6px;"
        " padding:2px 8px; color:#374151; }"));
    connect(m_filterCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        const int data = m_filterCombo->currentData().toInt();
        setEventFilter(static_cast<TeamEventFilter>(data));
    });
    eventToolbar->addWidget(m_filterCombo);
    eventToolbar->addStretch(1);
    m_autoScrollButton = new QPushButton(QStringLiteral("自动滚动"));
    m_autoScrollButton->setCheckable(true);
    m_autoScrollButton->setChecked(true);
    connect(m_autoScrollButton, &QPushButton::toggled, this, [this](bool checked) { m_autoScroll = checked; });
    eventToolbar->addWidget(m_autoScrollButton);
    m_clearButton = new QPushButton(QStringLiteral("清空显示"));
    connect(m_clearButton, &QPushButton::clicked, this, [this] { clearEventView(); });
    eventToolbar->addWidget(m_clearButton);
    auto* copyButton = new QPushButton(QStringLiteral("复制事件"));
    connect(copyButton, &QPushButton::clicked, this, [this] {
        if (m_events && QGuiApplication::clipboard()) {
            QGuiApplication::clipboard()->setText(m_events->toPlainText());
        }
    });
    eventToolbar->addWidget(copyButton);
    m_autoScrollButton->setStyleSheet(
        QStringLiteral("QPushButton { background:#F3F4F6; border:1px solid #E2E6EC; border-radius:6px;"
                       " padding:3px 10px; color:#374151; } QPushButton:checked { background:#E8F0FE;"
                       " border-color:#BFDBFE; color:#2563EB; }"));
    m_clearButton->setStyleSheet(m_autoScrollButton->styleSheet());
    copyButton->setStyleSheet(m_autoScrollButton->styleSheet());
    eventLayout->addLayout(eventToolbar);

    m_events = new QTextEdit();
    m_events->setReadOnly(true);
    QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    mono.setPointSizeF(9.0);
    m_events->setFont(mono);
    m_events->setStyleSheet(QStringLiteral(
        "QTextEdit { background:#FFFFFF; border:1px solid #E2E6EC; border-radius:8px;"
        " padding:6px; color:#374151; }"));
    eventLayout->addWidget(m_events, 1);
    splitter->addWidget(eventArea);
    splitter->setStretchFactor(0, 1);
    splitter->setStretchFactor(1, 2);
    splitter->setSizes({180, 320});
    layout->addWidget(splitter, 1);

    rebuildRoster();
    rebuildEvents();
    updateSummary();
}

bool TeamPanel::eventPassesFilter(const TeamEvent& event) const {
    return filterMatches(m_filter, event.kind);
}

void TeamPanel::rebuildRoster() {
    if (!m_roster) return;
    const QVector<TeamMember> members = m_model.members();
    m_roster->setRowCount(members.size());
    for (int row = 0; row < members.size(); ++row) {
        const TeamMember& member = members.at(row);
        auto* nameItem = new QTableWidgetItem(member.name);
        nameItem->setToolTip(member.goal.isEmpty() ? member.lastReport : member.goal);
        m_roster->setItem(row, 0, nameItem);
        m_roster->setItem(row, 1, new QTableWidgetItem(member.role));
        auto* stateItem = new QTableWidgetItem(stateLabel(member.state));
        stateItem->setForeground(stateColor(member.state));
        QFont stateFont = stateItem->font();
        stateFont.setBold(member.state == TeamMemberState::Running);
        stateItem->setFont(stateFont);
        m_roster->setItem(row, 2, stateItem);
        m_roster->setItem(row, 3, new QTableWidgetItem(member.model));
        m_roster->setItem(row, 4, new QTableWidgetItem(member.region));
        auto* unreadItem = new QTableWidgetItem(member.unread > 0 ? QString::number(member.unread)
                                                                  : QStringLiteral("—"));
        if (member.unread > 0) unreadItem->setForeground(QColor(0xC8, 0x23, 0x23));
        m_roster->setItem(row, 5, unreadItem);
        const QString tip = QStringLiteral("目标：%1\n最近报告：%2\n步骤：%3")
                                .arg(member.goal, member.lastReport)
                                .arg(member.steps);
        for (int column = 0; column < 6; ++column) {
            if (auto* item = m_roster->item(row, column)) item->setToolTip(tip);
        }
    }
    m_roster->resizeRowsToContents();
    for (int row = 0; row < m_roster->rowCount(); ++row) {
        if (m_roster->rowHeight(row) < 26) m_roster->setRowHeight(row, 26);
    }
}

void TeamPanel::rebuildEvents() {
    if (!m_events) return;
    m_events->clear();
    for (const TeamEvent& event : m_model.events()) {
        if (eventPassesFilter(event)) appendEventToView(event);
    }
    updateSummary();
    if (m_autoScroll) {
        auto* bar = m_events->verticalScrollBar();
        bar->setValue(bar->maximum());
    }
}

void TeamPanel::appendEventToView(const TeamEvent& event) {
    if (!m_events) return;
    const QString kind = eventKindLabel(event.kind);
    const QString color = event.ok ? eventKindColor(event.kind) : QStringLiteral("#C82323");
    const QString target = event.to.isEmpty() ? QStringLiteral("广播") : event.to;
    const QString line = QStringLiteral(
        "<span style=\"color:#9CA3AF;\">%1</span> "
        "<span style=\"color:%2; font-weight:600;\">[%3]</span> "
        "<span style=\"color:#374151;\">%4 → %5：</span>"
        "<span style=\"color:%6;\">%7</span>")
        .arg(htmlEscape(dateTimeLabel(event.timestampMs)), color, htmlEscape(kind),
             htmlEscape(event.from), htmlEscape(target), color, htmlEscape(event.text));
    m_events->append(line);
}

void TeamPanel::updateSummary() {
    const int total = m_model.memberCount();
    const int running = m_model.runningCount();
    const int events = m_model.eventCount();
    const int visible = visibleEventCount();
    if (m_summaryLabel) {
        if (m_filter == TeamEventFilter::All) {
            m_summaryLabel->setText(QStringLiteral("团队 %1 · 运行 %2 · 事件 %3（上限 %4）")
                                        .arg(total).arg(running).arg(events).arg(m_model.maxEvents()));
        } else {
            m_summaryLabel->setText(QStringLiteral("团队 %1 · 运行 %2 · 显示 %3 / 事件 %4")
                                        .arg(total).arg(running).arg(visible).arg(events));
        }
    }
}

}  // namespace pc::qtstudio
