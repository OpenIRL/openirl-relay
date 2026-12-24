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

bool is_video(std::uint8_t stream_id) { return stream_id >= 0xE0 && stream_id <= 0xEF; }

struct PesStart {
    std::uint8_t stream_id = 0;
    std::optional<std::int64_t> timestamp; // DTS, else PTS
};

// The media PES a packet starts, if it starts one.
std::optional<PesStart> pes_start(std::span<const std::uint8_t> packet) {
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
    PesStart out{pes[3], std::nullopt};
    const int flags = pes[7] >> 6;
    if (flags == 0x3 && pes.size() >= 19) out.timestamp = read_timestamp(pes.subspan(14));
    else if (flags & 0x2) out.timestamp = read_timestamp(pes.subspan(9));
    return out;
}

} // namespace

std::optional<std::int64_t> first_timestamp(std::span<const std::uint8_t> data) {
    for (; data.size() >= kPacketSize && data[0] == kSync; data = data.subspan(kPacketSize))
        if (const auto pes = pes_start(data.first(kPacketSize)); pes && pes->timestamp)
            return pes->timestamp;
    return std::nullopt;
}

std::int64_t timestamp_diff(std::int64_t later, std::int64_t earlier) {
    const std::int64_t d = (later - earlier + kWrap) % kWrap;
    return d > kWrap / 2 ? d - kWrap : d;
}

void TsProbe::feed(std::span<const std::uint8_t> data) {
    for (; data.size() >= kPacketSize && data[0] == kSync; data = data.subspan(kPacketSize))
        packet(data.first(kPacketSize));
}

void TsProbe::packet(std::span<const std::uint8_t> p) {
    ++sample_.packets;
    const int pid = ((p[1] & 0x1F) << 8) | p[2];
    const bool has_adaptation = p[3] & 0x20;
    const bool has_payload = p[3] & 0x10;
    const bool adaptation_flags = has_adaptation && p[4] > 0;
    const bool discontinuity = adaptation_flags && (p[5] & 0x80);
    const bool random_access = adaptation_flags && (p[5] & 0x40);

    // The counter steps with each packet that carries payload; a repeated
    // packet keeps it, a flagged discontinuity resets it. Null packets have none.
    if (pid != 0x1FFF && has_payload) {
        const int cc = p[3] & 0x0F;
        const int last = last_cc_[pid] - 1;
        if (last >= 0 && !discontinuity && cc != last && cc != ((last + 1) & 0x0F))
            ++sample_.cc_errors;
        last_cc_[pid] = static_cast<std::int8_t>(cc + 1);
    }

    const auto pes = pes_start(p);
    if (!pes) return;
    const bool video = is_video(pes->stream_id);
    if (video) {
        ++sample_.video_frames;
        if (random_access) ++sample_.keyframes;
    } else {
        ++sample_.audio_frames;
    }
    if (!pes->timestamp) return;
    auto& last = last_ts_[video ? 0 : 1];
    if (last) {
        const std::int64_t step = timestamp_diff(*pes->timestamp, *last);
        if (step < 0 || step > 1000 * kTicksPerMs) ++sample_.ts_jumps;
    }
    last = pes->timestamp;
    (video ? sample_.video_ts : sample_.audio_ts) = pes->timestamp;
}

TsSample TsProbe::take() {
    TsSample out = sample_;
    sample_ = TsSample{};
    sample_.video_ts = out.video_ts;
    sample_.audio_ts = out.audio_ts;
    return out;
}

} // namespace relay::media
