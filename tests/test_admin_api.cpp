// Management REST API: input validation, error shapes, auth and the effect
// of mapping changes on live sessions.
#include "mgmt_listener.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <string>

using relay::test::MgmtListener;
using json = nlohmann::json;

namespace {

std::string error_code(const httplib::Result& res) {
    auto body = json::parse(res->body, nullptr, false);
    if (body.is_discarded() || !body.contains("error")) return "";
    const auto& err = body["error"];
    if (err.is_object() && err.contains("code")) return err["code"].get<std::string>();
    if (err.is_string()) return err.get<std::string>();
    return "";
}

} // namespace

// ---- auth --------------------------------------------------------------------

TEST(AdminApiAuth, HealthIsOpen) {
    MgmtListener mgmt;
    auto res = mgmt.get("/health", false);
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 200);
}

TEST(AdminApiAuth, MissingBearerIs401) {
    MgmtListener mgmt;
    auto res = mgmt.get("/api/v1/streams", false);
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 401);
}

TEST(AdminApiAuth, WrongSchemeIs401) {
    MgmtListener mgmt;
    auto res = mgmt.get_with("/api/v1/streams", {{"Authorization", "Basic " + mgmt.bearer}});
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 401);
}

TEST(AdminApiAuth, EmptyBearerIs401) {
    MgmtListener mgmt;
    auto res = mgmt.get_with("/api/v1/streams", {{"Authorization", "Bearer "}});
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 401);
}

TEST(AdminApiAuth, DeletedKeyIs401) {
    MgmtListener mgmt;
    const auto other = mgmt.keys.create("other");
    ASSERT_TRUE(mgmt.keys.remove(other.id));
    auto res = mgmt.get_with("/api/v1/streams",
                             {{"Authorization", "Bearer " + other.plaintext}});
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 401);
}

// ---- streams: create -----------------------------------------------------------

TEST(AdminApiStreams, CreateReturns201WithGeneratedKeys) {
    MgmtListener mgmt;
    auto res = mgmt.post_json("/api/v1/streams", R"({"name":"Cam"})");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 201);
    auto body = json::parse(res->body);
    EXPECT_EQ(body["name"], "Cam");
    EXPECT_EQ(body["ingest_key"].get<std::string>().rfind("live_", 0), 0u);
    ASSERT_EQ(body["egress_keys"].size(), 1u);
}

TEST(AdminApiStreams, CreateNonObjectBodyIs400) {
    MgmtListener mgmt;
    auto res = mgmt.post_json("/api/v1/streams", "[1,2]");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400);
    EXPECT_EQ(error_code(res), "bad_request");
}

TEST(AdminApiStreams, CreateNonStringNameIs400) {
    MgmtListener mgmt;
    auto res = mgmt.post_json("/api/v1/streams", R"({"name":5})");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400);
    EXPECT_EQ(error_code(res), "bad_request");
}

TEST(AdminApiStreams, CreateNonStringIngestKeyIs400) {
    MgmtListener mgmt;
    auto res = mgmt.post_json("/api/v1/streams", R"({"ingest_key":["x"]})");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400);
    EXPECT_EQ(error_code(res), "bad_request");
}

TEST(AdminApiStreams, CreateMalformedKeyIs422) {
    MgmtListener mgmt;
    auto res = mgmt.post_json("/api/v1/streams", R"({"ingest_key":"bad key!"})");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 422);
    EXPECT_EQ(error_code(res), "malformed_key");
}

TEST(AdminApiStreams, CreateExistingIngestKeyIs409) {
    MgmtListener mgmt;
    auto res = mgmt.post_json("/api/v1/streams", R"({"ingest_key":"live_a"})");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 409);
    EXPECT_EQ(error_code(res), "conflict");
}

TEST(AdminApiStreams, CreateDuplicateEgressKeysInRequestIs409) {
    MgmtListener mgmt;
    auto res = mgmt.post_json("/api/v1/streams",
                              R"({"ingest_key":"live_new","egress_keys":["play_x","play_x"]})");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 409);
    EXPECT_FALSE(mgmt.ids->get("live_new").has_value());
}

// ---- streams: update / delete ----------------------------------------------------

TEST(AdminApiStreams, PatchNonStringNameIs400) {
    MgmtListener mgmt;
    auto res = mgmt.patch_json("/api/v1/streams/live_a", R"({"name":false})");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400);
    EXPECT_EQ(mgmt.ids->get("live_a")->name, "Camera 1");
}

TEST(AdminApiStreams, PatchDuplicateEgressKeysInRequestIs409) {
    MgmtListener mgmt;
    auto res = mgmt.patch_json("/api/v1/streams/live_a",
                               R"({"egress_keys":["play_y","play_y"]})");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 409);
    EXPECT_EQ(mgmt.ids->get("live_a")->egress_keys, std::vector<std::string>{"play_a"});
}

TEST(AdminApiStreams, PatchUnknownStreamIs404) {
    MgmtListener mgmt;
    auto res = mgmt.patch_json("/api/v1/streams/live_nope", R"({"name":"x"})");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 404);
}

TEST(AdminApiStreams, PatchDroppedEgressKeyRevokesLivePlayer) {
    MgmtListener mgmt;
    auto ingest = mgmt.registry.acquire_ingest("live_a", "test://pub");
    ASSERT_TRUE(ingest.stream);
    auto egress = mgmt.registry.acquire_egress("play_a");
    ASSERT_TRUE(egress.stream);
    auto player = egress.stream->open_consumer("play_a");

    auto res = mgmt.patch_json("/api/v1/streams/live_a", R"({"egress_keys":["play_b"]})");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200);

    EXPECT_TRUE(player->revoked());
    EXPECT_FALSE(mgmt.registry.acquire_egress("play_a").stream);
    mgmt.registry.release_ingest(ingest.stream);
}

TEST(AdminApiStreams, DeleteKicksPublisherAndRevokesPlayers) {
    MgmtListener mgmt;
    auto ingest = mgmt.registry.acquire_ingest("live_a", "test://pub");
    ASSERT_TRUE(ingest.stream);
    auto egress = mgmt.registry.acquire_egress("play_a");
    ASSERT_TRUE(egress.stream);
    auto player = egress.stream->open_consumer("play_a");

    auto res = mgmt.del("/api/v1/streams/live_a");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 204);

    EXPECT_TRUE(player->revoked());
    EXPECT_FALSE(ingest.stream->has_producer());
    EXPECT_FALSE(mgmt.ids->get("live_a").has_value());
}

TEST(AdminApiStreams, KeysWithSlashesRoundTrip) {
    MgmtListener mgmt;
    auto res = mgmt.get("/api/v1/streams/publish/live/abc1234");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200);
    EXPECT_EQ(json::parse(res->body)["name"], "Camera 2");
}

// ---- management api keys ---------------------------------------------------------

TEST(AdminApiKeys, CreatedPlaintextReturnedOnceAndNeverListed) {
    MgmtListener mgmt;
    auto created = mgmt.post_json("/api/v1/keys", R"({"name":"ci"})");
    ASSERT_TRUE(created);
    ASSERT_EQ(created->status, 201);
    const std::string plaintext = json::parse(created->body)["key"];
    ASSERT_FALSE(plaintext.empty());

    auto listed = mgmt.get("/api/v1/keys");
    ASSERT_TRUE(listed);
    ASSERT_EQ(listed->status, 200);
    EXPECT_EQ(listed->body.find(plaintext), std::string::npos);
    for (const auto& k : json::parse(listed->body)) EXPECT_FALSE(k.contains("key"));
}

TEST(AdminApiKeys, CreateWithoutNameIs400) {
    MgmtListener mgmt;
    auto res = mgmt.post_json("/api/v1/keys", R"({"label":"x"})");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400);
}

TEST(AdminApiKeys, DeleteUnknownIdIs404) {
    MgmtListener mgmt;
    auto res = mgmt.del("/api/v1/keys/987654");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 404);
}

TEST(AdminApiKeys, DeleteOverflowingIdIs404) {
    MgmtListener mgmt;
    auto res = mgmt.del("/api/v1/keys/99999999999999999999999999");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 404);
    EXPECT_EQ(error_code(res), "not_found");
}

TEST(AdminApiKeys, CreateThatFailsToPersistIs500) {
    MgmtListener mgmt;
    mgmt.storage->fail_writes = true;
    auto res = mgmt.post_json("/api/v1/keys", R"({"name":"ci"})");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 500);
    EXPECT_EQ(error_code(res), "storage_error");
}
