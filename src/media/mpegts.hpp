// What the engine reads out of the MPEG-TS it relays: timestamps, to tell a
// publisher that resumes from one that starts over, and for the debug log a
// tally of what flows through.
#pragma once

#include <array>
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

// What a TsProbe saw since it was last asked.
struct TsSample {
    std::uint64_t packets = 0;
    std::uint64_t video_frames = 0; // PES starts of a video stream
    std::uint64_t audio_frames = 0; // PES starts of an audio stream (and private stream 1)
    std::uint64_t keyframes = 0;    // video PES starts flagged as random access
    std::uint64_t cc_errors = 0;    // continuity counter gaps: TS packets lost on the way
    std::uint64_t ts_jumps = 0;     // a track's timestamp going back or more than 1 s ahead
    // The latest timestamp of each kind of track, kept across take().
    std::optional<std::int64_t> video_ts;
    std::optional<std::int64_t> audio_ts;
};

// Tallies the MPEG-TS flowing through, for the debug log. It tells video and
// audio apart by their PES stream id, so it needs no PAT or PMT.
class TsProbe {
public:
    // Whole TS packets; anything else is skipped.
    void feed(std::span<const std::uint8_t> data);
    // The tally since the last call; the counts start over.
    TsSample take();

private:
    void packet(std::span<const std::uint8_t> p);

    static constexpr int kPids = 8192;
    TsSample sample_;
    std::array<std::int8_t, kPids> last_cc_{};           // 0 unknown, else counter + 1
    std::array<std::optional<std::int64_t>, 2> last_ts_; // video, audio: the jump check
};

} // namespace relay::media
