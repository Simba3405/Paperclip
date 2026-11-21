// paperclip/src/vision/memory.cpp
// Local persistence (SQLite) for grounding hints and recorded macros.
//
// Design notes
//  - One connection, opened with SQLITE_OPEN_FULLMUTEX as a safety net; the real
//    serialization point is impl_->mutex, taken by every public method.
//  - Statements are prepared per call (short lived, no cross-thread reuse), which
//    keeps the code simple and safe; the hot path (lookup) is a single index scan.
//  - Grounding rows keep *window relative* bounds (screenBounds - window origin)
//    so a hint survives window moves / resolution changes.
//  - Macro JSON is produced with nlohmann/json (already a pc_core dependency).
//    Parsing is done through parse(..., allow_exceptions=false) so malformed rows
//    never throw (the build sets JSON_NOEXCEPTION, where throw would abort).

#include "paperclip/vision/memory.h"

#include <sqlite3.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include "json.hpp"
#include "paperclip/core/log.h"
#include "paperclip/core/util.h"

namespace pc {

namespace {

constexpr const char* kTag = "memory";

// ---------------------------------------------------------------------------
// Thin sqlite helpers (RAII statement, small bind/column wrappers)
// ---------------------------------------------------------------------------
struct Stmt {
    sqlite3_stmt* st = nullptr;
    ~Stmt() {
        if (st) sqlite3_finalize(st);
    }
    Stmt() = default;
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;

    bool prepare(sqlite3* db, const char* sql) {
        if (!db || !sql) return false;
        return sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK;
    }
};

void bindText(sqlite3_stmt* st, int idx, const std::string& value) {
    sqlite3_bind_text(st, idx, value.c_str(), (int)value.size(), SQLITE_TRANSIENT);
}

void bindI64(sqlite3_stmt* st, int idx, int64_t value) {
    sqlite3_bind_int64(st, idx, (sqlite3_int64)value);
}

void bindNullInt(sqlite3_stmt* st, int idx, bool null, int value) {
    if (null) {
        sqlite3_bind_null(st, idx);
    } else {
        sqlite3_bind_int(st, idx, value);
    }
}

int colInt(sqlite3_stmt* st, int idx) { return sqlite3_column_int(st, idx); }

int64_t colI64(sqlite3_stmt* st, int idx) { return (int64_t)sqlite3_column_int64(st, idx); }

std::string colText(sqlite3_stmt* st, int idx) {
    const unsigned char* p = sqlite3_column_text(st, idx);
    if (!p) return std::string();
    const int n = sqlite3_column_bytes(st, idx);
    return std::string(reinterpret_cast<const char*>(p), (size_t)(n > 0 ? n : 0));
}

bool execSql(sqlite3* db, const char* sql) {
    char* err = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        PC_LOGE(kTag, "sql failed (rc=%d): %s", rc, err ? err : sqlite3_errmsg(db));
        if (err) sqlite3_free(err);
        return false;
    }
    return true;
}

bool createSchema(sqlite3* db) {
    // Bounds are stored relative to the owning window's top-left corner.
    static const char* kSchema =
        "CREATE TABLE IF NOT EXISTS grounding("
        "  app_context TEXT NOT NULL,"
        "  query TEXT NOT NULL,"
        "  element_text TEXT NOT NULL,"
        "  automation_id TEXT NOT NULL DEFAULT '',"
        "  role INT NOT NULL DEFAULT 0,"
        "  rel_x INT, rel_y INT, rel_w INT, rel_h INT,"
        "  appearance_hash INTEGER,"
        "  context_title TEXT,"
        "  successes INT DEFAULT 0,"
        "  failures INT DEFAULT 0,"
        "  last_used INTEGER,"
        "  PRIMARY KEY(app_context, query, element_text, automation_id, role));"
        "CREATE TABLE IF NOT EXISTS macros("
        "  name TEXT PRIMARY KEY,"
        "  app_context TEXT,"
        "  duration REAL,"
        "  created INTEGER,"
        "  json TEXT);"
        "CREATE TABLE IF NOT EXISTS macro_outcomes("
        "  name TEXT,"
        "  success INT,"
        "  duration REAL,"
        "  ts INTEGER);"
        "CREATE INDEX IF NOT EXISTS idx_grounding_lookup ON grounding(app_context, query);";
    return execSql(db, kSchema);
}

// App context convention (shared with the engine/resolver): "window title|process.exe".
std::string hintKey(const MemoryHint& h) {
    std::string key = h.elementText;
    key.push_back('\x1f');
    key += h.automationId;
    key.push_back('\x1f');
    key += std::to_string((int)h.role);
    return key;
}

// ---------------------------------------------------------------------------
// Macro JSON helpers (tolerant: any missing/wrong-typed field falls back)
// ---------------------------------------------------------------------------
using nlohmann::json;

std::string jString(const json& obj, const char* key, const std::string& fallback = std::string()) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
}

double jDouble(const json& obj, const char* key, double fallback = 0.0) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_number()) return fallback;
    return it->get<double>();
}

long long jInt(const json& obj, const char* key, long long fallback = 0) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_number()) return fallback;
    if (it->is_number_unsigned()) return (long long)it->get<unsigned long long>();
    if (it->is_number_integer()) return it->get<long long>();
    return (long long)it->get<double>();
}

uint64_t jU64(const json& obj, const char* key, uint64_t fallback = 0) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_number()) return fallback;
    if (it->is_number_unsigned()) return it->get<unsigned long long>();
    if (it->is_number_integer()) return (uint64_t)it->get<long long>();
    return (uint64_t)it->get<double>();
}

long long jArrayInt(const json& arr, size_t index, long long fallback = 0) {
    if (!arr.is_array() || index >= arr.size()) return fallback;
    const json& v = arr[index];
    if (!v.is_number()) return fallback;
    if (v.is_number_unsigned()) return (long long)v.get<unsigned long long>();
    if (v.is_number_integer()) return v.get<long long>();
    return (long long)v.get<double>();
}

}  // namespace

// ===========================================================================
// MemoryHint
// ===========================================================================
double MemoryHint::confidence() const {
    // Laplace smoothing: keep a never-seen entry at 0.5 instead of 0 or 1.
    return (successes + 1.0) / (successes + failures + 2.0);
}

// ===========================================================================
// Macro <-> JSON
// ===========================================================================
std::string Macro::toJson() const {
    json j;
    j["name"] = name;
    j["appContext"] = appContext;
    j["durationMs"] = durationMs;
    j["createdMs"] = createdMs;

    json evs = json::array();
    for (const MacroEvent& e : events) {
        json je;
        je["tMs"] = e.tMs;
        je["type"] = e.type;
        je["x"] = e.x;
        je["y"] = e.y;
        je["button"] = e.button;
        je["keyCode"] = e.keyCode;
        je["wheelDelta"] = e.wheelDelta;
        je["text"] = e.text;
        evs.push_back(std::move(je));
    }
    j["events"] = std::move(evs);

    json cps = json::array();
    for (const MacroCheckpoint& c : checkpoints) {
        json jc;
        jc["tMs"] = c.tMs;
        jc["name"] = c.name;
        jc["region"] = json::array({c.region.x, c.region.y, c.region.w, c.region.h});
        jc["expectedHash"] = c.expectedHash;
        cps.push_back(std::move(jc));
    }
    j["checkpoints"] = std::move(cps);

    // replace (not strict) so invalid UTF-8 in OCR/UIA text can never throw or
    // abort the process; the DB simply stores U+FFFD for the bad bytes.
    return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

Macro Macro::fromJson(const std::string& jsonText) {
    Macro macro;
    if (jsonText.empty()) return macro;

    // allow_exceptions=false -> a malformed document yields "discarded" instead
    // of throwing (nothing catches here: exceptions are not used in this code).
    json j = json::parse(jsonText, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        PC_LOGW(kTag, "fromJson: malformed macro json (%llu bytes)",
                (unsigned long long)jsonText.size());
        return macro;
    }

    macro.name = jString(j, "name");
    macro.appContext = jString(j, "appContext");
    macro.durationMs = jDouble(j, "durationMs", 0.0);
    macro.createdMs = jU64(j, "createdMs", 0);

    const auto evIt = j.find("events");
    if (evIt != j.end() && evIt->is_array()) {
        macro.events.reserve(evIt->size());
        for (const json& je : *evIt) {
            if (!je.is_object()) continue;
            MacroEvent e;
            e.tMs = jDouble(je, "tMs", 0.0);
            const long long type = jInt(je, "type", (long long)MacroEvent::MouseMove);
            if (type < (long long)MacroEvent::MouseMove || type > (long long)MacroEvent::TypeText)
                continue;  // unknown event type: drop it, keep the rest of the macro
            e.type = (int)type;
            e.x = (int)jInt(je, "x", 0);
            e.y = (int)jInt(je, "y", 0);
            e.button = (int)jInt(je, "button", 0);
            e.keyCode = (int)jInt(je, "keyCode", 0);
            e.wheelDelta = (int)jInt(je, "wheelDelta", 0);
            e.text = jString(je, "text");
            macro.events.push_back(std::move(e));
        }
    }

    const auto cpIt = j.find("checkpoints");
    if (cpIt != j.end() && cpIt->is_array()) {
        macro.checkpoints.reserve(cpIt->size());
        for (const json& jc : *cpIt) {
            if (!jc.is_object()) continue;
            MacroCheckpoint c;
            c.tMs = jDouble(jc, "tMs", 0.0);
            c.name = jString(jc, "name");
            const auto regionIt = jc.find("region");
            if (regionIt != jc.end() && regionIt->is_array() && regionIt->size() >= 4) {
                c.region = RectI((int)jArrayInt(*regionIt, 0), (int)jArrayInt(*regionIt, 1),
                                 (int)jArrayInt(*regionIt, 2), (int)jArrayInt(*regionIt, 3));
            }
            c.expectedHash = jU64(jc, "expectedHash", 0);
            macro.checkpoints.push_back(std::move(c));
        }
    }
    return macro;
}

// ===========================================================================
// Memory
// ===========================================================================
struct Memory::Impl {
    mutable std::mutex mutex;
    sqlite3* db = nullptr;
    std::string path;
};

Memory::Memory() : impl_(new Impl()) {}

Memory::~Memory() { shutdown(); }

bool Memory::initialize(const std::string& dbPath) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    ready_ = false;

    if (impl_->db) {
        sqlite3_close(impl_->db);
        impl_->db = nullptr;
    }
    if (dbPath.empty()) {
        PC_LOGE(kTag, "initialize: empty db path");
        return false;
    }

    // ":memory:" (tests) and "file:" URIs must not touch the filesystem first.
    const bool isMemory = (dbPath == ":memory:");
    const bool isUri = dbPath.rfind("file:", 0) == 0;
    if (!isMemory && !isUri) ensureParentDir(dbPath);

    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(
        dbPath.c_str(), &db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc != SQLITE_OK || !db) {
        PC_LOGE(kTag, "open %s failed (rc=%d): %s", dbPath.c_str(), rc,
                db ? sqlite3_errmsg(db) : "no handle");
        if (db) sqlite3_close(db);
        return false;
    }
    sqlite3_busy_timeout(db, 3000);

    if (!createSchema(db)) {
        sqlite3_close(db);
        return false;
    }

    impl_->db = db;
    impl_->path = dbPath;
    ready_ = true;
    PC_LOGI(kTag, "sqlite ready: %s", dbPath.c_str());
    return true;
}

void Memory::shutdown() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->db) {
        const int rc = sqlite3_close(impl_->db);
        if (rc != SQLITE_OK) PC_LOGW(kTag, "sqlite close rc=%d (%s)", rc, sqlite3_errmsg(impl_->db));
        impl_->db = nullptr;
    }
    impl_->path.clear();
    ready_ = false;
}

// ------------------------------------------------------------- grounding ---
void Memory::recordAttempt(const std::string& appContext, const std::string& query,
                           const Element& element, bool success, const RectI& windowBounds) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->db) return;

    // Bounds: prefer the desktop rect, fall back to image coords when the caller
    // never called Snapshot::reindex().
    RectI src = element.screenBounds;
    if (src.w <= 0 || src.h <= 0) src = element.bounds;
    const bool haveRect = src.w > 0 && src.h > 0;
    const RectI rel(src.x - windowBounds.x, src.y - windowBounds.y, src.w, src.h);

    static const char* kSql =
        "INSERT INTO grounding(app_context,query,element_text,automation_id,role,"
        "rel_x,rel_y,rel_w,rel_h,appearance_hash,context_title,successes,failures,last_used)"
        " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14)"
        " ON CONFLICT(app_context,query,element_text,automation_id,role) DO UPDATE SET"
        " successes=successes+?15, failures=failures+?16, last_used=?14,"
        " rel_x=?6, rel_y=?7, rel_w=?8, rel_h=?9,"
        " appearance_hash=?10, context_title=?11";

    Stmt s;
    if (!s.prepare(impl_->db, kSql)) {
        PC_LOGW(kTag, "recordAttempt prepare failed: %s", sqlite3_errmsg(impl_->db));
        return;
    }
    bindText(s.st, 1, appContext);
    bindText(s.st, 2, query);
    bindText(s.st, 3, element.text);
    bindText(s.st, 4, element.automationId);
    sqlite3_bind_int(s.st, 5, (int)element.role);
    bindNullInt(s.st, 6, !haveRect, rel.x);
    bindNullInt(s.st, 7, !haveRect, rel.y);
    bindNullInt(s.st, 8, !haveRect, rel.w);
    bindNullInt(s.st, 9, !haveRect, rel.h);
    bindI64(s.st, 10, (int64_t)element.appearanceHash);
    bindText(s.st, 11, element.context);
    sqlite3_bind_int(s.st, 12, success ? 1 : 0);
    sqlite3_bind_int(s.st, 13, success ? 0 : 1);
    bindI64(s.st, 14, (int64_t)wallClockMs());
    sqlite3_bind_int(s.st, 15, success ? 1 : 0);
    sqlite3_bind_int(s.st, 16, success ? 0 : 1);

    if (sqlite3_step(s.st) != SQLITE_DONE)
        PC_LOGW(kTag, "recordAttempt step failed: %s", sqlite3_errmsg(impl_->db));
}

std::vector<MemoryHint> Memory::lookup(const std::string& appContext, const std::string& query,
                                       int maxResults) const {
    std::vector<MemoryHint> out;
    if (maxResults <= 0 || query.empty()) return out;

    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->db) return out;

    static const char* kColumns =
        "element_text,automation_id,role,"
        "COALESCE(rel_x,0),COALESCE(rel_y,0),COALESCE(rel_w,0),COALESCE(rel_h,0),"
        "COALESCE(appearance_hash,0),COALESCE(successes,0),COALESCE(failures,0),"
        "COALESCE(last_used,0)";

    // Exact query first, then the looser "contains each other" pass. Both are
    // ordered by Laplace smoothed confidence and recency.
    static const char* kExactTail =
        " FROM grounding WHERE (app_context = ?1 OR ?1 = '') AND query = ?2"
        " ORDER BY (CAST(COALESCE(successes,0)+1 AS REAL)"
        " / (COALESCE(successes,0)+COALESCE(failures,0)+2)) DESC,"
        " COALESCE(last_used,0) DESC, COALESCE(successes,0) DESC LIMIT ?3";
    static const char* kFuzzyTail =
        " FROM grounding WHERE (app_context = ?1 OR ?1 = '') AND query <> ?2"
        " AND (query LIKE '%'||?2||'%' OR ?2 LIKE '%'||query||'%')"
        " ORDER BY (CAST(COALESCE(successes,0)+1 AS REAL)"
        " / (COALESCE(successes,0)+COALESCE(failures,0)+2)) DESC,"
        " COALESCE(last_used,0) DESC, COALESCE(successes,0) DESC LIMIT ?3";

    const std::string exactSql = std::string("SELECT ") + kColumns + kExactTail;
    const std::string fuzzySql = std::string("SELECT ") + kColumns + kFuzzyTail;

    std::unordered_set<std::string> seen;
    seen.reserve((size_t)maxResults * 2);

    auto runQuery = [&](const std::string& sql) {
        Stmt s;
        if (!s.prepare(impl_->db, sql.c_str())) {
            PC_LOGW(kTag, "lookup prepare failed: %s", sqlite3_errmsg(impl_->db));
            return;
        }
        bindText(s.st, 1, appContext);
        bindText(s.st, 2, query);
        sqlite3_bind_int(s.st, 3, maxResults);

        while ((int)out.size() < maxResults && sqlite3_step(s.st) == SQLITE_ROW) {
            MemoryHint h;
            h.elementId = -1;  // filled in by the resolver against the live snapshot
            h.elementText = colText(s.st, 0);
            h.automationId = colText(s.st, 1);
            const int role = colInt(s.st, 2);
            h.role = (role >= 0 && role <= (int)Role::Other) ? (Role)role : Role::Unknown;
            h.relBounds = RectI(colInt(s.st, 3), colInt(s.st, 4), colInt(s.st, 5), colInt(s.st, 6));
            h.appearanceHash = (uint64_t)colI64(s.st, 7);
            h.successes = colInt(s.st, 8);
            h.failures = colInt(s.st, 9);
            h.lastUsedMs = (double)colI64(s.st, 10);
            if (seen.insert(hintKey(h)).second) out.push_back(std::move(h));
        }
    };

    runQuery(exactSql);
    if ((int)out.size() < maxResults) runQuery(fuzzySql);
    return out;
}

void Memory::feedback(const std::string& appContext, const std::string& query,
                      const Element& element, bool success) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->db) return;

    // Deliberately does NOT touch rel_* of an existing row: feedback is about the
    // outcome, not about where the element was this time (recordAttempt does that).
    static const char* kSql =
        "INSERT INTO grounding(app_context,query,element_text,automation_id,role,"
        "successes,failures,last_used) VALUES(?1,?2,?3,?4,?5,?6,?7,?8)"
        " ON CONFLICT(app_context,query,element_text,automation_id,role) DO UPDATE SET"
        " successes=successes+?6, failures=failures+?7, last_used=?8";

    Stmt s;
    if (!s.prepare(impl_->db, kSql)) {
        PC_LOGW(kTag, "feedback prepare failed: %s", sqlite3_errmsg(impl_->db));
        return;
    }
    bindText(s.st, 1, appContext);
    bindText(s.st, 2, query);
    bindText(s.st, 3, element.text);
    bindText(s.st, 4, element.automationId);
    sqlite3_bind_int(s.st, 5, (int)element.role);
    sqlite3_bind_int(s.st, 6, success ? 1 : 0);
    sqlite3_bind_int(s.st, 7, success ? 0 : 1);
    bindI64(s.st, 8, (int64_t)wallClockMs());

    if (sqlite3_step(s.st) != SQLITE_DONE)
        PC_LOGW(kTag, "feedback step failed: %s", sqlite3_errmsg(impl_->db));
}

void Memory::clearGrounding(const std::string& appContext) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->db) return;

    if (appContext.empty()) {
        execSql(impl_->db, "DELETE FROM grounding");
        return;
    }
    Stmt s;
    if (!s.prepare(impl_->db, "DELETE FROM grounding WHERE app_context = ?1")) return;
    bindText(s.st, 1, appContext);
    if (sqlite3_step(s.st) != SQLITE_DONE)
        PC_LOGW(kTag, "clearGrounding step failed: %s", sqlite3_errmsg(impl_->db));
}

// ----------------------------------------------------------------- macros ---
void Memory::saveMacro(const Macro& macro) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->db) return;

    uint64_t created = macro.createdMs;
    if (created == 0) created = (uint64_t)wallClockMs();

    static const char* kSql =
        "INSERT INTO macros(name,app_context,duration,created,json) VALUES(?1,?2,?3,?4,?5)"
        " ON CONFLICT(name) DO UPDATE SET"
        " app_context=excluded.app_context, duration=excluded.duration,"
        " created=excluded.created, json=excluded.json";
    Stmt s;
    if (!s.prepare(impl_->db, kSql)) {
        PC_LOGW(kTag, "saveMacro prepare failed: %s", sqlite3_errmsg(impl_->db));
        return;
    }
    bindText(s.st, 1, macro.name);
    bindText(s.st, 2, macro.appContext);
    sqlite3_bind_double(s.st, 3, macro.durationMs);
    bindI64(s.st, 4, (int64_t)created);
    bindText(s.st, 5, macro.toJson());

    if (sqlite3_step(s.st) != SQLITE_DONE)
        PC_LOGW(kTag, "saveMacro step failed: %s", sqlite3_errmsg(impl_->db));
}

bool Memory::loadMacro(const std::string& name, Macro& out) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->db) return false;

    Stmt s;
    if (!s.prepare(impl_->db, "SELECT json FROM macros WHERE name = ?1")) return false;
    bindText(s.st, 1, name);
    if (sqlite3_step(s.st) != SQLITE_ROW) return false;

    out = Macro::fromJson(colText(s.st, 0));
    if (out.name.empty()) out.name = name;
    return true;
}

std::vector<std::string> Memory::listMacros() const {
    std::vector<std::string> names;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->db) return names;

    Stmt s;
    if (!s.prepare(impl_->db, "SELECT name FROM macros ORDER BY created DESC, name ASC"))
        return names;
    while (sqlite3_step(s.st) == SQLITE_ROW) names.push_back(colText(s.st, 0));
    return names;
}

void Memory::deleteMacro(const std::string& name) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->db) return;

    Stmt s;
    if (!s.prepare(impl_->db, "DELETE FROM macros WHERE name = ?1")) return;
    bindText(s.st, 1, name);
    if (sqlite3_step(s.st) != SQLITE_DONE)
        PC_LOGW(kTag, "deleteMacro step failed: %s", sqlite3_errmsg(impl_->db));
}

void Memory::recordMacroOutcome(const std::string& name, bool success, double durationMs) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->db) return;

    Stmt s;
    if (!s.prepare(impl_->db,
                   "INSERT INTO macro_outcomes(name,success,duration,ts) VALUES(?1,?2,?3,?4)"))
        return;
    bindText(s.st, 1, name);
    sqlite3_bind_int(s.st, 2, success ? 1 : 0);
    sqlite3_bind_double(s.st, 3, durationMs);
    bindI64(s.st, 4, (int64_t)wallClockMs());
    if (sqlite3_step(s.st) != SQLITE_DONE)
        PC_LOGW(kTag, "recordMacroOutcome step failed: %s", sqlite3_errmsg(impl_->db));
}

// ------------------------------------------------------------ stats/tools ---
std::string Memory::statsJson() const {
    int grounding = 0;
    int macros = 0;
    int64_t successes = 0;
    int64_t failures = 0;

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->db) {
            {
                Stmt s;
                if (s.prepare(impl_->db, "SELECT COUNT(*) FROM grounding") &&
                    sqlite3_step(s.st) == SQLITE_ROW)
                    grounding = colInt(s.st, 0);
            }
            {
                Stmt s;
                if (s.prepare(impl_->db, "SELECT COUNT(*) FROM macros") &&
                    sqlite3_step(s.st) == SQLITE_ROW)
                    macros = colInt(s.st, 0);
            }
            {
                Stmt s;
                if (s.prepare(impl_->db,
                              "SELECT COALESCE(SUM(successes),0), COALESCE(SUM(failures),0)"
                              " FROM grounding") &&
                    sqlite3_step(s.st) == SQLITE_ROW) {
                    successes = colI64(s.st, 0);
                    failures = colI64(s.st, 1);
                }
            }
        }
    }

    const int64_t total = successes + failures;
    double rate = total > 0 ? (double)successes / (double)total : 0.0;
    rate = std::floor(rate * 10000.0 + 0.5) / 10000.0;  // 4 decimals, stable output

    json j;
    j["grounding"] = grounding;
    j["macros"] = macros;
    j["successRate"] = rate;
    return j.dump();
}

int Memory::entryCount() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->db) return 0;
    Stmt s;
    if (!s.prepare(impl_->db, "SELECT COUNT(*) FROM grounding")) return 0;
    if (sqlite3_step(s.st) != SQLITE_ROW) return 0;
    return colInt(s.st, 0);
}

}  // namespace pc
