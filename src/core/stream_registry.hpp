// The authority mapping keys to live Streams. Sits on top of the
// active Authorizer (configured mappings) and tracks live Streams. All public
// methods are thread-safe.
#pragma once

#include "core/authorizer.hpp"
#include "core/event_queue.hpp"
#include "core/observer.hpp"
#include "core/stream.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace relay::core {

struct AcquireIngestResult {
    std::shared_ptr<Stream> stream; // set on success
    DenyReason reason = DenyReason::kNotFound;
};

struct AcquireEgressResult {
    std::shared_ptr<Stream> stream;
    DenyReason reason = DenyReason::kNotFound;
    std::int64_t player_key_id = 0; // the player key's id; 0 when the backend has none
};

class StreamRegistry {
public:
    struct Options {
        int ring_capacity_ms = 3000;
        int publisher_exit_delay_s = 10;
        int idle_timeout_s = 15;
    };

    StreamRegistry(Options opts, std::shared_ptr<Authorizer> authorizer);
    ~StreamRegistry();

    // Swap the authorization backend (plugin host).
    void set_authorizer(std::shared_ptr<Authorizer> authorizer);
    std::shared_ptr<Authorizer> authorizer() const;

    // Optional feature-plugin observer fan-out. Not owned; the engine
    // outlives the registry. The janitor emits a stats sample per live stream
    // each tick; lifecycle events fire on producer attach/detach.
    void set_observers(ObserverHub* observers) { observers_.store(observers); }

    // Admission filters (feature-access-control), consulted before the
    // authorizer in acquire_*. Added by the plugin host; the first deny wins.
    void add_admission_filter(std::shared_ptr<AdmissionFilter> filter);
    // Asks the admission filters about one connection, the first deny wins.
    // An adapter with a handshake (SRT, SRTLA) asks here before the
    // connection exists, unknown keys included (stream_id 0, ingest_key ""),
    // so a filter sees every attempt, also a guessed key.
    bool admit(const std::string& direction, const std::string& key, std::int64_t stream_id,
               std::int64_t player_key_id, const std::string& ingest_key,
               const std::string& remote_addr);
    void remove_admission_filter(const std::shared_ptr<AdmissionFilter>& filter);
    // While held, admission refuses every connection. The engine holds it from
    // the start of the listeners until the plugins that may bring admission
    // filters have had their chance to load, so no connection gets in on its
    // key alone in between.
    void hold_admission(bool held) { admission_held_.store(held); }

    // Publisher path: authorize the ingest key, get-or-create the live
    // Stream, attach the producer. Fail closed on unknown keys; reject a
    // second producer (kAlreadyActive).
    // `remote_addr` (peer IP, "" when unknown) is passed to admission filters.
    // `admitted`: the adapter already asked them in its handshake (SRT), so
    // they are not asked again; each connection is one admission.
    AcquireIngestResult acquire_ingest(const std::string& key, const std::string& description,
                                       const std::string& remote_addr = "",
                                       bool admitted = false);
    void release_ingest(const std::shared_ptr<Stream>& stream);

    // Consumer path: authorize the egress key, resolve to the live Stream.
    // Publisher offline -> kNotLive (players may retry).
    AcquireEgressResult acquire_egress(const std::string& key,
                                       const std::string& remote_addr = "",
                                       bool admitted = false);

    // Every attempt is an event. connection.accepted {direction, remote_addr}
    // when a publisher or player gets in (before stream.online); and
    // connection.refused {direction, reason, remote_addr}, reason one of
    // unknown_key, denied (an admission filter), busy, not_live, malformed, limit,
    // latency. Neither names the key. Refusals go through a bounded queue on
    // a thread of its own: a client can cause them at will, so they never
    // stall the adapter, and beyond the queue's capacity they are dropped.
    // Refusals keep their order among themselves but may overtake or trail
    // the other events.

    // Handshake gate (SRT, SRTLA): authorizes the key and asks the admission
    // filters once, before the connection exists, and reports a refusal.
    // kAdmitted: accept, then acquire_*(..., admitted = true).
    enum class Screen { kAdmitted, kRefused, kBusy, kNotLive };
    Screen screen_ingest(const std::string& key, const std::string& remote_addr);
    Screen screen_egress(const std::string& key, const std::string& remote_addr);
    // A refusal the adapter decided itself (a malformed stream id, the
    // latency cap).
    void refused(const std::string& direction, const std::string& reason,
                 std::int64_t stream_id, const std::string& ingest_key,
                 const std::string& remote_addr);

    // Forcibly drop the publisher of a live stream (feature-kick). Returns true
    // if a publisher was present and dropped.
    bool kick_stream(const std::string& ingest_key);

    // Withdraw a player key: live consumers holding it end on their next read
    // (mapping deleted or key rotated). Returns the number dropped.
    int revoke_egress(const std::string& egress_key);

    // Drop the players of one player key, by the stream's and the key's ids
    // (a plugin's host call). The number dropped; -1 when the authorizer has
    // no such key.
    int kick_player_key(std::int64_t stream_id, std::int64_t player_key_id);

    // Live Stream lookup by canonical ingest key (stats/API), if any.
    std::shared_ptr<Stream> find_live(const std::string& ingest_key) const;
    // The stream with this id while it has a publisher; nullptr otherwise.
    std::shared_ptr<Stream> find_published(std::int64_t stream_id) const;

    // Snapshot of live streams for /api/v1/system usage counts.
    struct LiveInfo {
        std::string ingest_key;
        bool has_producer = false;
        int consumers = 0;
    };
    std::vector<LiveInfo> live_snapshot() const;

    // Called by the janitor and on shutdown.
    void teardown_expired();
    void shutdown_all();

private:
    void janitor_loop();
    void emit_stats_samples();
    void emit_stream_event(const char* type, const Stream& stream, const char* data_json);
    void accepted(const char* direction, const Stream& stream, const std::string& remote_addr);

    const Options opts_;

    mutable std::mutex mutex_;
    std::shared_ptr<Authorizer> authorizer_;
    std::map<std::string, std::shared_ptr<Stream>> live_;
    // Read by the janitor and the refusal queue threads too.
    std::atomic<ObserverHub*> observers_{nullptr};
    std::vector<std::shared_ptr<AdmissionFilter>> admission_;
    std::atomic<bool> admission_held_{false};

    // Refusals on their way to the observers; first to go on destruction.
    std::unique_ptr<EventQueue> refusals_;

    std::thread janitor_;
    std::mutex janitor_mutex_;
    std::condition_variable janitor_cv_;
    bool stopping_ = false;
};

} // namespace relay::core
