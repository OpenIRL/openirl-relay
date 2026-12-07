#include "ids/sqlite_storage.hpp"

#include "util/log.hpp"
#include "util/time.hpp"

#include <sqlite3.h>

#include <map>
#include <set>
#include <stdexcept>

namespace relay::ids {
namespace {

// RAII prepared statement.
class Stmt {
public:
    Stmt(sqlite3* db, const char* sql) {
        if (sqlite3_prepare_v2(db, sql, -1, &stmt_, nullptr) != SQLITE_OK)
            throw std::runtime_error(std::string("sqlite prepare failed: ") + sqlite3_errmsg(db));
    }
    ~Stmt() { sqlite3_finalize(stmt_); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;

    sqlite3_stmt* get() { return stmt_; }

    void bind_text(int idx, const std::string& v) {
        sqlite3_bind_text(stmt_, idx, v.c_str(), -1, SQLITE_TRANSIENT);
    }
    void bind_int64(int idx, std::int64_t v) { sqlite3_bind_int64(stmt_, idx, v); }

    int step() { return sqlite3_step(stmt_); }

    std::string column_text(int col) {
        const unsigned char* t = sqlite3_column_text(stmt_, col);
        return t ? reinterpret_cast<const char*>(t) : "";
    }

private:
    sqlite3_stmt* stmt_ = nullptr;
};

} // namespace

SqliteStorage::SqliteStorage(const std::string& path) {
    if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK) {
        const std::string msg = db_ ? sqlite3_errmsg(db_) : "out of memory";
        if (db_) sqlite3_close(db_);
        throw std::runtime_error("sqlite open '" + path + "' failed: " + msg);
    }
    sqlite3_busy_timeout(db_, 5000);
    exec("PRAGMA journal_mode=WAL;");
    exec("PRAGMA foreign_keys=ON;");
    migrate();
}

SqliteStorage::~SqliteStorage() {
    if (db_) sqlite3_close(db_);
}

void SqliteStorage::exec(const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : "unknown error";
        sqlite3_free(err);
        throw std::runtime_error("sqlite exec failed: " + msg);
    }
}

namespace {

// AUTOINCREMENT: the id addresses a stream in the management API and in
// console links, so a deleted stream's id is never handed out again.
constexpr const char* kStreamMappingsColumns = R"sql((
  id          INTEGER PRIMARY KEY AUTOINCREMENT,
  ingest_key  TEXT NOT NULL UNIQUE,
  name        TEXT,
  created_at  TEXT NOT NULL
);)sql";

// AUTOINCREMENT as well: a player key's id addresses it in the API and in
// plugin settings (feature-availability), so it must not pass to a new key.
constexpr const char* kEgressKeysColumns = R"sql((
  id          INTEGER PRIMARY KEY AUTOINCREMENT,
  mapping_id  INTEGER NOT NULL REFERENCES stream_mappings(id) ON DELETE CASCADE,
  egress_key  TEXT NOT NULL UNIQUE,
  created_at  TEXT NOT NULL
);)sql";

} // namespace

void SqliteStorage::migrate() {
    exec((std::string("CREATE TABLE IF NOT EXISTS stream_mappings ") + kStreamMappingsColumns)
             .c_str());
    upgrade_stream_ids();
    exec((std::string("CREATE TABLE IF NOT EXISTS egress_keys ") + kEgressKeysColumns).c_str());
    upgrade_egress_key_ids();
    exec(R"sql(
CREATE TABLE IF NOT EXISTS api_keys (
  id           INTEGER PRIMARY KEY,
  name         TEXT NOT NULL,
  key_hash     TEXT NOT NULL UNIQUE,
  created_at   TEXT NOT NULL,
  last_used_at TEXT,
  disabled     INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE IF NOT EXISTS plugin_settings (
  plugin_id   TEXT PRIMARY KEY,
  document    TEXT NOT NULL,
  updated_at  TEXT NOT NULL
);
)sql");
}

// Databases from before stream ids were exposed have a plain INTEGER PRIMARY
// KEY, which SQLite reuses after the newest row is deleted. Rebuild the table
// with AUTOINCREMENT, keeping every id (SQLite's procedure for schema
// changes: foreign keys off, copy, drop, rename). egress_keys refers to the
// table by name and keeps pointing at it.
void SqliteStorage::upgrade_stream_ids() {
    rebuild_table("stream_mappings", kStreamMappingsColumns, "id, ingest_key, name, created_at");
}

// The same for player keys, whose ids the API exposes since they became
// addressable; until then a deleted key's id could pass to the next one.
void SqliteStorage::upgrade_egress_key_ids() {
    rebuild_table("egress_keys", kEgressKeysColumns, "id, mapping_id, egress_key, created_at");
}

void SqliteStorage::rebuild_table(const char* table, const char* columns, const char* copied) {
    {
        Stmt q(db_, "SELECT sql FROM sqlite_master WHERE type = 'table' AND name = ?");
        q.bind_text(1, table);
        if (q.step() != SQLITE_ROW) return;
        if (q.column_text(0).find("AUTOINCREMENT") != std::string::npos) return;
    }
    const std::string name(table);
    exec("PRAGMA foreign_keys=OFF;");
    try {
        exec("BEGIN IMMEDIATE;");
        try {
            exec(("CREATE TABLE " + name + "_upgrade " + columns).c_str());
            exec(("INSERT INTO " + name + "_upgrade (" + copied + ") SELECT " + copied + " FROM " +
                  name + ";")
                     .c_str());
            exec(("DROP TABLE " + name + ";").c_str());
            exec(("ALTER TABLE " + name + "_upgrade RENAME TO " + name + ";").c_str());
            exec("COMMIT;");
        } catch (...) {
            exec("ROLLBACK;");
            throw;
        }
    } catch (...) {
        exec("PRAGMA foreign_keys=ON;");
        throw;
    }
    exec("PRAGMA foreign_keys=ON;");
    log::for_component("storage")->info("upgraded " + name + ": ids are never reused");
}

std::vector<StreamMappingRow> SqliteStorage::load_mappings() {
    std::lock_guard lock(mutex_);
    std::vector<StreamMappingRow> out;
    Stmt q(db_, "SELECT id, ingest_key, COALESCE(name,''), created_at FROM stream_mappings "
                "ORDER BY id");
    while (q.step() == SQLITE_ROW) {
        StreamMappingRow row;
        row.id = sqlite3_column_int64(q.get(), 0);
        row.ingest_key = q.column_text(1);
        row.name = q.column_text(2);
        row.created_at = q.column_text(3);
        out.push_back(std::move(row));
    }
    for (auto& row : out) {
        Stmt e(db_, "SELECT id, egress_key FROM egress_keys WHERE mapping_id = ? ORDER BY id");
        e.bind_int64(1, row.id);
        while (e.step() == SQLITE_ROW) {
            row.egress_key_ids.push_back(sqlite3_column_int64(e.get(), 0));
            row.egress_keys.push_back(e.column_text(1));
        }
    }
    return out;
}

bool SqliteStorage::insert_mapping(const StreamMappingRow& row, std::int64_t* id_out,
                                   std::vector<std::int64_t>* key_ids_out) {
    std::vector<std::int64_t> key_ids;
    std::lock_guard lock(mutex_);
    exec("BEGIN IMMEDIATE;");
    try {
        {
            Stmt s(db_, "INSERT INTO stream_mappings (ingest_key, name, created_at) "
                        "VALUES (?, ?, ?)");
            s.bind_text(1, row.ingest_key);
            s.bind_text(2, row.name);
            s.bind_text(3, row.created_at);
            if (s.step() != SQLITE_DONE) {
                exec("ROLLBACK;");
                return false; // UNIQUE violation etc.
            }
        }
        const std::int64_t mapping_id = sqlite3_last_insert_rowid(db_);
        for (const auto& ek : row.egress_keys) {
            Stmt s(db_, "INSERT INTO egress_keys (mapping_id, egress_key, created_at) "
                        "VALUES (?, ?, ?)");
            s.bind_int64(1, mapping_id);
            s.bind_text(2, ek);
            s.bind_text(3, row.created_at);
            if (s.step() != SQLITE_DONE) {
                exec("ROLLBACK;");
                return false;
            }
            key_ids.push_back(sqlite3_last_insert_rowid(db_));
        }
        exec("COMMIT;");
        if (id_out) *id_out = mapping_id;
        if (key_ids_out) *key_ids_out = std::move(key_ids);
        return true;
    } catch (...) {
        exec("ROLLBACK;");
        throw;
    }
}

bool SqliteStorage::update_mapping(const StreamMappingRow& row,
                                   std::vector<std::int64_t>* key_ids_out) {
    std::lock_guard lock(mutex_);
    exec("BEGIN IMMEDIATE;");
    try {
        std::int64_t mapping_id = -1;
        {
            Stmt q(db_, "SELECT id FROM stream_mappings WHERE ingest_key = ?");
            q.bind_text(1, row.ingest_key);
            if (q.step() != SQLITE_ROW) {
                exec("ROLLBACK;");
                return false;
            }
            mapping_id = sqlite3_column_int64(q.get(), 0);
        }
        {
            Stmt s(db_, "UPDATE stream_mappings SET name = ? WHERE id = ?");
            s.bind_text(1, row.name);
            s.bind_int64(2, mapping_id);
            if (s.step() != SQLITE_DONE) {
                exec("ROLLBACK;");
                return false;
            }
        }
        // The keys as they are: a key that stays keeps its row (and its id).
        std::map<std::string, std::int64_t> stored;
        {
            Stmt q(db_, "SELECT id, egress_key FROM egress_keys WHERE mapping_id = ?");
            q.bind_int64(1, mapping_id);
            while (q.step() == SQLITE_ROW)
                stored.emplace(q.column_text(1), sqlite3_column_int64(q.get(), 0));
        }
        const std::set<std::string> wanted(row.egress_keys.begin(), row.egress_keys.end());
        for (const auto& [key, id] : stored) {
            if (wanted.count(key)) continue;
            Stmt s(db_, "DELETE FROM egress_keys WHERE id = ?");
            s.bind_int64(1, id);
            if (s.step() != SQLITE_DONE) {
                exec("ROLLBACK;");
                return false;
            }
        }
        std::vector<std::int64_t> key_ids;
        for (const auto& ek : row.egress_keys) {
            if (const auto it = stored.find(ek); it != stored.end()) {
                key_ids.push_back(it->second);
                continue;
            }
            Stmt s(db_, "INSERT INTO egress_keys (mapping_id, egress_key, created_at) "
                        "VALUES (?, ?, ?)");
            s.bind_int64(1, mapping_id);
            s.bind_text(2, ek);
            s.bind_text(3, util::iso8601_now());
            if (s.step() != SQLITE_DONE) {
                exec("ROLLBACK;");
                return false;
            }
            key_ids.push_back(sqlite3_last_insert_rowid(db_));
        }
        exec("COMMIT;");
        if (key_ids_out) *key_ids_out = std::move(key_ids);
        return true;
    } catch (...) {
        exec("ROLLBACK;");
        throw;
    }
}

bool SqliteStorage::delete_mapping(const std::string& ingest_key) {
    std::lock_guard lock(mutex_);
    Stmt s(db_, "DELETE FROM stream_mappings WHERE ingest_key = ?");
    s.bind_text(1, ingest_key);
    if (s.step() != SQLITE_DONE) return false;
    return sqlite3_changes(db_) > 0;
}

std::vector<ApiKeyRow> SqliteStorage::load_api_keys() {
    std::lock_guard lock(mutex_);
    std::vector<ApiKeyRow> out;
    Stmt q(db_, "SELECT id, name, key_hash, created_at, last_used_at, disabled FROM api_keys "
                "ORDER BY id");
    while (q.step() == SQLITE_ROW) {
        ApiKeyRow row;
        row.id = sqlite3_column_int64(q.get(), 0);
        row.name = q.column_text(1);
        row.key_hash = q.column_text(2);
        row.created_at = q.column_text(3);
        if (sqlite3_column_type(q.get(), 4) != SQLITE_NULL) row.last_used_at = q.column_text(4);
        row.disabled = sqlite3_column_int(q.get(), 5) != 0;
        out.push_back(std::move(row));
    }
    return out;
}

bool SqliteStorage::insert_api_key(const ApiKeyRow& row, std::int64_t* id_out) {
    std::lock_guard lock(mutex_);
    Stmt s(db_, "INSERT INTO api_keys (name, key_hash, created_at) VALUES (?, ?, ?)");
    s.bind_text(1, row.name);
    s.bind_text(2, row.key_hash);
    s.bind_text(3, row.created_at);
    if (s.step() != SQLITE_DONE) return false;
    if (id_out) *id_out = sqlite3_last_insert_rowid(db_);
    return true;
}

bool SqliteStorage::delete_api_key(std::int64_t id) {
    std::lock_guard lock(mutex_);
    Stmt s(db_, "DELETE FROM api_keys WHERE id = ?");
    s.bind_int64(1, id);
    if (s.step() != SQLITE_DONE) return false;
    return sqlite3_changes(db_) > 0;
}

void SqliteStorage::touch_api_key(std::int64_t id, const std::string& used_at) {
    std::lock_guard lock(mutex_);
    try {
        Stmt s(db_, "UPDATE api_keys SET last_used_at = ? WHERE id = ?");
        s.bind_text(1, used_at);
        s.bind_int64(2, id);
        s.step();
    } catch (const std::exception& e) {
        log::for_component("ids")->warn("touch_api_key failed: {}", e.what());
    }
}

std::optional<std::string> SqliteStorage::load_plugin_settings(const std::string& plugin_id) {
    std::lock_guard lock(mutex_);
    try {
        Stmt q(db_, "SELECT document FROM plugin_settings WHERE plugin_id = ?");
        q.bind_text(1, plugin_id);
        if (q.step() == SQLITE_ROW) return q.column_text(0);
    } catch (const std::exception& e) {
        log::for_component("ids")->error("load_plugin_settings {}: {}", plugin_id, e.what());
    }
    return std::nullopt;
}

bool SqliteStorage::store_plugin_settings(const std::string& plugin_id,
                                          const std::optional<std::string>& document,
                                          const std::string& updated_at) {
    std::lock_guard lock(mutex_);
    try {
        if (!document) {
            Stmt s(db_, "DELETE FROM plugin_settings WHERE plugin_id = ?");
            s.bind_text(1, plugin_id);
            return s.step() == SQLITE_DONE;
        }
        Stmt s(db_, "INSERT INTO plugin_settings (plugin_id, document, updated_at) "
                    "VALUES (?, ?, ?) ON CONFLICT(plugin_id) DO UPDATE SET "
                    "document = excluded.document, updated_at = excluded.updated_at");
        s.bind_text(1, plugin_id);
        s.bind_text(2, *document);
        s.bind_text(3, updated_at);
        return s.step() == SQLITE_DONE;
    } catch (const std::exception& e) {
        log::for_component("ids")->error("store_plugin_settings {}: {}", plugin_id, e.what());
        return false;
    }
}

} // namespace relay::ids
