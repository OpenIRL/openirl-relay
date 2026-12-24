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
