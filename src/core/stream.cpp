#include "core/stream.hpp"

#include "media/mpegts.hpp"
#include "util/log.hpp"

#include <chrono>

namespace relay::core {

namespace {

// How far a returning publisher's timestamps may lie behind the last one, or
// ahead of the time that passed, and still count as the same timeline.
constexpr std::int64_t kTimelineToleranceMs = 1000;

} // namespace

// ---- Consumer ---------------------------------------------------------------

Consumer::Consumer(std::shared_ptr<Stream> stream, std::uint64_t start_offset,
                   std::string egress_key, bool tap)
    : stream_(std::move(stream)), start_offset_(start_offset), cursor_(start_offset),
      egress_key_(std::move(egress_key)), tap_(tap) {
    if (tap_) return;
    stream_->consumer_count_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard lock(stream_->mutex_);
    stream_->consumers_.insert(this);
}

Consumer::~Consumer() {
    if (tap_) return;
    stream_->consumer_count_.fetch_sub(1, std::memory_order_relaxed);
    std::lock_guard lock(stream_->mutex_);
    stream_->consumers_.erase(this);
    stream_->last_activity_ = util::mono_now();
}

std::optional<media::MediaUnit> Consumer::next(std::chrono::milliseconds timeout) {
    const auto stopped = [this] { return revoked() || ended_.load(std::memory_order_acquire); };
    if (stopped()) return std::nullopt;
    auto r = stream_->ring_.read_from(cursor_, timeout);
    // Stopped while waiting: the unit may already be of the new timeline.
    if (!r || stopped()) return std::nullopt;
    if (r->lagged) lag_events_.fetch_add(1, std::memory_order_relaxed);
    cursor_ = r->unit.offset + 1;
    return std::move(r->unit);
}

bool Consumer::ended() const {
    return revoked() || ended_.load(std::memory_order_acquire) || stream_->ring_.closed();
}

// ---- Stream -----------------------------------------------------------------

Stream::Stream(std::string ingest_key, int ring_capacity_ms, std::int64_t stream_id)
    : ingest_key_(std::move(ingest_key)), stream_id_(stream_id), ring_(ring_capacity_ms) {
    last_activity_ = util::mono_now();
}

bool Stream::attach_producer(const std::string& description) {
    bool expected = false;
    if (!producer_attached_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return false;
    std::lock_guard lock(mutex_);
    producer_description_ = description;
    producer_left_at_.reset();
    if (last_timestamp_) resumed_at_ = ring_.next_offset();
    last_activity_ = util::mono_now();
    return true;
}

bool Stream::detach_producer() {
    if (!producer_attached_.exchange(false, std::memory_order_acq_rel)) return false;
    std::lock_guard lock(mutex_);
    stats_.reset();
    producer_left_at_ = util::mono_now();
    last_activity_ = util::mono_now();
    return true;
}

void Stream::push(std::shared_ptr<const std::vector<std::uint8_t>> payload) {
    if (const auto timestamp = media::first_timestamp(*payload)) follow_timeline(*timestamp);
    ring_.push(std::move(payload));
}

void Stream::follow_timeline(std::int64_t timestamp) {
    const auto now = util::mono_now();
    std::lock_guard lock(mutex_);
    if (resumed_at_ && last_timestamp_) {
        const std::int64_t advanced_ms =
            media::timestamp_diff(timestamp, *last_timestamp_) / media::kTicksPerMs;
        const std::int64_t passed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_timestamp_at_)
                .count();
        if (advanced_ms < -kTimelineToleranceMs ||
            advanced_ms > passed_ms + kTimelineToleranceMs) {
            int dropped = 0;
            for (Consumer* c : consumers_) {
                if (c->start_offset() >= *resumed_at_) continue; // joined the new publisher
                c->end();
                ++dropped;
            }
            log::for_component("registry")
                ->info("stream {}: publisher restarted ({} ms on the timeline, {} ms passed), "
                       "{} player(s) dropped to reconnect",
                       stream_id_, advanced_ms, passed_ms, dropped);
        }
    }
    resumed_at_.reset();
    last_timestamp_ = timestamp;
    last_timestamp_at_ = now;
}

std::unique_ptr<Consumer> Stream::open_consumer(std::string egress_key) {
    {
        std::lock_guard lock(mutex_);
        last_activity_ = util::mono_now();
    }
    // Live join: start at the newest data, not the buffer tail.
    return std::make_unique<Consumer>(shared_from_this(), ring_.next_offset(),
                                      std::move(egress_key));
}

std::unique_ptr<Consumer> Stream::open_tap() {
    return std::make_unique<Consumer>(shared_from_this(), ring_.next_offset(), "", true);
}

int Stream::revoke_consumers(const std::string& egress_key) {
    int revoked = 0;
    std::lock_guard lock(mutex_);
    for (Consumer* c : consumers_) {
        // One already revoked and not yet gone is not dropped again.
        if (c->egress_key() != egress_key || c->revoked()) continue;
        c->revoke();
        ++revoked;
    }
    return revoked;
}

void Stream::update_publisher_stats(const PublisherStats& s) {
    std::lock_guard lock(mutex_);
    stats_ = s;
    last_activity_ = util::mono_now();
}

std::optional<PublisherStats> Stream::publisher_stats() const {
    std::lock_guard lock(mutex_);
    if (!producer_attached_.load(std::memory_order_acquire)) return std::nullopt;
    return stats_;
}

util::MonoTime Stream::last_activity() const {
    std::lock_guard lock(mutex_);
    return last_activity_;
}

std::optional<util::MonoTime> Stream::producer_left_at() const {
    std::lock_guard lock(mutex_);
    return producer_left_at_;
}

void Stream::shutdown() { ring_.close(); }

} // namespace relay::core
