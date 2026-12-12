// paperclip/src/qt_studio/session_panel.h
//
// Standalone Qt6 Widgets session list + persistence layer for the Paperclip
// Qt frontend. It is a Widgets-native port of the legacy Studio session model
// (src/studio/studio_chat.cpp: studioChatRefreshSessions / studioChatSaveSession /
// studioChatNewSession / loadSessionView / studioChatDeleteSession) and keeps
// the legacy on-disk schema:
//
//   UserData/sessions/<id>.json
//     {
//       "id": "s_YYYYMMDD_HHMMSS", "title": "...", "createdMs": 1794...,
//       "tokens": 1284,
//       "usage": { "prompt": 1030, "completion": 254, "requests": 3,
//                  "lastLatencyMs": 120.0 },
//       "messages": [ { "role": "user", "text": "...", "ts": 1794...,
//                       "tool"/"args"/"observation"/"ok"/"durationMs"/"step"/
//                       "toolArgs"/"dataJson" ... } ],
//       "steps": 5, "toolCalls": 2, "summary": "..."   // optional
//     }
//
// Compatibility rules (important):
//   * Documents are treated as opaque JSON: the store only ever touches the
//     keys it owns ("title" on rename, and the fields of a newly created
//     document). Unknown top-level keys, unknown message fields and their
//     values are preserved verbatim on load/save round-trips.
//   * File writes are atomic (QSaveFile: temp file + commit/rename), so a crash
//     never truncates an existing session.
//   * Listing is read-only. Unlike the legacy UI, empty sessions are NOT
//     silently deleted on refresh; they are shown with an "空会话" badge and
//     only disappear when the user explicitly deletes them.
//   * Constructing a SessionStore/SessionPanel never touches a real directory;
//     sessionsDirectory is empty by default and no file access happens until
//     the host calls setSessionsDirectory() and a reload/list happens.
//
// No Q_OBJECT / AUTOMOC: host hooks are std::function callbacks. Links with
// Qt6::Widgets only (Core/Gui transitive). No CMake or Qt main changes needed.
#pragma once

#include <QJsonObject>
#include <QString>
#include <QVector>
#include <QWidget>

#include <functional>

class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;

namespace pc::qtstudio {

// Metadata shown in the session list. Mirrors legacy SessionMeta plus a few
// read-only counters used for the subtitle/tooltip.
struct SessionInfo {
    QString id;
    QString title;
    qint64 createdMs = 0;
    int tokens = 0;
    int messageCount = 0;
    QString filePath;
    bool hasMessages = false;
};

// ---------------------------------------------------------------------------
// SessionStore
//
// Constructor contract:
//   explicit SessionStore(QString directory = QString());
//     * empty directory => "not configured": list() returns empty, load/save/
//       create/rename/remove all fail with a clear error and touch nothing;
//     * setDirectory() does not create or scan anything by itself.
//   QString create(title, error)
//     * writes a minimal legacy-compatible document atomically; id format is
//       s_YYYYMMDD_HHMMSS with a -N suffix if two sessions are created in the
//       same second; returns the new id, empty string on failure.
//   QJsonObject load(id, error) const      — raw document, parse errors reported.
//   bool save(id, document, error)         — atomic, verbatim (except optional
//                                            id insertion is NOT performed).
//   bool rename(id, title, error)          — loads raw, sets only "title",
//                                            atomic save; unknown data survives.
//   bool remove(id, error)                 — explicit delete of <id>.json only.
//   QVector<SessionInfo> list(error) const — *.json files, sorted newest first;
//                                            malformed files are skipped with the
//                                            first parse error reported.
//   pathFor(id) / isSafeSessionId(id)      — path helpers, no file access.
// ---------------------------------------------------------------------------
class SessionStore {
public:
    explicit SessionStore(QString directory = QString());

    void setDirectory(const QString& directory);
    QString directory() const;

    QVector<SessionInfo> list(QString* error = nullptr) const;
    bool exists(const QString& id) const;

    QJsonObject load(const QString& id, QString* error = nullptr) const;
    bool save(const QString& id, const QJsonObject& document, QString* error = nullptr);

    QString create(const QString& title, QString* error = nullptr);
    bool rename(const QString& id, const QString& title, QString* error = nullptr);
    bool remove(const QString& id, QString* error = nullptr);

    QString pathFor(const QString& id) const;
    static bool isSafeSessionId(const QString& id);

private:
    QString m_directory;
};

// ---------------------------------------------------------------------------
// SessionPanel
//
// Constructor contract:
//   explicit SessionPanel(QWidget* parent = nullptr);
//     * panel starts unconfigured (no disk access); call
//       setSessionsDirectory(UserData/sessions) to show a real workspace;
//     * setCurrentSessionId()/setRunningSessionId() only change row subtitles
//       ("当前会话"/"运行中"/"已保存" + tokens) and may be called before/after
//       reload();
//     * setOpenCallback(fn) receives the id on double-click/Enter/「打开」 for
//       both existing and freshly created sessions; the panel itself does not
//       load the transcript — the host keeps control of the chat view;
//     * setSessionsChangedCallback(fn) fires after create/rename/delete so the
//       host can refresh title bars or other views;
//     * openSession(id) is the programmatic open path (also calls the callback).
//   New/rename/delete are explicit user actions; the panel never saves or
//   rewrites a session on its own. All disk writes go through SessionStore.
// ---------------------------------------------------------------------------
class SessionPanel final : public QWidget {
public:
    explicit SessionPanel(QWidget* parent = nullptr);
    ~SessionPanel() override;

    void setSessionsDirectory(const QString& directory);
    QString sessionsDirectory() const;
    void reload();

    void setCurrentSessionId(const QString& id);
    QString currentSessionId() const;
    void setRunningSessionId(const QString& id);

    void openSession(const QString& id);

    void setOpenCallback(std::function<void(const QString& id)> callback);
    void setSessionsChangedCallback(std::function<void()> callback);

    // Read-only access for hosts that need the raw document (chat view load).
    SessionStore& store();
    const SessionStore& store() const;

    int visibleSessionCount() const;

private:
    void buildUi();
    void refreshList();
    void updateButtonStates();
    void openSelected();
    void createSession();
    void renameSelected();
    void deleteSelected();
    QString selectedSessionId() const;
    QString subtitleFor(const SessionInfo& info) const;
    void updateRowTexts();
    void onFilterChanged();
    void notifyChanged();

    SessionStore m_store;
    QString m_currentSessionId;
    QString m_runningSessionId;
    QLabel* m_headerLabel = nullptr;
    QPushButton* m_newButton = nullptr;
    QPushButton* m_openButton = nullptr;
    QPushButton* m_renameButton = nullptr;
    QPushButton* m_deleteButton = nullptr;
    QPushButton* m_refreshButton = nullptr;
    QLineEdit* m_filterEdit = nullptr;
    QLabel* m_emptyLabel = nullptr;
    QListWidget* m_list = nullptr;
    QVector<SessionInfo> m_sessions;
    std::function<void(const QString&)> m_openCallback;
    std::function<void()> m_changedCallback;
};

}  // namespace pc::qtstudio
