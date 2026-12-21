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

#include <pthread.h>

#include <atomic>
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

// ---- request limits ---------------------------------------------------------------

TEST(HttpLimits, ManagementBodyAboveTheLimitIs413) {
    MgmtListener mgmt;
    const auto res = mgmt.post_json("/api/v1/streams", std::string(kMaxManagementBody + 1, ' '));
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 413);
}

TEST(HttpLimits, HealthIsOpenForGetOnly) {
    MgmtListener mgmt;
    const auto get = mgmt.get("/health", /*authed=*/false);
    ASSERT_TRUE(get);
    EXPECT_EQ(get->status, 200);
    const auto post = mgmt.post("/health", /*authed=*/false);
    ASSERT_TRUE(post);
    EXPECT_EQ(post->status, 401);
}

TEST(HttpLimits, OverlongManagementPathIs414) {
    MgmtListener mgmt;
    const auto res = mgmt.get("/api/v1/streams/" + std::string(kMaxPathLength, '1'));
    ASSERT_TRUE(res);
    EXPECT_EQ(res->status, 414);
}

#ifdef __linux__
// Route patterns are std::regex, which recurses per path character: the workers
// must not run on a small default thread stack (musl: 128 KiB).
TEST(HttpLimits, WorkersRunOnTheConfiguredStack) {
    HttpServer::Options o;
    o.bind = "127.0.0.1";
    o.port = 0;
    o.rate_limit_per_min = 0;
    o.name = "test-stack";
    HttpServer server(o);
    std::atomic<std::size_t> stack{0};
    server.routes().Get("/stack", [&](const httplib::Request&, httplib::Response& res) {
        pthread_attr_t attr;
        std::size_t size = 0;
        if (pthread_getattr_np(pthread_self(), &attr) == 0) {
            pthread_attr_getstacksize(&attr, &size);
            pthread_attr_destroy(&attr);
        }
        stack = size;
        res.set_content("ok", "text/plain");
    });
    server.start();
    httplib::Client client("127.0.0.1", server.port());
    const auto res = client.Get("/stack");
    ASSERT_TRUE(res);
    EXPECT_EQ(stack.load(), kWorkerStackBytes);
    server.stop();
}
#endif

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
    EXPECT_FALSE(entries->stream);

    // A stream is addressed by its id, one segment, anywhere in the path.
    auto streams = compile_plugin_route("/streams/:stream_id");
    ASSERT_TRUE(streams.has_value());
    EXPECT_EQ(streams->regex, "/streams/([^/]+)");
    EXPECT_EQ(streams->params, std::vector<std::string>{"stream_id"});
    EXPECT_TRUE(streams->stream);

    auto below = compile_plugin_route("/streams/:stream_id/players/:player_id");
    ASSERT_TRUE(below.has_value());
    EXPECT_EQ(below->regex, "/streams/([^/]+)/players/([^/]+)");
    EXPECT_EQ(below->params, (std::vector<std::string>{"stream_id", "player_id"}));

    auto greedy = compile_plugin_route("/files/v1.0/:path+");
    ASSERT_TRUE(greedy.has_value());
    EXPECT_EQ(greedy->regex, R"(/files/v1\.0/(.+))");
    EXPECT_EQ(greedy->params, std::vector<std::string>{"path"});

    EXPECT_EQ(plugin_route_path(kKickPlugin, "/streams/:stream_id"),
              "/api/v1/plugins/kick/streams/:stream_id");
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
    // A greedy capture is never followed by more path.
    EXPECT_FALSE(compile_plugin_route("/files/:path+/meta", &error));
    EXPECT_NE(error.find("last segment"), std::string::npos) << error;
    // Keys are credentials and stay out of paths: the host fills ingest_key
    // from :stream_id, a plugin cannot capture it.
    for (const char* key_route : {"/streams/:ingest_key+", "/streams/:ingest_key"}) {
        EXPECT_FALSE(compile_plugin_route(key_route, &error)) << key_route;
        EXPECT_NE(error.find(":stream_id"), std::string::npos) << error;
    }
    EXPECT_FALSE(compile_plugin_route("/streams/:stream_id+", &error));
    EXPECT_NE(error.find("one segment"), std::string::npos) << error;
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
    EXPECT_TRUE(router.add(kKickPlugin, "POST", "/streams/:stream_id", &echo_route, &error));

    // A second id that shortens to the same name cannot take over the namespace.
    EXPECT_FALSE(router.add("feature.kick", "GET", "/other", &echo_route, &error));
    EXPECT_NE(error.find("already belongs to plugin 'openirl.feature.kick'"), std::string::npos)
        << error;
    // The owner itself may keep adding routes.
    EXPECT_TRUE(router.add(kKickPlugin, "GET", "/other", &echo_route, &error));
}

TEST(PluginRouter, ServesPluginRoutesInTheirNamespace) {
    MgmtListener mgmt;
    ASSERT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:stream_id", &echo_route));
    ASSERT_TRUE(mgmt.plugins.add(kKickPlugin, "POST", "/streams/:stream_id", &echo_route));
    const auto id = std::to_string(mgmt.ids->get("live_a")->id);

    const auto history =
        mgmt.get("/api/v1/plugins/stats_history/streams/" + id + "?points=240");
    ASSERT_TRUE(history);
    EXPECT_EQ(history->status, 200);
    auto body = nlohmann::json::parse(history->body);
    EXPECT_EQ(body["method"], "GET");
    EXPECT_EQ(body["params"]["stream_id"], id);
    EXPECT_EQ(body["params"]["ingest_key"], "live_a");
    EXPECT_EQ(body["query"], "points=240");

    // Same pattern, other plugin, other method: namespaces do not mix.
    const auto kick = mgmt.post("/api/v1/plugins/kick/streams/" + id);
    ASSERT_TRUE(kick);
    EXPECT_EQ(kick->status, 200);
    EXPECT_EQ(nlohmann::json::parse(kick->body)["method"], "POST");

    const auto wrong_method = mgmt.get("/api/v1/plugins/kick/streams/" + id);
    ASSERT_TRUE(wrong_method);
    EXPECT_EQ(wrong_method->status, 404);
}

TEST(PluginRouter, RemovingAPluginDropsOnlyItsRoutes) {
    MgmtListener mgmt;
    ASSERT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:stream_id", &echo_route));
    ASSERT_TRUE(mgmt.plugins.add(kKickPlugin, "POST", "/streams/:stream_id", &echo_route));
    const auto id = std::to_string(mgmt.ids->get("live_a")->id);

    mgmt.plugins.remove_plugin(kHistoryPlugin);

    const auto history = mgmt.get("/api/v1/plugins/stats_history/streams/" + id);
    ASSERT_TRUE(history);
    EXPECT_EQ(history->status, 404);
    const auto kick = mgmt.post("/api/v1/plugins/kick/streams/" + id);
    ASSERT_TRUE(kick);
    EXPECT_EQ(kick->status, 200);

    // The namespace is free again for a reload of the same plugin.
    EXPECT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:stream_id", &echo_route));
}

TEST(PluginRouter, AStreamIdReachesThePluginWithItsKey) {
    MgmtListener mgmt;
    ASSERT_TRUE(mgmt.plugins.add(kKickPlugin, "POST", "/streams/:stream_id/players/:player",
                                 &echo_route));
    const auto id = std::to_string(mgmt.ids->get("publish/live/abc1234")->id);

    // A path-like key arrives whole, though the path holds only the id.
    const auto kick = mgmt.post("/api/v1/plugins/kick/streams/" + id + "/players/7");
    ASSERT_TRUE(kick);
    ASSERT_EQ(kick->status, 200);
    const auto params = nlohmann::json::parse(kick->body)["params"];
    EXPECT_EQ(params["ingest_key"], "publish/live/abc1234");
    EXPECT_EQ(params["stream_id"], id);
    EXPECT_EQ(params["player"], "7");
}

TEST(PluginRouter, AnUnknownStreamNeverReachesThePlugin) {
    MgmtListener mgmt;
    int calls = 0;
    ASSERT_TRUE(mgmt.plugins.add(kKickPlugin, "POST", "/streams/:stream_id",
                                 [&calls](const relay::core::ApiRequest& req) {
                                     ++calls;
                                     return echo_route(req);
                                 }));
    const auto deleted = mgmt.ids->get("live_a")->id;
    ASSERT_TRUE(mgmt.ids->remove("live_a"));

    for (const std::string& stream : {std::to_string(deleted), std::string("999"),
                                     std::string("live_a"), std::string("0"),
                                     std::string("-1"), std::string("01")}) {
        const auto kick = mgmt.post("/api/v1/plugins/kick/streams/" + stream);
        ASSERT_TRUE(kick) << stream;
        EXPECT_EQ(kick->status, 404) << stream;
        EXPECT_NE(kick->body.find("unknown stream"), std::string::npos) << stream;
    }
    // A key with slashes does not even match the one-segment route.
    const auto slashes = mgmt.post("/api/v1/plugins/kick/streams/publish/live/abc1234");
    ASSERT_TRUE(slashes);
    EXPECT_EQ(slashes->status, 404);
    EXPECT_EQ(calls, 0);
}

TEST(PluginRouter, BuiltInStreamRoutesAreNotShadowed) {
    MgmtListener mgmt;
    ASSERT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:stream_id", &echo_route));

    // The built-in mapping route addresses streams by id; nothing shadows it.
    const auto id = mgmt.ids->get("publish/live/abc1234")->id;
    const auto mapping = mgmt.get("/api/v1/streams/" + std::to_string(id));
    ASSERT_TRUE(mapping);
    EXPECT_EQ(mapping->status, 200);
    EXPECT_EQ(nlohmann::json::parse(mapping->body)["ingest_key"], "publish/live/abc1234");

    // The old plugin paths below a stream are not routes.
    const auto old_history = mgmt.get("/api/v1/streams/live_a/stats/history");
    ASSERT_TRUE(old_history);
    EXPECT_EQ(old_history->status, 404);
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
    ASSERT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:stream_id", &echo_route));

    for (const char* path : {"/api/v1/plugins/nope/streams/1",
                             "/api/v1/plugins/stats_history/other",
                             "/api/v1/plugins/stats_history"}) {
        const auto missing = mgmt.get(path);
        ASSERT_TRUE(missing) << path;
        EXPECT_EQ(missing->status, 404) << path;
        EXPECT_NE(missing->body.find("not_found"), std::string::npos) << path;
    }

    const auto anon = mgmt.get(
        "/api/v1/plugins/stats_history/streams/1", /*authed=*/false);
    ASSERT_TRUE(anon);
    EXPECT_EQ(anon->status, 401);
}

TEST(PluginRouter, ARouteCanBeAddedAndReplacedWhileServing) {
    MgmtListener mgmt;
    const std::string path =
        "/api/v1/plugins/stats_history/streams/" + std::to_string(mgmt.ids->get("live_a")->id);

    const auto before = mgmt.get(path);
    ASSERT_TRUE(before);
    EXPECT_EQ(before->status, 404);

    ASSERT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:stream_id", &echo_route));
    const auto loaded = mgmt.get(path);
    ASSERT_TRUE(loaded);
    EXPECT_EQ(loaded->status, 200);

    // A reloaded plugin registers the same route again: the new handler wins,
    // the old one (code that may be unloaded by then) is never called again.
    ASSERT_TRUE(mgmt.plugins.add(kHistoryPlugin, "GET", "/streams/:stream_id",
                                 [](const relay::core::ApiRequest&) {
                                     relay::core::ApiResponse resp;
                                     resp.body = "{\"reloaded\":true}";
                                     return resp;
                                 }));
    const auto reloaded = mgmt.get(path);
    ASSERT_TRUE(reloaded);
    EXPECT_EQ(reloaded->body, "{\"reloaded\":true}");
}

// ---- rate-limit key ---------------------------------------------------------------

namespace {
httplib::Request request_from(const std::string& peer, const std::string& forwarded) {
    httplib::Request req;
    req.remote_addr = peer;
    if (!forwarded.empty()) req.set_header("X-Forwarded-For", forwarded);
    return req;
}
} // namespace

TEST(CallerKey, BehindTheProxyTheLastForwardedElementCounts) {
    // The proxy appends the address it saw; what comes before is the client's.
    EXPECT_EQ(caller_key(request_from("172.18.0.2", "6.6.6.6, 203.0.113.7")), "203.0.113.7");
    EXPECT_EQ(caller_key(request_from("172.18.0.2", "203.0.113.7")), "203.0.113.7");
    EXPECT_EQ(caller_key(request_from("172.18.0.2", "2001:db8::1")), "2001:db8::1");
}

TEST(CallerKey, ForwardedHeaderFromAPublicPeerOrNoAddressIsIgnored) {
    EXPECT_EQ(caller_key(request_from("198.51.100.1", "203.0.113.7")), "198.51.100.1");
    EXPECT_EQ(caller_key(request_from("172.18.0.2", "")), "172.18.0.2");
    EXPECT_EQ(caller_key(request_from("172.18.0.2", "1.2.3.4, not-an-ip")), "172.18.0.2");
    EXPECT_EQ(caller_key(request_from("172.18.0.2", "1.2.3.4, " + std::string(100, '1'))),
              "172.18.0.2");
}

TEST(RateLimiter, NewCallersShareABucketOnceTheTableIsFull) {
    RateLimiter limiter(2);
    for (std::size_t i = 0; i < RateLimiter::kMaxCallers; ++i)
        ASSERT_TRUE(limiter.allow("caller-" + std::to_string(i)));
    // Further callers land in one shared bucket.
    EXPECT_TRUE(limiter.allow("late-1"));
    EXPECT_TRUE(limiter.allow("late-2"));
    EXPECT_FALSE(limiter.allow("late-3"));
    // Callers already in the table keep their own bucket.
    EXPECT_TRUE(limiter.allow("caller-0"));
}
