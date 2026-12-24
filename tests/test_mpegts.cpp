#include "media/mpegts.hpp"

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <span>
#include <vector>

using namespace relay;

TEST(MpegTs, ReadsThePts) {
    const std::int64_t pts = 0x1ABCDEF12; // bits in every part of the field
    EXPECT_EQ(media::first_timestamp(*test::ts_payload(pts)), pts);
}

TEST(MpegTs, PrefersTheDts) {
    auto packet = *test::ts_payload(5000);
    const auto dts = *test::ts_payload(2000);
    packet[4 + 7] = 0xC0; // PTS and DTS
    packet[4 + 8] = 10;
    std::copy_n(dts.begin() + 4 + 9, 5, packet.begin() + 4 + 14);
    EXPECT_EQ(media::first_timestamp(packet), 2000);
}

TEST(MpegTs, SkipsTheAdaptationFieldAndPacketsWithoutATimestamp) {
    const auto plain = *test::ts_payload(7000);
    std::vector<std::uint8_t> chunk(188, 0xFF); // a continuation packet
    chunk[0] = 0x47, chunk[1] = 0x01, chunk[2] = 0x00, chunk[3] = 0x10;
    chunk.insert(chunk.end(), plain.begin(), plain.begin() + 4);
    chunk[188 + 3] = 0x30; // adaptation field and payload
    chunk.push_back(7);
    chunk.insert(chunk.end(), 7, 0x00);
    chunk.insert(chunk.end(), plain.begin() + 4, plain.end() - 8);
    ASSERT_EQ(chunk.size(), 376u);
    EXPECT_EQ(media::first_timestamp(chunk), 7000);
}

TEST(MpegTs, AnythingElseHasNoTimestamp) {
    EXPECT_FALSE(media::first_timestamp({}));
    EXPECT_FALSE(media::first_timestamp(std::vector<std::uint8_t>(188, 0x47)));
    auto packet = *test::ts_payload(1);
    EXPECT_FALSE(media::first_timestamp(std::span(packet).first(187))); // cut short
    packet[3] = 0x30;
    for (const std::uint8_t length : {165, 183, 255}) { // no room for the PES header
        packet[4] = length;
        EXPECT_FALSE(media::first_timestamp(packet));
    }
}

TEST(MpegTs, DiffCrossesTheWrap) {
    const std::int64_t end = (std::int64_t{1} << 33) - 100;
    EXPECT_EQ(media::timestamp_diff(50, end), 150);
    EXPECT_EQ(media::timestamp_diff(end, 50), -150);
    EXPECT_EQ(media::timestamp_diff(300, 100), 200);
}

namespace {

// One TS packet on `pid`; with a stream id it starts a PES with that PTS.
std::vector<std::uint8_t> ts_packet(int pid, int cc, std::uint8_t stream_id = 0,
                                    std::int64_t pts = 0, bool random_access = false) {
    std::vector<std::uint8_t> p = *test::ts_payload(pts);
    p[1] = static_cast<std::uint8_t>((stream_id ? 0x40 : 0x00) | ((pid >> 8) & 0x1F));
    p[2] = static_cast<std::uint8_t>(pid & 0xFF);
    p[3] = static_cast<std::uint8_t>(0x10 | (cc & 0x0F));
    if (stream_id) p[4 + 3] = stream_id;
    else std::fill(p.begin() + 4, p.end(), 0xFF);
    if (random_access) { // adaptation field of 2 bytes in front of the PES
        p[3] |= 0x20;
        p.insert(p.begin() + 4, {0x01, 0x40});
        p.resize(188);
    }
    return p;
}

std::vector<std::uint8_t> join(std::initializer_list<std::vector<std::uint8_t>> packets) {
    std::vector<std::uint8_t> out;
    for (const auto& p : packets) out.insert(out.end(), p.begin(), p.end());
    return out;
}

} // namespace

TEST(TsProbe, CountsFramesKeyframesAndTheLatestTimestamps) {
    media::TsProbe probe;
    probe.feed(join({ts_packet(0x100, 0, 0xE0, 9000, true), ts_packet(0x100, 1),
                     ts_packet(0x101, 0, 0xC0, 8100), ts_packet(0x100, 2, 0xE0, 12000),
                     ts_packet(0x101, 1, 0xC0, 9900)}));
    const auto s = probe.take();
    EXPECT_EQ(s.packets, 5u);
    EXPECT_EQ(s.video_frames, 2u);
    EXPECT_EQ(s.keyframes, 1u);
    EXPECT_EQ(s.audio_frames, 2u);
    EXPECT_EQ(s.video_ts, 12000);
    EXPECT_EQ(s.audio_ts, 9900);
    EXPECT_EQ(s.cc_errors, 0u);
    EXPECT_EQ(s.ts_jumps, 0u);
}

TEST(TsProbe, TakeStartsTheCountsOverButKeepsTheTimestamps) {
    media::TsProbe probe;
    probe.feed(ts_packet(0x100, 0, 0xE0, 9000));
    probe.take();
    const auto s = probe.take();
    EXPECT_EQ(s.packets, 0u);
    EXPECT_EQ(s.video_frames, 0u);
    EXPECT_EQ(s.video_ts, 9000);
    EXPECT_FALSE(s.audio_ts);
}

TEST(TsProbe, CountsContinuityGapsButNotARepeatedPacket) {
    media::TsProbe probe;
    probe.feed(join({ts_packet(0x100, 0, 0xE0, 9000), ts_packet(0x100, 1), ts_packet(0x100, 1),
                     ts_packet(0x100, 4), ts_packet(0x100, 5)}));
    EXPECT_EQ(probe.take().cc_errors, 1u);
    probe.feed(ts_packet(0x100, 15)); // wraps from 5 to 15: a gap
    probe.feed(ts_packet(0x100, 0));  // 15 -> 0 is in order
    EXPECT_EQ(probe.take().cc_errors, 1u);
}

TEST(TsProbe, CountsTimestampJumpsPerTrack) {
    media::TsProbe probe;
    probe.feed(join({ts_packet(0x100, 0, 0xE0, 90000), ts_packet(0x101, 0, 0xC0, 90000),
                     ts_packet(0x100, 1, 0xE0, 93000),            // +33 ms: fine
                     ts_packet(0x101, 1, 0xC0, 90000 + 90 * 1500), // audio +1.5 s
                     ts_packet(0x100, 2, 0xE0, 3000)}));           // video back
    EXPECT_EQ(probe.take().ts_jumps, 2u);
}

TEST(TsProbe, IgnoresWhatIsNotMpegTs) {
    media::TsProbe probe;
    probe.feed(std::vector<std::uint8_t>(188, 0x00));
    probe.feed({});
    const auto s = probe.take();
    EXPECT_EQ(s.packets, 0u);
    EXPECT_EQ(s.cc_errors, 0u);
}
