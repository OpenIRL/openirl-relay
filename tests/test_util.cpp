// util: hex, base64url, random ids, ISO-8601 time.
#include "util/bytes.hpp"
#include "util/time.hpp"

#include <gtest/gtest.h>

#include <set>
#include <string>

using namespace relay;

// ---- hex ---------------------------------------------------------------------

TEST(UtilHex, EncodesLowercase) {
    const util::Bytes data{0x00, 0x0f, 0xa5, 0xff};
    EXPECT_EQ(util::to_hex(data), "000fa5ff");
}

TEST(UtilHex, DecodesEitherCase) {
    EXPECT_EQ(util::from_hex("000FA5ff"), (util::Bytes{0x00, 0x0f, 0xa5, 0xff}));
}

TEST(UtilHex, EmptyRoundTrips) {
    EXPECT_EQ(util::to_hex(util::Bytes{}), "");
    EXPECT_EQ(util::from_hex(""), util::Bytes{});
}

TEST(UtilHex, RejectsOddLengthAndNonHex) {
    EXPECT_FALSE(util::from_hex("abc").has_value());
    EXPECT_FALSE(util::from_hex("zz").has_value());
    EXPECT_FALSE(util::from_hex("0x").has_value());
}

// ---- base64url ---------------------------------------------------------------

TEST(UtilBase64Url, MatchesRfc4648Vectors) {
    const std::string in = "foobar";
    const util::Bytes b(in.begin(), in.end());
    EXPECT_EQ(util::base64url_encode(std::span(b.data(), 0)), "");
    EXPECT_EQ(util::base64url_encode(std::span(b.data(), 1)), "Zg");
    EXPECT_EQ(util::base64url_encode(std::span(b.data(), 2)), "Zm8");
    EXPECT_EQ(util::base64url_encode(std::span(b.data(), 3)), "Zm9v");
    EXPECT_EQ(util::base64url_encode(std::span(b.data(), 6)), "Zm9vYmFy");
}

TEST(UtilBase64Url, UsesUrlSafeAlphabetWithoutPadding) {
    const util::Bytes b{0xfb, 0xff, 0xbf};
    EXPECT_EQ(util::base64url_encode(b), "-_-_");
}

TEST(UtilBase64Url, RoundTripsEveryLength) {
    for (std::size_t n = 0; n < 64; ++n) {
        const auto data = util::random_bytes(n);
        const auto decoded = util::base64url_decode(util::base64url_encode(data));
        ASSERT_TRUE(decoded.has_value()) << n;
        EXPECT_EQ(*decoded, data) << n;
    }
}

TEST(UtilBase64Url, AcceptsTrailingPadding) {
    EXPECT_EQ(util::base64url_decode("Zg=="), (util::Bytes{'f'}));
}

TEST(UtilBase64Url, RejectsStandardAlphabetAndImpossibleLengths) {
    EXPECT_FALSE(util::base64url_decode("+/+/").has_value());
    EXPECT_FALSE(util::base64url_decode("Zm9vY").has_value());
    EXPECT_FALSE(util::base64url_decode("Zm 9v").has_value());
}

// ---- random ids --------------------------------------------------------------

TEST(UtilRandom, BytesHaveRequestedLength) {
    EXPECT_TRUE(util::random_bytes(0).empty());
    EXPECT_EQ(util::random_bytes(33).size(), 33u);
}

TEST(UtilRandom, Uuid4IsVersion4Rfc4122AndUnique) {
    std::set<std::string> seen;
    for (int i = 0; i < 1000; ++i) {
        const auto id = util::uuid4_hex32();
        ASSERT_EQ(id.size(), 32u);
        EXPECT_EQ(id[12], '4');
        EXPECT_NE(std::string("89ab").find(id[16]), std::string::npos) << id;
        EXPECT_EQ(id.find_first_not_of("0123456789abcdef"), std::string::npos);
        seen.insert(id);
    }
    EXPECT_EQ(seen.size(), 1000u);
}

// ---- ISO-8601 ----------------------------------------------------------------

TEST(UtilTime, FormatsUtcWithZ) {
    EXPECT_EQ(util::iso8601_from_time(0), "1970-01-01T00:00:00Z");
    EXPECT_EQ(util::iso8601_from_time(1767225600), "2026-01-01T00:00:00Z");
}

TEST(UtilTime, ParseRoundTrips) {
    const auto t = util::parse_iso8601("2026-12-04T13:45:07Z");
    ASSERT_TRUE(t.has_value());
    EXPECT_EQ(util::iso8601_from_time(*t), "2026-12-04T13:45:07Z");
}

TEST(UtilTime, NowIsParseable) {
    EXPECT_TRUE(util::parse_iso8601(util::iso8601_now()).has_value());
}

TEST(UtilTime, RejectsNonUtcAndGarbage) {
    EXPECT_FALSE(util::parse_iso8601("2026-12-04T13:45:07+01:00").has_value());
    EXPECT_FALSE(util::parse_iso8601("2026-12-04 13:45:07Z").has_value());
    EXPECT_FALSE(util::parse_iso8601("").has_value());
    EXPECT_FALSE(util::parse_iso8601("yesterday").has_value());
}

TEST(UtilTime, RejectsTrailingCharacters) {
    EXPECT_FALSE(util::parse_iso8601("2026-12-04T13:45:07Zjunk").has_value());
}

TEST(UtilTime, RejectsDatesThatDoNotExist) {
    EXPECT_FALSE(util::parse_iso8601("2026-02-30T00:00:00Z").has_value());
    EXPECT_FALSE(util::parse_iso8601("2026-13-01T00:00:00Z").has_value());
    EXPECT_FALSE(util::parse_iso8601("2026-12-04T25:00:00Z").has_value());
}

TEST(UtilTime, MonotonicClockNeverGoesBack) {
    const auto a = util::mono_ms(util::mono_now());
    const auto b = util::mono_ms(util::mono_now());
    EXPECT_LE(a, b);
}
