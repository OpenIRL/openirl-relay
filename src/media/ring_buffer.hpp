// Bounded SPMC ring of media units.
//
// Live semantics: fixed capacity by bytes and duration; when full the producer
// overwrites the oldest units. A consumer whose cursor fell behind resyncs
// forward to the oldest retained unit (the gap is dropped and reported).
// The producer never blocks on a slow consumer.
//
// Thread-safety: all public methods are safe to call concurrently (one
// producer, N consumers). Mutex + condition variable; the locked hot path only
// moves shared_ptrs, never media bytes.
#pragma once

#include "media/media_unit.hpp"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>

namespace relay::media {

struct ReadResult {
    MediaUnit unit;
    bool lagged = false; // cursor fell behind; unit is the oldest retained one
};

class RingBuffer {
public:
    // `capacity_ms` bounds retained duration; `capacity_bytes` is a hard
    // safety bound on memory.
    RingBuffer(int capacity_ms, std::size_t capacity_bytes = std::size_t{64} * 1024 * 1024);

    // Producer: append a unit, assign its offset, evict expired/overflowing
    // oldest units, wake consumers. Returns the assigned offset.
    std::uint64_t push(std::shared_ptr<const std::vector<std::uint8_t>> payload);

    // Consumer: read the first unit with offset >= cursor. Blocks up to
    // `timeout`. nullopt on timeout or when closed and drained.
    std::optional<ReadResult> read_from(std::uint64_t cursor,
                                        std::chrono::milliseconds timeout) const;

    // Producer gone for good: wake all consumers; reads drain then end.
    void close();
    bool closed() const;

    std::uint64_t next_offset() const;

private:
    void evict_locked();

    const std::chrono::milliseconds capacity_;
    const std::size_t capacity_bytes_;

    mutable std::mutex mutex_;
    mutable std::condition_variable cv_;
    std::deque<MediaUnit> units_;
    std::size_t bytes_ = 0;
    std::uint64_t next_offset_ = 0;
    bool closed_ = false;
};

} // namespace relay::media
