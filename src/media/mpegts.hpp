// The one thing the engine reads out of the MPEG-TS it relays: timestamps, to
// tell a publisher that resumes from one that starts over.
#pragma once

#include <cstdint>
#include <optional>
#include <span>

namespace relay::media {

inline constexpr std::int64_t kTicksPerMs = 90; // the 90 kHz MPEG-TS clock

// The first audio or video timestamp (DTS, else PTS) in a chunk of whole TS
// packets; nullopt when it holds none or is not MPEG-TS.
std::optional<std::int64_t> first_timestamp(std::span<const std::uint8_t> data);

// later - earlier on the 33-bit clock, across its wrap.
std::int64_t timestamp_diff(std::int64_t later, std::int64_t earlier);

} // namespace relay::media
