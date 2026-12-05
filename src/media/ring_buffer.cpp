#include "media/ring_buffer.hpp"

namespace relay::media {

RingBuffer::RingBuffer(int capacity_ms, std::size_t capacity_bytes)
    : capacity_(std::chrono::milliseconds(capacity_ms)), capacity_bytes_(capacity_bytes) {}

std::uint64_t RingBuffer::push(std::shared_ptr<const std::vector<std::uint8_t>> payload) {
    MediaUnit unit;
    unit.payload = std::move(payload);
    unit.arrival_ts = util::mono_now();
    std::uint64_t assigned;
    {
        std::lock_guard lock(mutex_);
        assigned = next_offset_++;
        unit.offset = assigned;
        bytes_ += unit.size();
        units_.push_back(std::move(unit));
        evict_locked();
    }
    cv_.notify_all();
    return assigned;
}

void RingBuffer::evict_locked() {
    const auto now = util::mono_now();
    while (!units_.empty()) {
        const bool over_bytes = bytes_ > capacity_bytes_;
        const bool expired = (now - units_.front().arrival_ts) > capacity_;
        if (!over_bytes && !expired) break;
        if (units_.size() == 1) break; // always retain the newest unit
        bytes_ -= units_.front().size();
        units_.pop_front();
    }
}

std::optional<ReadResult> RingBuffer::read_from(std::uint64_t cursor,
                                                std::chrono::milliseconds timeout) const {
    std::unique_lock lock(mutex_);
    cv_.wait_for(lock, timeout, [&] { return closed_ || next_offset_ > cursor; });
    if (units_.empty() || next_offset_ <= cursor) return std::nullopt; // timeout or drained

    const std::uint64_t oldest = units_.front().offset;
    ReadResult r;
    if (cursor < oldest) {
        // Lagged: resync forward to the oldest retained unit, dropping the gap.
        r.unit = units_.front();
        r.lagged = true;
        return r;
    }
    r.unit = units_[static_cast<std::size_t>(cursor - oldest)];
    r.lagged = false;
    return r;
}

void RingBuffer::close() {
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
    }
    cv_.notify_all();
}

bool RingBuffer::closed() const {
    std::lock_guard lock(mutex_);
    return closed_;
}

std::uint64_t RingBuffer::next_offset() const {
    std::lock_guard lock(mutex_);
    return next_offset_;
}

} // namespace relay::media
