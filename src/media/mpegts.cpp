#include "media/mpegts.hpp"

#include <cstddef>

namespace relay::media {
namespace {

constexpr std::size_t kPacketSize = 188;
constexpr std::uint8_t kSync = 0x47;
constexpr std::int64_t kWrap = std::int64_t{1} << 33;

std::int64_t read_timestamp(std::span<const std::uint8_t> p) {
    return (std::int64_t{p[0] & 0x0E} << 29) | (std::int64_t{p[1]} << 22) |
           (std::int64_t{p[2] & 0xFE} << 14) | (std::int64_t{p[3]} << 7) | (p[4] >> 1);
}

// Audio, video and private stream 1 (Opus, AC-3).
bool is_media(std::uint8_t stream_id) {
    return (stream_id >= 0xC0 && stream_id <= 0xEF) || stream_id == 0xBD;
}

std::optional<std::int64_t> packet_timestamp(std::span<const std::uint8_t> packet) {
    const bool error = packet[1] & 0x80;
    const bool start = packet[1] & 0x40;
    const bool has_adaptation = packet[3] & 0x20;
    const bool has_payload = packet[3] & 0x10;
    if (error || !start || !has_payload) return std::nullopt;
    const std::size_t offset = has_adaptation ? std::size_t{5} + packet[4] : 4;
    if (offset >= kPacketSize) return std::nullopt;

    // 00 00 01 id length(2) flags(2) header_length, then PTS and DTS.
    const auto pes = packet.subspan(offset);
    if (pes.size() < 14 || pes[0] != 0 || pes[1] != 0 || pes[2] != 1 || !is_media(pes[3]))
        return std::nullopt;
    const int flags = pes[7] >> 6;
    if (flags == 0x3 && pes.size() >= 19) return read_timestamp(pes.subspan(14));
    if (flags & 0x2) return read_timestamp(pes.subspan(9));
    return std::nullopt;
}

} // namespace

std::optional<std::int64_t> first_timestamp(std::span<const std::uint8_t> data) {
    for (; data.size() >= kPacketSize && data[0] == kSync; data = data.subspan(kPacketSize))
        if (const auto ts = packet_timestamp(data.first(kPacketSize))) return ts;
    return std::nullopt;
}

std::int64_t timestamp_diff(std::int64_t later, std::int64_t earlier) {
    const std::int64_t d = (later - earlier + kWrap) % kWrap;
    return d > kWrap / 2 ? d - kWrap : d;
}

} // namespace relay::media
