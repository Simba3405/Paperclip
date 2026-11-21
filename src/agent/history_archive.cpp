#include "paperclip/agent/history_archive.h"

#include <algorithm>
#include <sqlite3.h>

namespace pc {
namespace {

struct Statement {
    sqlite3_stmt* handle = nullptr;
    ~Statement() { sqlite3_finalize(handle); }
    Statement() = default;
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
};

int bindText(sqlite3_stmt* stmt, int index, const std::string& text) {
    return sqlite3_bind_text64(stmt, index, text.data(), text.size(), SQLITE_TRANSIENT, SQLITE_UTF8);
}

std::string columnText(sqlite3_stmt* stmt, int index) {
    const auto* text = sqlite3_column_text(stmt, index);
    return text ? std::string(reinterpret_cast<const char*>(text), sqlite3_column_bytes(stmt, index))
                : std::string();
}

HistoryRecord extract(sqlite3_stmt* stmt) {
    return {sqlite3_column_int64(stmt, 0), columnText(stmt, 1), columnText(stmt, 2)};
}

}  // namespace

struct HistoryArchive::Impl {
    sqlite3* db = nullptr;
    ~Impl() { sqlite3_close(db); }
};

HistoryArchive::HistoryArchive() = default;
HistoryArchive::~HistoryArchive() = default;

bool HistoryArchive::open(const std::filesystem::path& path) {
    error_.clear();
    impl_.reset();
    if (path.empty()) {
        error_ = "Archive path is empty";
        return false;
    }
    auto candidate = std::make_unique<Impl>();
    const std::string filename = path.u8string();
    if (sqlite3_open_v2(filename.c_str(), &candidate->db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
        error_ = candidate->db ? sqlite3_errmsg(candidate->db) : "Cannot open archive database";
        return false;
    }
    sqlite3_busy_timeout(candidate->db, 1500);
    const char* schema =
        "BEGIN IMMEDIATE;"
        "CREATE TABLE IF NOT EXISTS run_checkpoint("
        "id INTEGER PRIMARY KEY, goal TEXT NOT NULL, state TEXT NOT NULL, "
        "step INTEGER NOT NULL DEFAULT 0, tool TEXT NOT NULL DEFAULT '');"
        "CREATE TABLE IF NOT EXISTS archive_entry("
        "id INTEGER PRIMARY KEY, role TEXT NOT NULL, body TEXT NOT NULL);"
        "CREATE VIRTUAL TABLE IF NOT EXISTS archive_index USING fts5("
        "body, content='archive_entry', content_rowid='id', tokenize='trigram');"
        "CREATE TRIGGER IF NOT EXISTS archive_insert AFTER INSERT ON archive_entry BEGIN "
        "INSERT INTO archive_index(rowid,body) VALUES (new.id,new.body); END;"
        "COMMIT;";
    if (sqlite3_exec(candidate->db, schema, nullptr, nullptr, nullptr) != SQLITE_OK) {
        error_ = sqlite3_errmsg(candidate->db);
        return false;
    }
    impl_ = std::move(candidate);
    return true;
}

int64_t HistoryArchive::beginRun(const std::string& goal) {
    error_.clear();
    if (!impl_) { error_ = "Archive is not open"; return 0; }
    auto* db = impl_->db;
    Statement insert;
    if (sqlite3_prepare_v2(db, "INSERT INTO run_checkpoint(goal,state) VALUES(?1,'running')",
                           -1, &insert.handle, nullptr) != SQLITE_OK ||
        bindText(insert.handle, 1, goal) != SQLITE_OK || sqlite3_step(insert.handle) != SQLITE_DONE) {
        error_ = sqlite3_errmsg(db);
        return 0;
    }
    return sqlite3_last_insert_rowid(db);
}

bool HistoryArchive::updateRun(int64_t id, const std::string& state, int step, const std::string& tool) {
    error_.clear();
    if (!impl_) { error_ = "Archive is not open"; return false; }
    auto* db = impl_->db;
    Statement update;
    if (sqlite3_prepare_v2(db, "UPDATE run_checkpoint SET state=?1,step=?2,tool=?3 WHERE id=?4",
                           -1, &update.handle, nullptr) != SQLITE_OK ||
        bindText(update.handle, 1, state) != SQLITE_OK ||
        sqlite3_bind_int(update.handle, 2, step) != SQLITE_OK ||
        bindText(update.handle, 3, tool) != SQLITE_OK ||
        sqlite3_bind_int64(update.handle, 4, id) != SQLITE_OK ||
        sqlite3_step(update.handle) != SQLITE_DONE) {
        error_ = sqlite3_errmsg(db);
        return false;
    }
    if (sqlite3_changes(db) != 1) { error_ = "Run checkpoint not found"; return false; }
    return true;
}

bool HistoryArchive::inspectRun(const std::filesystem::path& path, int64_t id,
                                RunCheckpoint& checkpoint, std::string& error) {
    checkpoint = {};
    error.clear();
    Impl reader;
    if (path.empty() || id < 0) { error = "Invalid checkpoint path or ID"; return false; }
    if (sqlite3_open_v2(path.u8string().c_str(), &reader.db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        error = reader.db ? sqlite3_errmsg(reader.db) : "Cannot open archive database";
        return false;
    }
    sqlite3_busy_timeout(reader.db, 1500);
    Statement query;
    const char* sql = id == 0
        ? "SELECT id,goal,state,step,tool FROM run_checkpoint ORDER BY id DESC LIMIT 1"
        : "SELECT id,goal,state,step,tool FROM run_checkpoint WHERE id=?1";
    if (sqlite3_prepare_v2(reader.db, sql, -1, &query.handle, nullptr) != SQLITE_OK ||
        (id != 0 && sqlite3_bind_int64(query.handle, 1, id) != SQLITE_OK)) {
        error = sqlite3_errmsg(reader.db);
        return false;
    }
    const int rc = sqlite3_step(query.handle);
    if (rc != SQLITE_ROW) {
        error = rc == SQLITE_DONE ? "Run checkpoint not found" : sqlite3_errmsg(reader.db);
        return false;
    }
    checkpoint = {sqlite3_column_int64(query.handle, 0), columnText(query.handle, 1),
                  columnText(query.handle, 2), sqlite3_column_int(query.handle, 3),
                  columnText(query.handle, 4)};
    return true;
}

bool HistoryArchive::append(const std::vector<HistoryRecord>& records) {
    error_.clear();
    if (!impl_) { error_ = "Archive is not open"; return false; }
    if (records.empty()) return true;
    auto* db = impl_->db;
    if (sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) {
        error_ = sqlite3_errmsg(db);
        return false;
    }
    Statement insert;
    bool ok = sqlite3_prepare_v2(db, "INSERT INTO archive_entry(role,body) VALUES(?1,?2)",
                                 -1, &insert.handle, nullptr) == SQLITE_OK;
    for (const auto& record : records) {
        if (!ok) break;
        ok = bindText(insert.handle, 1, record.role) == SQLITE_OK &&
             bindText(insert.handle, 2, record.text) == SQLITE_OK &&
             sqlite3_step(insert.handle) == SQLITE_DONE;
        if (ok) sqlite3_reset(insert.handle);
    }
    if (ok) ok = sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK;
    if (!ok) {
        error_ = sqlite3_errmsg(db);
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    return ok;
}

bool HistoryArchive::read(int64_t id, HistoryRecord& record) {
    error_.clear();
    record = {};
    if (!impl_) { error_ = "Archive is not open"; return false; }
    auto* db = impl_->db;
    Statement query;
    if (sqlite3_prepare_v2(db, "SELECT id,role,body FROM archive_entry WHERE id=?1",
                           -1, &query.handle, nullptr) != SQLITE_OK ||
        sqlite3_bind_int64(query.handle, 1, id) != SQLITE_OK) {
        error_ = sqlite3_errmsg(db);
        return false;
    }
    const int rc = sqlite3_step(query.handle);
    if (rc != SQLITE_ROW) {
        if (rc != SQLITE_DONE) error_ = sqlite3_errmsg(db);
        return false;
    }
    record = extract(query.handle);
    return true;
}

std::vector<HistoryRecord> HistoryArchive::search(const std::string& literal, int limit) {
    error_.clear();
    if (!impl_) { error_ = "Archive is not open"; return {}; }
    if (literal.size() > 256 || literal.find('\0') != std::string::npos || limit < 1) {
        error_ = "Invalid archive search bounds";
        return {};
    }
    int chars = 0;
    std::string phrase = "\"";
    for (unsigned char c : literal) {
        if ((c & 0xc0) != 0x80) ++chars;
        if (c == '"') phrase += '"';
        phrase += static_cast<char>(c);
    }
    if (chars < 3) { error_ = "Search requires at least three characters"; return {}; }
    phrase += '"';
    auto* db = impl_->db;
    Statement query;
    const char* sql = "SELECT rowid,(SELECT role FROM archive_entry WHERE id=archive_index.rowid),"
                      "substr(snippet(archive_index,0,'','','...',40),1,512) "
                      "FROM archive_index WHERE archive_index MATCH ?1 ORDER BY rowid DESC LIMIT ?2";
    if (sqlite3_prepare_v2(db, sql, -1, &query.handle, nullptr) != SQLITE_OK ||
        bindText(query.handle, 1, phrase) != SQLITE_OK ||
        sqlite3_bind_int(query.handle, 2, std::min(20, limit)) != SQLITE_OK) {
        error_ = sqlite3_errmsg(db);
        return {};
    }
    std::vector<HistoryRecord> result;
    int rc;
    while ((rc = sqlite3_step(query.handle)) == SQLITE_ROW) result.push_back(extract(query.handle));
    if (rc != SQLITE_DONE) {
        error_ = sqlite3_errmsg(db);
        return {};
    }
    return result;
}

}  // namespace pc
