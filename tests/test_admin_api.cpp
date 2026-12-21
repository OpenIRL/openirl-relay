// Management REST API: input validation, error shapes, auth and the effect
// of mapping changes on live sessions.
#include "core/actor.hpp"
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

// The management API addresses a stream by its id, never by a key.
std::string stream_path(const MgmtListener& mgmt, const std::string& ingest_key) {
    return "/api/v1/streams/" + std::to_string(mgmt.ids->get(ingest_key)->id);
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
    // "Bearer " reaches the server trimmed to "Bearer"; httplib clients refuse to
    // send a header value with trailing whitespace.
    auto res = mgmt.get_with("/api/v1/streams", {{"Authorization", "Bearer"}});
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
    auto res = mgmt.patch_json(stream_path(mgmt, "live_a"), R"({"name":false})");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 400);
    EXPECT_EQ(mgmt.ids->get("live_a")->name, "Camera 1");
}

TEST(AdminApiStreams, PatchDuplicateEgressKeysInRequestIs409) {
    MgmtListener mgmt;
    auto res = mgmt.patch_json(stream_path(mgmt, "live_a"),
                               R"({"egress_keys":["play_y","play_y"]})");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 409);
    EXPECT_EQ(mgmt.ids->get("live_a")->egress_keys, std::vector<std::string>{"play_a"});
}

TEST(AdminApiStreams, PatchUnknownStreamIs404) {
    MgmtListener mgmt;
    auto res = mgmt.patch_json("/api/v1/streams/999", R"({"name":"x"})");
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

    auto res = mgmt.patch_json(stream_path(mgmt, "live_a"), R"({"egress_keys":["play_b"]})");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200);

    EXPECT_TRUE(player->revoked());
    EXPECT_FALSE(mgmt.registry.acquire_egress("play_a").stream);
    mgmt.registry.release_ingest(ingest.stream);
}

TEST(AdminApiStreams, PlayerKeysCarryIdsThatStayWithTheKey) {
    MgmtListener mgmt;
    const auto path = stream_path(mgmt, "live_a");
    auto res = mgmt.get(path);
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200);
    auto body = json::parse(res->body);
    ASSERT_EQ(body["player_keys"].size(), 1u);
    EXPECT_EQ(body["player_keys"][0]["key"], "play_a");
    const auto id = body["player_keys"][0]["id"].get<std::int64_t>();
    EXPECT_GT(id, 0);

    res = mgmt.patch_json(path, R"({"egress_keys":["play_z","play_a"]})");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200);
    body = json::parse(res->body);
    EXPECT_EQ(body["egress_keys"], json({"play_a", "play_z"}));
    ASSERT_EQ(body["player_keys"].size(), 2u);
    EXPECT_EQ(body["player_keys"][0], json({{"id", id}, {"key", "play_a"}}));
    EXPECT_GT(body["player_keys"][1]["id"].get<std::int64_t>(), id);
}

TEST(AdminApiStreams, DeleteKicksPublisherAndRevokesPlayers) {
    MgmtListener mgmt;
    auto ingest = mgmt.registry.acquire_ingest("live_a", "test://pub");
    ASSERT_TRUE(ingest.stream);
    auto egress = mgmt.registry.acquire_egress("play_a");
    ASSERT_TRUE(egress.stream);
    auto player = egress.stream->open_consumer("play_a");

    auto res = mgmt.del(stream_path(mgmt, "live_a"));
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 204);

    EXPECT_TRUE(player->revoked());
    EXPECT_FALSE(ingest.stream->has_producer());
    EXPECT_FALSE(mgmt.ids->get("live_a").has_value());
}

TEST(AdminApiStreams, KeysWithSlashesRoundTrip) {
    MgmtListener mgmt;
    auto res = mgmt.get(stream_path(mgmt, "publish/live/abc1234"));
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200);
    EXPECT_EQ(json::parse(res->body)["name"], "Camera 2");
    EXPECT_EQ(json::parse(res->body)["ingest_key"], "publish/live/abc1234");
}

TEST(AdminApiStreams, ListAndCreateReportTheId) {
    MgmtListener mgmt;
    auto created = mgmt.post_json("/api/v1/streams", R"({"name":"Cam"})");
    ASSERT_TRUE(created);
    ASSERT_EQ(created->status, 201);
    const auto body = json::parse(created->body);
    ASSERT_TRUE(body["id"].is_number_integer());
    EXPECT_EQ(body["id"], mgmt.ids->get(body["ingest_key"])->id);

    auto list = mgmt.get("/api/v1/streams");
    ASSERT_TRUE(list);
    for (const auto& stream : json::parse(list->body))
        EXPECT_EQ(stream["id"], mgmt.ids->get(stream["ingest_key"])->id);
}

TEST(AdminApiStreams, GetByIdReturnsTheStream) {
    MgmtListener mgmt;
    auto res = mgmt.get(stream_path(mgmt, "live_a"));
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200);
    EXPECT_EQ(json::parse(res->body)["ingest_key"], "live_a");
}

TEST(AdminApiStreams, PatchByIdRenames) {
    MgmtListener mgmt;
    auto res = mgmt.patch_json(stream_path(mgmt, "live_a"), R"({"name":"Renamed"})");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200);
    EXPECT_EQ(mgmt.ids->get("live_a")->name, "Renamed");
}

// Keys are credentials and stay out of paths: a key where the id belongs is
// an unknown stream, also for keys that look like an id.
TEST(AdminApiStreams, KeysInThePathAreNotFound) {
    MgmtListener mgmt;
    ASSERT_EQ(mgmt.ids->create("Numeric", "12345", {"play_numeric"}).error,
              relay::ids::IdRegistry::CreateResult::Error::kNone);

    for (const std::string path : {"/api/v1/streams/live_a",
                                   "/api/v1/streams/publish/live/abc1234",
                                   "/api/v1/streams/12345"}) {
        auto get = mgmt.get(path);
        ASSERT_TRUE(get) << path;
        EXPECT_EQ(get->status, 404) << path;
        auto patch = mgmt.patch_json(path, R"({"name":"x"})");
        ASSERT_TRUE(patch) << path;
        EXPECT_EQ(patch->status, 404) << path;
        auto del = mgmt.del(path);
        ASSERT_TRUE(del) << path;
        EXPECT_EQ(del->status, 404) << path;
    }
    EXPECT_EQ(mgmt.ids->get("live_a")->name, "Camera 1");
    EXPECT_TRUE(mgmt.ids->get("12345").has_value());
}

TEST(AdminApiStreams, MalformedIdsAreNotFound) {
    MgmtListener mgmt;
    for (const std::string id : {"0", "-1", "+1", "01x", "1.0", "99999999999999999999999"}) {
        auto res = mgmt.get("/api/v1/streams/" + id);
        ASSERT_TRUE(res) << id;
        EXPECT_EQ(res->status, 404) << id;
        EXPECT_EQ(error_code(res), "not_found") << id;
    }
}

TEST(AdminApiStreams, DeletedIdIsGoneForGood) {
    MgmtListener mgmt;
    const auto path = stream_path(mgmt, "live_a");
    auto del = mgmt.del(path);
    ASSERT_TRUE(del);
    ASSERT_EQ(del->status, 204);

    auto again = mgmt.del(path);
    ASSERT_TRUE(again);
    EXPECT_EQ(again->status, 404);
    auto get = mgmt.get(path);
    ASSERT_TRUE(get);
    EXPECT_EQ(get->status, 404);
}

namespace {

struct EventRecorder : relay::core::StreamObserver {
    std::vector<relay::core::Event> events;
    void on_event(const relay::core::Event& e) override { events.push_back(e); }
};

} // namespace

// Every stream change reaches the plugins as an event from the API key that
// made it, with the stream's id; the data names the stream but never carries a
// key. A change that fails sends nothing.
TEST(AdminApiStreams, ChangesAreEventsWithTheStreamId) {
    MgmtListener mgmt;
    auto recorder = std::make_shared<EventRecorder>();
    mgmt.observers.add(recorder);

    auto created = mgmt.post_json("/api/v1/streams", R"({"name":"Cam 3","ingest_key":"live_c"})");
    ASSERT_EQ(created->status, 201);
    const auto id = json::parse(created->body)["id"].get<std::int64_t>();
    const auto path = "/api/v1/streams/" + std::to_string(id);
    ASSERT_EQ(mgmt.patch_json(path, R"({"name":"Cam three"})")->status, 200);
    ASSERT_EQ(mgmt.del(path)->status, 204);
    ASSERT_EQ(mgmt.del(path)->status, 404);
    ASSERT_EQ(mgmt.del("/api/v1/streams/999")->status, 404);

    ASSERT_EQ(recorder->events.size(), 3u);
    const char* types[] = {"stream.created", "stream.updated", "stream.deleted"};
    for (std::size_t i = 0; i < 3; ++i) {
        const auto& e = recorder->events[i];
        EXPECT_EQ(e.type, types[i]);
        EXPECT_EQ(e.actor, "test (#" + std::to_string(mgmt.keys.list()[0].id) + ")");
        EXPECT_EQ(e.stream_id, id);
        EXPECT_EQ(e.ingest_key, "live_c");
    }
    EXPECT_EQ(json::parse(recorder->events[0].data_json), (json{{"name", "Cam 3"}}));
    EXPECT_EQ(json::parse(recorder->events[1].data_json),
              (json{{"name", "Cam three"},
                    {"changes", {{"name", {{"from", "Cam 3"}, {"to", "Cam three"}}}}}}));
    EXPECT_EQ(json::parse(recorder->events[2].data_json), (json{{"name", "Cam three"}}));
}

// An update names what changed: egress keys only by how many came and went,
// since they are credentials. Nothing changed, nothing listed.
TEST(AdminApiStreams, AnUpdateCountsEgressKeysWithoutNamingThem) {
    MgmtListener mgmt;
    auto recorder = std::make_shared<EventRecorder>();
    mgmt.observers.add(recorder);
    const auto id = mgmt.ids->get("live_a")->id;
    const auto path = "/api/v1/streams/" + std::to_string(id);

    ASSERT_EQ(mgmt.patch_json(path, R"({"egress_keys":["play_new1","play_new2"]})")->status, 200);
    ASSERT_EQ(mgmt.patch_json(path, R"({"name":"Camera 1"})")->status, 200);

    ASSERT_EQ(recorder->events.size(), 2u);
    EXPECT_EQ(json::parse(recorder->events[0].data_json),
              (json{{"name", "Camera 1"},
                    {"changes", {{"egress_keys", {{"added", 2}, {"removed", 1}}}}}}));
    EXPECT_EQ(recorder->events[0].data_json.find("play_"), std::string::npos);
    EXPECT_EQ(json::parse(recorder->events[1].data_json), (json{{"name", "Camera 1"}, {"changes", json::object()}}));
}

// A plugin route runs as the key that called it, so what the plugin causes
// (a kick, a settings change, its own events) names that key.
TEST(AdminApiActor, PluginRoutesRunAsTheCallingKey) {
    MgmtListener mgmt;
    std::string seen = "<unset>";
    ASSERT_TRUE(mgmt.plugins.add("openirl.feature.kick", "POST", "/who",
                                 [&](const relay::core::ApiRequest&) {
                                     seen = relay::core::current_actor();
                                     return relay::core::ApiResponse{204, "", ""};
                                 }));

    ASSERT_EQ(mgmt.post("/api/v1/plugins/kick/who")->status, 204);
    EXPECT_EQ(seen, "test (#" + std::to_string(mgmt.keys.list()[0].id) + ")");
}

TEST(AdminApiKeys, CreatingAndRevokingAKeyAreEvents) {
    MgmtListener mgmt;
    auto recorder = std::make_shared<EventRecorder>();
    mgmt.observers.add(recorder);

    auto created = mgmt.post_json("/api/v1/keys", R"({"name":"ci"})");
    ASSERT_EQ(created->status, 201);
    const auto body = json::parse(created->body);
    const auto id = body["id"].get<std::int64_t>();
    ASSERT_EQ(mgmt.del("/api/v1/keys/" + std::to_string(id))->status, 204);

    ASSERT_EQ(recorder->events.size(), 2u);
    EXPECT_EQ(recorder->events[0].type, "apikey.created");
    EXPECT_EQ(json::parse(recorder->events[0].data_json), (json{{"id", id}, {"name", "ci"}}));
    EXPECT_EQ(recorder->events[0].data_json.find(body["key"].get<std::string>()),
              std::string::npos); // never the plaintext key
    EXPECT_EQ(recorder->events[1].type, "apikey.deleted");
    EXPECT_EQ(json::parse(recorder->events[1].data_json), (json{{"id", id}}));
    for (const auto& e : recorder->events) {
        EXPECT_EQ(e.actor, "test (#" + std::to_string(mgmt.keys.list()[0].id) + ")");
        EXPECT_EQ(e.stream_id, 0);
        EXPECT_EQ(e.ingest_key, "");
    }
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
