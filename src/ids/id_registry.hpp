// In-memory cache of configured key mappings, write-through to Storage.
// Fail closed: a key not in the map is not
// authorized. Also the base's local Authorizer backend.
#pragma once

#include "core/authorizer.hpp"
#include "ids/storage.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

namespace relay::ids {

struct Mapping {
    std::int64_t id = 0; // storage id; never reused, addresses the stream in the API
    std::string ingest_key;
    std::string name;
    std::string created_at;
    std::vector<std::string> egress_keys;
    // Each player key's id, in step with egress_keys: kept while the key is,
    // never handed out again. Keys are in the order they were added.
    std::vector<std::int64_t> egress_key_ids;
};

class IdRegistry : public core::Authorizer {
public:
    explicit IdRegistry(std::shared_ptr<Storage> storage); // loads all mappings

    // --- Authorizer (hot path: shared lock, per connection) ---
    core::IngestAuth authorize_ingest(const std::string& key) override;
    core::EgressAuth authorize_egress(const std::string& key) override;
    std::optional<std::string> player_key(std::int64_t stream_id,
                                          std::int64_t player_key_id) const override;

    // --- management CRUD (write-through) ---
    struct CreateResult {
        enum class Error { kNone, kConflict, kMalformed };
        Error error = Error::kNone;
        Mapping mapping;
    };
    // Empty ingest_key / egress key entries are auto-generated
    // (live_<hex32> / play_<hex32>).
    CreateResult create(const std::string& name, std::string ingest_key,
                        std::vector<std::string> egress_keys);

    struct UpdateSpec {
        std::optional<std::string> name;
        // Full replacement set when present; empty strings within generate
        // fresh play_<hex32> keys.
        std::optional<std::vector<std::string>> egress_keys;
    };
    CreateResult update(const std::string& ingest_key, const UpdateSpec& spec);

    bool remove(const std::string& ingest_key);

    std::optional<Mapping> get(const std::string& ingest_key) const;
    std::optional<Mapping> get_by_id(std::int64_t id) const;
    std::vector<Mapping> list() const;

private:
    std::shared_ptr<Storage> storage_;

    mutable std::shared_mutex mutex_;
    std::map<std::string, Mapping> by_ingest_;
    std::map<std::string, std::string> egress_to_ingest_;
    std::map<std::int64_t, std::string> id_to_ingest_;
};

// A stream id as it appears in a path: decimal, positive, no sign, no leading
// zero. nullopt for anything else (a key, garbage, overflow).
std::optional<std::int64_t> parse_stream_id(const std::string& text);

// Key generation helpers (also used by tests).
std::string generate_ingest_key(); // "live_<hex32>"
std::string generate_egress_key(); // "play_<hex32>"

} // namespace relay::ids
