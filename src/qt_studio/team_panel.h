// paperclip/src/qt_studio/team_panel.h
//
// Independent Qt6 Widgets views for the Paperclip Qt frontend:
//   1. PluginPanel / SafePluginCatalog — a *read-only* plugin manager view for
//      the standard benign built-in plugins. It parses only `plugin.json`
//      manifests (never loads plugin code, never enables/disables, installs,
//      launches agents or executes tools), excludes test fixtures, MCP/external
//      program plugins and security/recon toolboxes, and reports what was
//      hidden. The Qt view keeps its own state; it never writes config.json or
//      environment variables and never touches the runtime PluginManager.
//   2. TeamPanel / TeamModel — a team status + event view fed by the host. The
//      panel displays the roster (state/role/model/region/unread/goal/report)
//      and a bounded event stream (AgentBus messages, tool calls, board/status
//      updates). It performs no actions on the real team: no spawn, no send, no
//      stop, no bus mutation. "清空显示" clears only the in-memory view ring.
//
// Legacy parity references:
//   * plugins panel: src/studio/studio_plugins.cpp:studioDrawPluginsContent
//     (metadata/capabilities/skills/agent presets; the Qt port intentionally
//     drops enable/install/reload/launch actions)
//   * team panel:   src/studio/studio_team.cpp:drawTeamPanel / drawAgentListRows
//     (roster state dot + role/info, bus timeline, board/VLM sections; the Qt
//     port exposes roster + unified event stream and leaves VLM/board filtering
//     to the host event kinds)
//
// No Q_OBJECT / AUTOMOC and no Qt main or CMake changes required. These widgets
// only depend on Qt6::Widgets. Hosts must feed TeamModel on the GUI thread (or
// marshal themselves); the model itself is a plain container.
#pragma once

#include <QHash>
#include <QString>
#include <QStringList>
#include <QVector>
#include <QWidget>

#include <functional>

class QComboBox;
class QLabel;
class QTextEdit;
class QPushButton;
class QTableWidget;

namespace pc::qtstudio {

// ---------------------------------------------------------------------------
// Plugin view (read-only)
// ---------------------------------------------------------------------------

struct PluginEntry {
    QString id;
    QString name;
    QString version;
    QString description;
    QString author;
    QString directory;
    QStringList capabilities;
    int skillCount = 0;
    int toolCount = 0;
    int agentCount = 0;
    int integrationCount = 0;
    bool allowShell = false;
    bool allowFileWrite = false;
    bool hasMcp = false;
    // Persisted enable/disable is allowed only for benign installed plugins:
    // no MCP/external program, no integration scripts and no offensive/security
    // capabilities (see PluginToggleStore / catalog policy).
    bool toggleAllowed = false;
    QString toggleBlockedReason;
    QStringList safetyNotes;   // human-readable "metadata only" notes
};

struct PluginCatalogSummary {
    int total = 0;        // manifests found
    int visible = 0;      // benign standard plugins shown
    int hidden = 0;       // filtered out by policy
    int invalid = 0;      // unreadable / malformed manifests
    QStringList hiddenReasons;
};

// Catalog over a plugins directory (e.g. <repo>/plugins). Only plugin.json is
// read; no plugin code is opened or executed. A default-constructed catalog is
// unconfigured and performs no disk access until setPluginsRoot()+reload().
class SafePluginCatalog {
public:
    explicit SafePluginCatalog(QString pluginsRoot = QString());

    void setPluginsRoot(const QString& root);
    QString pluginsRoot() const;
    void reload();

    QVector<PluginEntry> plugins() const;
    PluginCatalogSummary summary() const;

    // Policy: reject test fixtures, MCP/external-program plugins, plugins that
    // advertise security/recon capabilities, and malformed manifests. Everything
    // else (standard built-in helpers) is listed read-only.
    static bool policyAllows(const QString& directory, const QString& id,
                             const QStringList& capabilities, bool hasMcp,
                             QString* reason = nullptr);

private:
    struct State {
        QString root;
        QVector<PluginEntry> plugins;
        PluginCatalogSummary summary;
    };
    State m_state;
};

// Persists safe plugin enable flags through the *existing* v2 config.json
// `options` map: key "plugin.<id>.enabled" with v1 option values "1"/"0".
// The whole document is round-tripped with QJsonObject so unknown sections,
// providers, tiers, MCP servers, secrets, comments-as-data etc. are preserved;
// writes are atomic (QSaveFile) and a malformed file is never overwritten.
// Only benign installed plugins (no MCP, no integrations, no offensive/security
// capabilities) may be flipped by PluginPanel; the store itself is neutral.
// A default-constructed store is unconfigured and performs no disk access.
class PluginToggleStore {
public:
    explicit PluginToggleStore(QString configJsonPath = QString());

    void setConfigPath(const QString& path);
    QString configPath() const;
    bool reload(QString* error = nullptr);
    bool isEnabled(const QString& pluginId, bool fallback = true) const;
    bool setEnabled(const QString& pluginId, bool enabled, QString* error = nullptr);
    QString lastError() const;

    // v1 option key used inside config.json "options".
    static QString optionKey(const QString& pluginId);

private:
    QString m_path;
    QHash<QString, bool> m_states;
    QString m_lastError;
};

class PluginPanel final : public QWidget {
public:
    explicit PluginPanel(QWidget* parent = nullptr);
    ~PluginPanel() override;

    void setPluginsRoot(const QString& root);
    QString pluginsRoot() const;
    // Optional config.json used for persisted enable flags. Empty = unconfigured:
    // toggles stay disabled (no disk access).
    void setConfigPath(const QString& configJsonPath);
    QString configPath() const;
    void reload();
    int visiblePluginCount() const;
    int toggleAllowedCount() const;
    PluginCatalogSummary summary() const;
    QVector<PluginEntry> plugins() const;
    PluginToggleStore& toggleStore();
    const PluginToggleStore& toggleStore() const;
    QString lastToggleError() const;
    // Called after a toggle is persisted (host may apply to the runtime plugin
    // manager without any external command execution in this widget). The host
    // is responsible for reloading/applying the plugin manager itself.
    void setToggleCallback(std::function<void(const QString& id, bool enabled)> callback);

private:
    void buildUi();
    void rebuildCards();
    bool applyToggle(const QString& id, bool enabled);
    SafePluginCatalog m_catalog;
    PluginToggleStore m_toggles;
    std::function<void(const QString&, bool)> m_toggleCallback;
    QLabel* m_headerLabel = nullptr;
    QLabel* m_summaryLabel = nullptr;
    QLabel* m_emptyLabel = nullptr;
    QLabel* m_toggleErrorLabel = nullptr;
    QPushButton* m_refreshButton = nullptr;
    QWidget* m_cardHost = nullptr;
    QVector<QWidget*> m_cards;
};

// ---------------------------------------------------------------------------
// Team status + event view
// ---------------------------------------------------------------------------

enum class TeamMemberState { Idle, Running, Waiting, Done, Failed };

enum class TeamEventKind { Message, Status, Tool, Board, System };

enum class TeamEventFilter { All, Message, Tool, Status, Board, System };

struct TeamMember {
    QString name;
    QString role;
    QString model;
    QString region;      // "全屏" / "x,y wxh"
    QString goal;
    QString lastReport;
    TeamMemberState state = TeamMemberState::Idle;
    int unread = 0;
    int steps = 0;
    bool busy = false;
};

struct TeamEvent {
    qint64 timestampMs = 0;
    QString from;
    QString to;          // empty = broadcast
    QString text;
    TeamEventKind kind = TeamEventKind::Message;
    bool ok = true;
};

// Bounded in-memory model. appendEvent() is O(1) amortised and drops the
// oldest entries beyond maxEvents(). No team/engine calls are made.
class TeamModel {
public:
    void setMembers(const QVector<TeamMember>& members);
    void upsertMember(const TeamMember& member);
    QVector<TeamMember> members() const;
    int memberCount() const;
    int runningCount() const;

    void setEvents(const QVector<TeamEvent>& events);
    void appendEvent(const TeamEvent& event);
    QVector<TeamEvent> events() const;
    int eventCount() const;
    void clearEvents();
    void setMaxEvents(int maxEvents);
    int maxEvents() const;

private:
    QVector<TeamMember> m_members;
    QVector<TeamEvent> m_events;
    int m_maxEvents = 500;
};

class TeamPanel final : public QWidget {
public:
    explicit TeamPanel(QWidget* parent = nullptr);
    ~TeamPanel() override;

    TeamModel& model();
    const TeamModel& model() const;

    void setMembers(const QVector<TeamMember>& members);
    void upsertMember(const TeamMember& member);
    void setEvents(const QVector<TeamEvent>& events);
    void appendEvent(const TeamEvent& event);
    void refresh();
    void setEventFilter(TeamEventFilter filter);
    TeamEventFilter eventFilter() const;
    void setAutoScroll(bool enabled);
    bool autoScroll() const;
    void clearEventView();
    int visibleMemberCount() const;
    int visibleEventCount() const;

private:
    void buildUi();
    void rebuildRoster();
    void rebuildEvents();
    void appendEventToView(const TeamEvent& event);
    void updateSummary();
    bool eventPassesFilter(const TeamEvent& event) const;

    TeamModel m_model;
    TeamEventFilter m_filter = TeamEventFilter::All;
    bool m_autoScroll = true;
    QLabel* m_headerLabel = nullptr;
    QLabel* m_summaryLabel = nullptr;
    QComboBox* m_filterCombo = nullptr;
    QPushButton* m_autoScrollButton = nullptr;
    QPushButton* m_clearButton = nullptr;
    QPushButton* m_refreshButton = nullptr;
    QTableWidget* m_roster = nullptr;
    QTextEdit* m_events = nullptr;
};

}  // namespace pc::qtstudio
