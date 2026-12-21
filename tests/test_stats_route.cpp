// Public stats listener: keyed by player key, open, rate-limited.
#include "api/http_server.hpp"
#include "api/stats_controller.hpp"
#include "core/stream_registry.hpp"
#include "ids/id_registry.hpp"

#include "test_support.hpp"

#include <gtest/gtest.h>
#include <httplib.h>
#include <nlohmann/json.hpp>

#include <memory>
#include <string>

using namespace relay;
using json = nlohmann::json;

namespace {

struct PublicListener {
    std::shared_ptr<ids::IdRegistry> ids =
        std::make_shared<ids::IdRegistry>(std::make_shared<test::FakeStorage>());
    core::StreamRegistry registry{core::StreamRegistry::Options{}, ids};
    api::StatsController stats{registry};
    std::unique_ptr<api::HttpServer> server;

    explicit PublicListener(int rate_limit = 0) {
        ids->create("Camera 1", "live_a", {"play_a"});
        api::HttpServer::Options o;
        o.bind = "127.0.0.1";
        o.port = 0;
        o.rate_limit_per_min = rate_limit;
        o.name = "test-public";
        server = std::make_unique<api::HttpServer>(o);
        stats.mount(server->routes());
        server->start();
    }

    httplib::Result get(const std::string& path) {
        httplib::Client client("127.0.0.1", server->port());
        return client.Get(path);
    }
};

} // namespace

TEST(StatsRoute, UnknownPlayerKeyIs404WithErrorShape) {
    PublicListener pub;
    auto res = pub.get("/stats/play_nope");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 404);
    auto body = json::parse(res->body);
    EXPECT_EQ(body["status"], "error");
}

TEST(StatsRoute, IngestKeyIsNotAccepted) {
    PublicListener pub;
    auto res = pub.get("/stats/live_a");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 404);
}

TEST(StatsRoute, OfflinePublisherHasNoPublisherKey) {
    PublicListener pub;
    auto res = pub.get("/stats/play_a");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200);
    auto body = json::parse(res->body);
    EXPECT_EQ(body["status"], "ok");
    EXPECT_FALSE(body.contains("publisher"));
}

TEST(StatsRoute, LivePublisherServesItsStats) {
    PublicListener pub;
    auto ingest = pub.registry.acquire_ingest("live_a", "test://pub");
    ASSERT_TRUE(ingest.stream);
    core::PublisherStats s;
    s.bitrate_kbps = 4500;
    s.rtt_ms = 21.5;
    ingest.stream->update_publisher_stats(s);

    auto res = pub.get("/stats/play_a");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200);
    auto body = json::parse(res->body);
    ASSERT_TRUE(body.contains("publisher"));
    EXPECT_EQ(body["publisher"]["bitrate"], 4500);
    EXPECT_DOUBLE_EQ(body["publisher"]["rtt"].get<double>(), 21.5);
    pub.registry.release_ingest(ingest.stream);
}

TEST(StatsRoute, ResponsesAreNeverCached) {
    PublicListener pub;
    auto res = pub.get("/stats/play_a");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->get_header_value("Cache-Control"), "no-store");
}

TEST(StatsRoute, CallerOverTheLimitGets429) {
    PublicListener pub(2);
    ASSERT_EQ(pub.get("/stats/play_a")->status, 200);
    ASSERT_EQ(pub.get("/stats/play_a")->status, 200);
    auto res = pub.get("/stats/play_a");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 429);
}

TEST(StatsRoute, OverlongPathIs414BeforeRouting) {
    PublicListener listener;
    const auto res = listener.get("/stats/" + std::string(4000, 'A'));
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 414);
    // The listener still serves.
    const auto after = listener.get("/stats/play_a");
    ASSERT_TRUE(after);
    EXPECT_EQ(after->status, 200);
}

TEST(StatsRoute, LongestKeyIsServed) {
    PublicListener listener;
    const auto res = listener.get("/stats/" + std::string(512, 'k'));
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 404);
}

TEST(StatsRoute, PublicListenerIsReadOnly) {
    PublicListener listener;
    httplib::Client client("127.0.0.1", listener.server->port());
    const auto res = client.Post("/stats/play_a", std::string(64 * 1024, 'x'), "text/plain");
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 405);
    const auto put = client.Put("/x", "y", "text/plain");
    ASSERT_TRUE(put);
    EXPECT_EQ(put->status, 405);
}
