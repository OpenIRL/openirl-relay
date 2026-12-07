// Pluggable key-authorization backend. Resolved once per
// connection (cached by the caller), never per packet.
//
// Local backend (base, default): ids/id_registry over SQLite.
// Remote backend (plugin): registered via the plugin host API; while active,
// the local stream-id CRUD in the management API is read-only.
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace relay::core {

enum class DenyReason {
    kNotFound,      // unknown/unmapped key (fail closed)
    kNotAuthorized, // key known but not allowed
    kNotLive,       // egress: publisher offline
    kAlreadyActive, // ingest: a producer is already attached
};

struct IngestAuth {
    bool allowed = false;
    DenyReason reason = DenyReason::kNotFound;
    std::string ingest_key; // canonical key (identifies the Stream)
    std::int64_t stream_id = 0; // local stream id; 0 when the backend has none
};

struct EgressAuth {
    bool allowed = false;
    DenyReason reason = DenyReason::kNotFound;
    std::string ingest_key; // producer identity the egress key resolves to
    std::int64_t stream_id = 0; // local stream id; 0 when the backend has none
    std::int64_t player_key_id = 0; // the player key's id; 0 when the backend has none
};

class Authorizer {
public:
    virtual ~Authorizer() = default;

    virtual IngestAuth authorize_ingest(const std::string& key) = 0;
    virtual EgressAuth authorize_egress(const std::string& key) = 0;

    // Cache-invalidation hooks for remote backends; no-ops by default.
    virtual void on_stream_started(const std::string& /*ingest_key*/) {}
    virtual void on_stream_stopped(const std::string& /*ingest_key*/) {}

    // True when this backend owns the mappings externally (management CRUD
    // becomes read-only).
    virtual bool owns_mappings_externally() const { return false; }

    // The player key with this id on this stream; nullopt when there is none
    // or the backend has no ids.
    virtual std::optional<std::string> player_key(std::int64_t /*stream_id*/,
                                                  std::int64_t /*player_key_id*/) const {
        return std::nullopt;
    }
};

const char* deny_reason_name(DenyReason r);

inline const char* deny_reason_name(DenyReason r) {
    switch (r) {
        case DenyReason::kNotFound: return "not-found";
        case DenyReason::kNotAuthorized: return "not-authorized";
        case DenyReason::kNotLive: return "not-live";
        case DenyReason::kAlreadyActive: return "already-active";
    }
    return "unknown";
}

} // namespace relay::core
