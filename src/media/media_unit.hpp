// The protocol-agnostic currency: a chunk of MPEG-TS bytes + arrival ts +
// monotonic offset. The engine passes the TS through unchanged and reads only
// its timestamps (media/mpegts.hpp).
#pragma once

#include "util/time.hpp"

#include <cstdint>
#include <memory>
#include <vector>

namespace relay::media {

struct MediaUnit {
    // Immutable payload, shared between the ring and all consumers so a read
    // never copies media bytes under the ring lock.
    std::shared_ptr<const std::vector<std::uint8_t>> payload;
    std::uint64_t offset = 0;        // per-stream monotonic sequence number
    util::MonoTime arrival_ts{};     // monotonic arrival time

    std::size_t size() const { return payload ? payload->size() : 0; }
};

} // namespace relay::media
