// One live media flow: 1 producer, N consumers, one shared ring.
// Thread-safety: all public methods are safe to call from adapter and API
// threads.
#pragma once

#include "core/stats.hpp"
#include "media/ring_buffer.hpp"
#include "util/time.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>

namespace relay::core {

class Stream;

// One egress consumer's read cursor + lag accounting. A tap reads the same
// way but is no player: it is not counted, cannot be revoked by key and does
// not keep the stream active.
class Consumer {
public:
    Consumer(std::shared_ptr<Stream> stream, std::uint64_t start_offset,
             std::string egress_key, bool tap = false);
    ~Consumer();

    Consumer(const Consumer&) = delete;
    Consumer& operator=(const Consumer&) = delete;

    // Next media unit at/after the cursor. nullopt on timeout; when the
    // producer is gone for good, `ended()` turns true and nullopt is final.
    std::optional<media::MediaUnit> next(std::chrono::milliseconds timeout);

    bool ended() const;
    std::uint64_t lag_events() const { return lag_events_.load(std::memory_order_relaxed); }

    const std::string& egress_key() const { return egress_key_; }
    // The publisher came back on a new timeline: this player has to connect
    // again to follow it. Like a revocation, but its key stays good.
    void end() { ended_.store(true, std::memory_order_release); }
    // Key withdrawn while connected: next() yields nothing and ended() is true.
    void revoke() { revoked_.store(true, std::memory_order_release); }
    bool revoked() const { return revoked_.load(std::memory_order_acquire); }
    bool tap() const { return tap_; }
    std::uint64_t start_offset() const { return start_offset_; }

private:
    std::shared_ptr<Stream> stream_;
    const std::uint64_t start_offset_;
    std::uint64_t cursor_;
    const std::string egress_key_;
    const bool tap_;
    std::atomic<bool> revoked_{false};
    std::atomic<bool> ended_{false};
    std::atomic<std::uint64_t> lag_events_{0};
};

class Stream : public std::enable_shared_from_this<Stream> {
public:
    // stream_id: the local stream id, 0 when a remote authorizer owns it.
    Stream(std::string ingest_key, int ring_capacity_ms, std::int64_t stream_id = 0);

    const std::string& ingest_key() const { return ingest_key_; }
    std::int64_t stream_id() const { return stream_id_; }

    // --- producer side (one publisher) ---
    // Returns false if a producer is already attached (one publisher per
    // stream, no takeover in v1).
    bool attach_producer(const std::string& description);
    // False when no producer was attached (already detached/kicked).
    bool detach_producer();
    bool has_producer() const { return producer_attached_.load(std::memory_order_acquire); }

    // Ends the players of the previous publisher when this one does not carry
    // on its timestamps (its encoder restarted): a player fed across such a
    // jump stutters until it connects again. Taps stay.
    void push(std::shared_ptr<const std::vector<std::uint8_t>> payload);

    // --- consumer side ---
    std::unique_ptr<Consumer> open_consumer(std::string egress_key = "");
    // A reader for a plugin (quality analysis): from the newest data like a
    // player, but not counted as one (consumer_count, stats).
    std::unique_ptr<Consumer> open_tap();
    int consumer_count() const { return consumer_count_.load(std::memory_order_relaxed); }

    // Revoke live consumers holding this egress key. Returns the number hit.
    int revoke_consumers(const std::string& egress_key);

    // --- stats ---
    void update_publisher_stats(const PublisherStats& s);
    std::optional<PublisherStats> publisher_stats() const; // nullopt when not live

    // --- lifecycle bookkeeping (used by the registry janitor) ---
    util::MonoTime last_activity() const;
    std::optional<util::MonoTime> producer_left_at() const;

    // Final teardown: close the ring so consumers drain and end.
    void shutdown();

    media::RingBuffer& ring() { return ring_; }

private:
    friend class Consumer;

    void follow_timeline(std::int64_t timestamp);

    const std::string ingest_key_;
    const std::int64_t stream_id_;
    media::RingBuffer ring_;

    std::atomic<bool> producer_attached_{false};
    std::atomic<int> consumer_count_{0};

    mutable std::mutex mutex_;
    std::set<Consumer*> consumers_; // live cursors, for key revocation
    std::string producer_description_;
    std::optional<PublisherStats> stats_;
    util::MonoTime last_activity_;
    std::optional<util::MonoTime> producer_left_at_;

    // The latest media timestamp and when it arrived.
    std::optional<std::int64_t> last_timestamp_;
    util::MonoTime last_timestamp_at_;
    // Set from a reconnect to its first timestamp: the ring offset the new
    // publisher started at.
    std::optional<std::uint64_t> resumed_at_;
};

} // namespace relay::core
