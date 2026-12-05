#include "core/streamid.hpp"

#include <gtest/gtest.h>

using namespace relay::core;

TEST(StreamId, BareKeyIsTakenVerbatim) {
    const auto r = normalize_streamid("live_abc123");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->key, "live_abc123");
    EXPECT_EQ(r->mode, StreamIdMode::kUnspecified);
}

TEST(StreamId, TrimsSurroundingWhitespace) {
    const auto r = normalize_streamid("  play_x1 \n");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->key, "play_x1");
}

TEST(StreamId, RejectsEmpty) {
    EXPECT_FALSE(normalize_streamid("").has_value());
    EXPECT_FALSE(normalize_streamid("   ").has_value());
}

TEST(StreamId, AccessControlConventionPublish) {
    const auto r = normalize_streamid("#!::r=live_abc,m=publish");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->key, "live_abc");
    EXPECT_EQ(r->mode, StreamIdMode::kPublish);
}

TEST(StreamId, AccessControlConventionRequest) {
    const auto r = normalize_streamid("#!::u=alice,r=play_9,m=request");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->key, "play_9");
    EXPECT_EQ(r->mode, StreamIdMode::kRequest);
}

TEST(StreamId, AccessControlWithoutResourceRejected) {
    EXPECT_FALSE(normalize_streamid("#!::m=publish").has_value());
}

TEST(StreamId, UnknownModeRejected) {
    EXPECT_FALSE(normalize_streamid("#!::r=k,m=bidirectional").has_value());
}

TEST(StreamId, PathLikeKeysAllowed) {
    const auto r = normalize_streamid("tenant-1/cam.2/main");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->key, "tenant-1/cam.2/main");
}

TEST(StreamId, DisallowedCharactersRejectNotEscape) {
    EXPECT_FALSE(normalize_streamid("key with space").has_value());
    EXPECT_FALSE(normalize_streamid("key！").has_value());
    EXPECT_FALSE(normalize_streamid("key%20").has_value());
    EXPECT_FALSE(normalize_streamid("key,mode").has_value());
}

TEST(StreamId, LengthBounded) {
    const std::string longest(512, 'a');
    EXPECT_TRUE(normalize_streamid(longest).has_value());
    EXPECT_FALSE(normalize_streamid(longest + "a").has_value());
}

TEST(StreamId, IsValidKeyMatchesRules) {
    EXPECT_TRUE(relay::core::is_valid_key("live_76ecd7f1dda9497dbc8088708b5e9f26"));
    EXPECT_FALSE(relay::core::is_valid_key(""));
    EXPECT_FALSE(relay::core::is_valid_key("nope nope"));
}
