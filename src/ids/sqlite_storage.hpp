// SQLite implementation of Storage: WAL, foreign_keys=ON,
// busy timeout. The engine caches everything in memory; SQLite is the source
// of truth, written through on changes.
#pragma once

#include "ids/storage.hpp"

#include <mutex>
#include <string>

struct sqlite3;

namespace relay::ids {

class SqliteStorage : public Storage {
public:
    explicit SqliteStorage(const std::string& path); // throws on open/migrate failure
    ~SqliteStorage() override;

    SqliteStorage(const SqliteStorage&) = delete;
    SqliteStorage& operator=(const SqliteStorage&) = delete;

    std::vector<StreamMappingRow> load_mappings() override;
    bool insert_mapping(const StreamMappingRow& row, std::int64_t* id_out,
                        std::vector<std::int64_t>* key_ids_out = nullptr) override;
    bool update_mapping(const StreamMappingRow& row,
                        std::vector<std::int64_t>* key_ids_out = nullptr) override;
    bool delete_mapping(const std::string& ingest_key) override;

    std::vector<ApiKeyRow> load_api_keys() override;
    bool insert_api_key(const ApiKeyRow& row, std::int64_t* id_out) override;
    bool delete_api_key(std::int64_t id) override;
    void touch_api_key(std::int64_t id, const std::string& used_at) override;

    std::optional<std::string> load_plugin_settings(const std::string& plugin_id) override;
    bool store_plugin_settings(const std::string& plugin_id,
                               const std::optional<std::string>& document,
                               const std::string& updated_at) override;

private:
    void migrate();
    void upgrade_stream_ids();
    void upgrade_egress_key_ids();
    // Rebuilds `table` with `columns` (CREATE TABLE … body), copying `copied`.
    void rebuild_table(const char* table, const char* columns, const char* copied);
    void exec(const char* sql);

    std::mutex mutex_; // serialize all DB access (low-rate control plane)
    sqlite3* db_ = nullptr;
};

} // namespace relay::ids
