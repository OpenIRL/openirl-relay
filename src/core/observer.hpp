// Feature-plugin extension points: passive observers of stream
// lifecycle + stats, and management-API routes. The ObserverHub fans out to
// every registered observer; registration comes from the plugin host, the
// StreamRegistry drives lifecycle/stats, the admin controller drives audit
// actions. All engine-internal (the C ABI mirror lives in relay_plugin_abi.h).
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace relay::core {

// One periodic sample for a live stream (mirrors the C RelayStatsSample).
struct StatsSample {
    std::string ingest_key;
    std::uint32_t bitrate_kbps = 0;
    std::uint32_t throughput_kbps = 0;
    double rtt_ms = -1.0; // <0 when bonded (per-peer detail in peers_json)
    std::uint64_t dropped_pkts = 0;
    std::uint64_t uptime_s = 0;
    int consumer_count = 0;
    // JSON array for bonded ingest, one object per link (core::peers_to_json).
    std::optional<std::string> peers_json;
};

// Passive observer of stream lifecycle + stats + admin actions. Default no-ops
// so a plugin overrides only what it needs.
class StreamObserver {
public:
    virtual ~StreamObserver() = default;
    virtual void on_stream_started(const std::string& /*ingest_key*/) {}
    virtual void on_stream_stopped(const std::string& /*ingest_key*/) {}
    virtual void on_stats_sample(const StatsSample& /*sample*/) {}
    virtual void on_admin_action(const std::string& /*actor*/,
                                 const std::string& /*action*/,
                                 const std::string& /*detail*/) {}
};

// --- management API routes ---------------------------------------------------

struct ApiRequest {
    std::string method;
    std::string path;
    std::string query;
    std::string params_json = "{}"; // captured path params, JSON object
    std::string body;
};

struct ApiResponse {
    int status = 200;
    std::string content_type = "application/json";
    std::string body;
};

using ApiRouteHandler = std::function<ApiResponse(const ApiRequest&)>;

// --- admission filter (feature-access-control) -------------------------------

// Consulted at the adapter admission point, before a Stream is opened or a
// player attached. Return true to allow. Registered filters run in order; the
// first deny wins (fail closed).
class AdmissionFilter {
public:
    virtual ~AdmissionFilter() = default;
    // direction is "ingest" or "egress"; key is what the client presented;
    // ingest_key is the stream it resolves to ("" when the key is unknown);
    // stream_id is that stream's id (0 when unknown, or when a remote
    // authorizer owns the streams); remote_addr is the peer IP without a port
    // ("" when unknown).
    virtual bool admit(const std::string& direction, const std::string& key,
                       const std::string& ingest_key, std::int64_t stream_id,
                       const std::string& remote_addr) = 0;
};

// Thread-safe fan-out to all registered observers. Held by the engine; passed
// to the registry (lifecycle/stats) and admin controller (audit actions).
class ObserverHub {
public:
    void add(std::shared_ptr<StreamObserver> observer) {
        std::lock_guard lock(mutex_);
        observers_.push_back(std::move(observer));
    }

    void remove(const std::shared_ptr<StreamObserver>& observer) {
        std::lock_guard lock(mutex_);
        std::erase(observers_, observer);
    }

    void stream_started(const std::string& ingest_key) {
        for_each([&](StreamObserver& o) { o.on_stream_started(ingest_key); });
    }
    void stream_stopped(const std::string& ingest_key) {
        for_each([&](StreamObserver& o) { o.on_stream_stopped(ingest_key); });
    }
    void stats_sample(const StatsSample& sample) {
        for_each([&](StreamObserver& o) { o.on_stats_sample(sample); });
    }
    void admin_action(const std::string& actor, const std::string& action,
                      const std::string& detail) {
        for_each([&](StreamObserver& o) { o.on_admin_action(actor, action, detail); });
    }

    bool empty() const {
        std::lock_guard lock(mutex_);
        return observers_.empty();
    }

private:
    template <typename Fn>
    void for_each(Fn&& fn) {
        std::vector<std::shared_ptr<StreamObserver>> snapshot;
        {
            std::lock_guard lock(mutex_);
            snapshot = observers_;
        }
        for (auto& o : snapshot) fn(*o);
    }

    mutable std::mutex mutex_;
    std::vector<std::shared_ptr<StreamObserver>> observers_;
};

} // namespace relay::core
