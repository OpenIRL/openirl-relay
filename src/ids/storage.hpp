// Storage interface for key mappings, API keys and plugin settings.
// SQLite in production; an in-memory fake for tests.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace relay::ids {

struct StreamMappingRow {
    std::int64_t id = 0;
    std::string ingest_key;
    std::string name;
    std::string created_at; // ISO-8601 UTC
    std::vector<std::string> egress_keys;
    // The id of each player key, in step with egress_keys (load_mappings fills
    // them). An id stays with its key while the key stays and is never handed
    // out again.
    std::vector<std::int64_t> egress_key_ids;
};

struct ApiKeyRow {
    std::int64_t id = 0;
    std::string name;
    std::string key_hash;
    std::string created_at;
    std::optional<std::string> last_used_at;
    bool disabled = false;
};

class Storage {
public:
    virtual ~Storage() = default;

    // --- stream mappings ---
    virtual std::vector<StreamMappingRow> load_mappings() = 0;
    // Insert; returns false when the ingest key or an egress key already exists.
    // `key_ids_out` gets the id of each egress key, in its order.
    virtual bool insert_mapping(const StreamMappingRow& row, std::int64_t* id_out,
                                std::vector<std::int64_t>* key_ids_out = nullptr) = 0;
    // By ingest_key. The egress keys become row.egress_keys: a key that stays
    // keeps its id, a new key gets a new one. `key_ids_out` as for insert.
    virtual bool update_mapping(const StreamMappingRow& row,
                                std::vector<std::int64_t>* key_ids_out = nullptr) = 0;
    virtual bool delete_mapping(const std::string& ingest_key) = 0;

    // --- API keys ---
    virtual std::vector<ApiKeyRow> load_api_keys() = 0;
    virtual bool insert_api_key(const ApiKeyRow& row, std::int64_t* id_out) = 0;
    virtual bool delete_api_key(std::int64_t id) = 0;
    virtual void touch_api_key(std::int64_t id, const std::string& used_at) = 0;

    // --- plugin settings: one JSON document per plugin id ---
    // nullopt when the plugin has none (or on a read error, which is logged).
    virtual std::optional<std::string> load_plugin_settings(const std::string& plugin_id) = 0;
    // Upsert; nullopt deletes. false on a storage error (nothing changed).
    virtual bool store_plugin_settings(const std::string& plugin_id,
                                       const std::optional<std::string>& document,
                                       const std::string& updated_at) = 0;
};

} // namespace relay::ids
