#include "api/admin_controller.hpp"
#include "api/http_server.hpp"
#include "api/plugin_routes.hpp"
#include "core/stream_registry.hpp"
#include "ids/api_key_store.hpp"
#include "ids/id_registry.hpp"
#include "license/license_context.hpp"

#include "mgmt_listener.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>
#include <httplib.h>

#include <chrono>
#include <memory>
#include <string>
#include <vector>

using namespace relay::api;
using relay::test::MgmtListener;

TEST(RateLimiter, EnforcesPerCallerWindow) {
    RateLimiter limiter(3);
    EXPECT_TRUE(limiter.allow("a"));
    EXPECT_TRUE(limiter.allow("a"));
    EXPECT_TRUE(limiter.allow("a"));
    EXPECT_FALSE(limiter.allow("a"));
    // Separate caller, separate bucket.
    EXPECT_TRUE(limiter.allow("b"));
}

TEST(RateLimiter, ZeroDisables) {
    RateLimiter limiter(0);
    for (int i = 0; i < 1000; ++i) EXPECT_TRUE(limiter.allow("a"));
}

TEST(PrivateAddress, RecognizesPrivateRanges) {
    EXPECT_TRUE(is_private_address("127.0.0.1"));
    EXPECT_TRUE(is_private_address("10.1.2.3"));
    EXPECT_TRUE(is_private_address("192.168.65.1"));
    EXPECT_TRUE(is_private_address("172.16.0.1"));
    EXPECT_TRUE(is_private_address("172.31.255.255"));
    EXPECT_TRUE(is_private_address("169.254.1.1"));
    EXPECT_TRUE(is_private_address("::1"));
    EXPECT_TRUE(is_private_address("fd00::1"));
    EXPECT_TRUE(is_private_address("fe80::abcd"));
    EXPECT_TRUE(is_private_address("::ffff:192.168.1.5"));
}

TEST(PrivateAddress, CoversAllOfIpv6LinkLocalAndAnyCase) {
    EXPECT_TRUE(is_private_address("fe90::1"));
    EXPECT_TRUE(is_private_address("febf::1"));
    EXPECT_TRUE(is_private_address("FE80::1"));
    EXPECT_TRUE(is_private_address("::FFFF:10.0.0.1"));
    EXPECT_FALSE(is_private_address("fec0::1"));
    EXPECT_FALSE(is_private_address("fe8::1"));
}

TEST(PrivateAddress, RejectsPublicAndGarbage) {
    EXPECT_FALSE(is_private_address("8.8.8.8"));
    EXPECT_FALSE(is_private_address("172.32.0.1"));
    EXPECT_FALSE(is_private_address("11.0.0.1"));
    EXPECT_FALSE(is_private_address("2a00:1450::1"));
    EXPECT_FALSE(is_private_address("::ffff:8.8.8.8"));
    EXPECT_FALSE(is_private_address(""));
    EXPECT_FALSE(is_private_address("999.1.1.1"));
    EXPECT_FALSE(is_private_address("not-an-ip"));
}

// ---- plugin routes: their own namespace next to the built-in controllers -------

namespace {

constexpr const char* kHistoryPlugin = "openirl.feature.stats_history";
constexpr const char* kKickPlugin = "openirl.feature.kick";

// Echoes what the host hands a plugin route.
relay::core::ApiResponse echo_route(const relay::core::ApiRequest& req) {
    relay::core::ApiResponse resp;
    resp.body = nlohmann::json{{"method", req.method},
                               {"params", nlohmann::json::parse(req.params_json)},
                               {"query", req.query}}
                    .dump();
    return resp;
}

} // namespace

TEST(PluginRoutePattern, CompilesTheDocumentedSyntax) {
    auto entries = compile_plugin_route("/entries");
    ASSERT_TRUE(entries.has_value());
    EXPECT_EQ(entries->regex, "/entries");
    EXPECT_TRUE(entries->params.empty());

    // A stream key is the tail of the route and keeps its slashes.
    auto streams = compile_plugin_route("/streams/:ingest_key+");
    ASSERT_TRUE(streams.has_value());
    EXPECT_EQ(streams->regex, "/streams/(.+)");
    EXPECT_EQ(streams->params, std::vector<std::string>{"ingest_key"});

    auto mixed = compile_plugin_route("/players/:player_id/v1.0/streams/:ingest_key+");
    ASSERT_TRUE(mixed.has_value());
    EXPECT_EQ(mixed->regex, R"(/players/([^/]+)/v1\.0/streams/(.+))");
    EXPECT_EQ(mixed->params, (std::vector<std::string>{"player_id", "ingest_key"}));

    EXPECT_EQ(plugin_route_path(kKickPlugin, "/streams/:ingest_key+"),
              "/api/v1/plugins/kick/streams/:ingest_key+");
}

TEST(PluginRoutePattern, NamespaceIsTheShortenedManifestId) {
    // Feature plugins: the bare name.
    EXPECT_EQ(plugin_namespace("openirl.feature.kick"), "kick");
    EXPECT_EQ(plugin_namespace("openirl.feature.stats_history"), "stats_history");
    // Protocol plugins keep their kind, so the two rtmp plugins stay apart.
    EXPECT_EQ(plugin_namespace("openirl.ingest.rtmp"), "ingest.rtmp");
    EXPECT_EQ(plugin_namespace("openirl.egress.rtmp"), "egress.rtmp");
    // Anything else is left alone.
    EXPECT_EQ(plugin_namespace("acme.feature.kick"), "acme.feature.kick");
    EXPECT_EQ(plugin_route_path("openirl.ingest.rtmp", "/sessions"),
              "/api/v1/plugins/ingest.rtmp/sessions");
}

TEST(PluginRoutePattern, RejectsEverythingOutsideTheNamespaceSyntax) {
    std::string error;
    // The pre-namespace routes: absolute paths under the built-in resources.
    EXPECT_FALSE(compile_plugin_route("/api/v1/streams/:ingest_key/kick", &error));
    EXPECT_NE(error.find("/api/v1/plugins/"), std::string::npos) << error;
    EXPECT_FALSE(compile_plugin_route("/api/v1/audit"));

    EXPECT_FALSE(compile_plugin_route(""));
    EXPECT_FALSE(compile_plugin_route("/"));
    EXPECT_FALSE(compile_plugin_route("entries"));
    EXPECT_FALSE(compile_plugin_route("/entries/"));
    EXPECT_FALSE(compile_plugin_route("/a//b"));
    EXPECT_FALSE(compile_plugin_route("/../streams"));
    // No raw regex, no query, no encoded tricks.
    EXPECT_FALSE(compile_plugin_route("/streams/(.+)"));
    EXPECT_FALSE(compile_plugin_route("/streams?x=1"));
    EXPECT_FALSE(compile_plugin_route("/streams/%2e%2e"));
    // Parameters.
    EXPECT_FALSE(compile_plugin_route("/streams/:"));
    EXPECT_FALSE(compile_plugin_route("/streams/:1key"));
    EXPECT_FALSE(compile_plugin_route("/streams/:key/:key"));
    // A key (or any greedy capture) is never followed by more path.
    EXPECT_FALSE(compile_plugin_route("/streams/:ingest_key+/kick", &error));
    EXPECT_NE(error.find("last segment"), std::string::npos) << error;
}

TEST(PluginRouter, RejectsBadRegistrations) {
    PluginRouter router;
    std::string error;
    EXPECT_FALSE(router.add("", "GET", "/entries", &echo_route, &error));
    EXPECT_FALSE(router.add("openirl.feature.", "GET", "/entries", &echo_route, &error));
    EXPECT_FALSE(router.add("../x", "GET", "/entries", &echo_route, &error));
    EXPECT_FALSE(router.add("a/b", "GET", "/entries", &echo_route, &error));
    EXPECT_FALSE(router.add(kKickPlugin, "TRACE", "/entries", &echo_route, &error));
    EXPECT_NE(error.find("TRACE"), std::string::npos) << error;
    EXPECT_FALSE(router.add(kKickPlugin, "POST", "/api/v1/streams/:ingest_key/kick",
                            &echo_route, &error));
    EXPECT_TRUE(router.add(kKickPlugin, "POST", "/streams/:ingest_key+", &echo_route, &error));

    // A second id that shortens to the same name cannot take over the namespace.
    EXPECT_FALSE(router.add("feature.kick", "GET", "/other", &echo_route, &error));
    EXPECT_NE(error.find("already belongs to plugin 'openirl.feature.kick'"), std::string::npos)
        << error;
    // The owner itself may keep adding routes.
    EXPECT_TRUE(router.add(kKickPlugin, "GET", "/other", &echo_route, &error));
}

TEST(PluginRouter, ServesPluginRoutesInTheirNamespace) {
    MgmtListener mgmt;
    ASSERT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:ingest_key+", &echo_route));
    ASSERT_TRUE(mgmt.plugins.add(kKickPlugin, "POST", "/streams/:ingest_key+", &echo_route));

    const auto history =
        mgmt.get("/api/v1/plugins/stats_history/streams/live_a?points=240");
    ASSERT_TRUE(history);
    EXPECT_EQ(history->status, 200);
    auto body = nlohmann::json::parse(history->body);
    EXPECT_EQ(body["method"], "GET");
    EXPECT_EQ(body["params"]["ingest_key"], "live_a");
    EXPECT_EQ(body["query"], "points=240");

    // Same pattern, other plugin, other method: namespaces do not mix.
    const auto kick = mgmt.post("/api/v1/plugins/kick/streams/live_a");
    ASSERT_TRUE(kick);
    EXPECT_EQ(kick->status, 200);
    EXPECT_EQ(nlohmann::json::parse(kick->body)["method"], "POST");

    const auto wrong_method = mgmt.get("/api/v1/plugins/kick/streams/live_a");
    ASSERT_TRUE(wrong_method);
    EXPECT_EQ(wrong_method->status, 404);
}

TEST(PluginRouter, RemovingAPluginDropsOnlyItsRoutes) {
    MgmtListener mgmt;
    ASSERT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:ingest_key+", &echo_route));
    ASSERT_TRUE(mgmt.plugins.add(kKickPlugin, "POST", "/streams/:ingest_key+", &echo_route));

    mgmt.plugins.remove_plugin(kHistoryPlugin);

    const auto history = mgmt.get("/api/v1/plugins/stats_history/streams/live_a");
    ASSERT_TRUE(history);
    EXPECT_EQ(history->status, 404);
    const auto kick = mgmt.post("/api/v1/plugins/kick/streams/live_a");
    ASSERT_TRUE(kick);
    EXPECT_EQ(kick->status, 200);

    // The namespace is free again for a reload of the same plugin.
    EXPECT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:ingest_key+", &echo_route));
}

TEST(PluginRouter, KeysWithSlashesWorkOnBothSides) {
    MgmtListener mgmt;
    ASSERT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:ingest_key+", &echo_route));
    ASSERT_TRUE(mgmt.plugins.add(kKickPlugin, "POST", "/streams/:ingest_key+", &echo_route));

    // The plugin routes receive a path-like key whole.
    const auto history = mgmt.get(
        "/api/v1/plugins/stats_history/streams/publish/live/abc1234");
    ASSERT_TRUE(history);
    EXPECT_EQ(history->status, 200);
    EXPECT_EQ(nlohmann::json::parse(history->body)["params"]["ingest_key"],
              "publish/live/abc1234");
    const auto kick =
        mgmt.post("/api/v1/plugins/kick/streams/publish/live/abc1234");
    ASSERT_TRUE(kick);
    EXPECT_EQ(nlohmann::json::parse(kick->body)["params"]["ingest_key"],
              "publish/live/abc1234");

    // And the built-in mapping route still owns everything below
    // /api/v1/streams/, slashes included: nothing shadows it.
    const auto mapping = mgmt.get("/api/v1/streams/publish/live/abc1234");
    ASSERT_TRUE(mapping);
    EXPECT_EQ(mapping->status, 200);
    EXPECT_EQ(nlohmann::json::parse(mapping->body)["ingest_key"], "publish/live/abc1234");

    // The old plugin paths are plain (unknown) keys again.
    const auto old_history = mgmt.get("/api/v1/streams/live_a/stats/history");
    ASSERT_TRUE(old_history);
    EXPECT_EQ(old_history->status, 404);
    EXPECT_NE(old_history->body.find("unknown ingest key"), std::string::npos);
}

TEST(PluginRouter, OneSegmentParametersStopAtASlash) {
    MgmtListener mgmt;
    ASSERT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/entries/:id", &echo_route));

    const auto one = mgmt.get("/api/v1/plugins/stats_history/entries/42");
    ASSERT_TRUE(one);
    EXPECT_EQ(one->status, 200);
    EXPECT_EQ(nlohmann::json::parse(one->body)["params"]["id"], "42");

    const auto two = mgmt.get("/api/v1/plugins/stats_history/entries/4/2");
    ASSERT_TRUE(two);
    EXPECT_EQ(two->status, 404);
}

TEST(PluginRouter, UnknownPluginOrRouteIs404AndTheNamespaceIsBehindAuth) {
    MgmtListener mgmt;
    ASSERT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:ingest_key+", &echo_route));

    for (const char* path : {"/api/v1/plugins/nope/streams/live_a",
                             "/api/v1/plugins/stats_history/other",
                             "/api/v1/plugins/stats_history"}) {
        const auto missing = mgmt.get(path);
        ASSERT_TRUE(missing) << path;
        EXPECT_EQ(missing->status, 404) << path;
        EXPECT_NE(missing->body.find("not_found"), std::string::npos) << path;
    }

    const auto anon = mgmt.get(
        "/api/v1/plugins/stats_history/streams/live_a", /*authed=*/false);
    ASSERT_TRUE(anon);
    EXPECT_EQ(anon->status, 401);
}

TEST(PluginRouter, ARouteCanBeAddedAndReplacedWhileServing) {
    MgmtListener mgmt;
    const char* path = "/api/v1/plugins/stats_history/streams/live_a";

    const auto before = mgmt.get(path);
    ASSERT_TRUE(before);
    EXPECT_EQ(before->status, 404);

    ASSERT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:ingest_key+", &echo_route));
    const auto loaded = mgmt.get(path);
    ASSERT_TRUE(loaded);
    EXPECT_EQ(loaded->status, 200);

    // A reloaded plugin registers the same route again: the new handler wins,
    // the old one (code that may be unloaded by then) is never called again.
    ASSERT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:ingest_key+",
                                 [](const relay::core::ApiRequest&) {
                                     relay::core::ApiResponse resp;
                                     resp.body = "{\"reloaded\":true}";
                                     return resp;
                                 }));
    const auto reloaded = mgmt.get(path);
    ASSERT_TRUE(reloaded);
    EXPECT_EQ(reloaded->body, "{\"reloaded\":true}");
}
