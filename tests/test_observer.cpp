// Feature-plugin hooks: the ObserverHub fan-out, the registry
// driving stream lifecycle + stats samples through it, and the plugin-host C
// ABI wrappers for observers and management routes.
#include "core/actor.hpp"
#include "core/observer.hpp"
#include "core/stream_registry.hpp"
#include "ids/id_registry.hpp"
#include "plugin/host_api.hpp"

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <thread>

using namespace relay;
using namespace std::chrono_literals;

namespace {

std::shared_ptr<ids::IdRegistry> make_ids() {
    auto ids = std::make_shared<ids::IdRegistry>(std::make_shared<test::FakeStorage>());
    ids->create("Camera 1", "live_a", {"play_a"});
    return ids;
}

core::StreamRegistry::Options fast_opts() {
    core::StreamRegistry::Options o;
    o.ring_capacity_ms = 1000;
    o.publisher_exit_delay_s = 0;
    o.idle_timeout_s = 0;
    return o;
}

// Records everything an observer sees; an event as
// "type actor#stream_id key data_json" (actor "-" for the Relay itself).
struct RecordingObserver : core::StreamObserver {
    std::mutex mutex;
    std::vector<std::string> events;
    std::vector<core::StatsSample> samples;

    void on_event(const core::Event& e) override {
        std::lock_guard l(mutex);
        events.push_back(e.type + " " + (e.actor.empty() ? "-" : e.actor) + "#" +
                         std::to_string(e.stream_id) + " " + e.ingest_key + " " + e.data_json);
    }
    void on_stats_sample(const core::StatsSample& s) override {
        std::lock_guard l(mutex);
        samples.push_back(s);
    }
    std::vector<std::string> seen() {
        std::lock_guard l(mutex);
        return events;
    }
};

} // namespace

TEST(ObserverHub, FansOutToEveryObserver) {
    core::ObserverHub hub;
    auto a = std::make_shared<RecordingObserver>();
    auto b = std::make_shared<RecordingObserver>();
    hub.add(a);
    hub.add(b);

    hub.emit({"stream.online", "", 3, "live_a", "{}"});
    hub.emit({"stream.deleted", "api", 3, "live_a", R"({"name":"Cam"})"});
    core::StatsSample s;
    s.ingest_key = "live_a";
    s.bitrate_kbps = 4200;
    hub.stats_sample(s);

    const std::vector<std::string> both{"stream.online -#3 live_a {}",
                                        R"(stream.deleted api#3 live_a {"name":"Cam"})"};
    EXPECT_EQ(a->seen(), both); // in order, to every observer
    EXPECT_EQ(b->seen(), both);
    ASSERT_EQ(a->samples.size(), 1u);
    EXPECT_EQ(a->samples[0].bitrate_kbps, 4200u);
}

TEST(ObserverHub, EmptyByDefault) {
    core::ObserverHub hub;
    EXPECT_TRUE(hub.empty());
    hub.add(std::make_shared<RecordingObserver>());
    EXPECT_FALSE(hub.empty());
}

TEST(ObserverHub, RemovedObserverGetsNoCallbacks) {
    core::ObserverHub hub;
    auto kept = std::make_shared<RecordingObserver>();
    auto removed = std::make_shared<RecordingObserver>();
    hub.add(kept);
    hub.add(removed);

    hub.remove(removed);
    hub.emit({"stream.online", "", 1, "live_a", "{}"});

    EXPECT_EQ(kept->seen().size(), 1u);
    EXPECT_TRUE(removed->seen().empty());
}

TEST(StreamRegistryObservers, LifecycleAndStatsSamples) {
    core::ObserverHub hub;
    auto obs = std::make_shared<RecordingObserver>();
    hub.add(obs);

    core::StreamRegistry::Options opts;
    opts.publisher_exit_delay_s = 0;
    opts.idle_timeout_s = 0;
    core::StreamRegistry registry(opts, make_ids());
    registry.set_observers(&hub);

    auto acquired = registry.acquire_ingest("live_a", "test://peer");
    ASSERT_TRUE(acquired.stream);
    EXPECT_EQ(obs->seen(),
              (std::vector<std::string>{
                  R"(connection.accepted -#1 live_a {"direction":"ingest","remote_addr":""})",
                  "stream.online -#1 live_a {}"}));

    // A publisher stats update should surface as a sample on the next janitor
    // tick (1 s cadence).
    core::PublisherStats ps;
    ps.bitrate_kbps = 5000;
    ps.uptime_s = 3;
    acquired.stream->update_publisher_stats(ps);
    ASSERT_TRUE(test::wait_until([&] {
        std::lock_guard l(obs->mutex);
        for (const auto& s : obs->samples)
            if (s.ingest_key == "live_a" && s.bitrate_kbps == 5000) return true;
        return false;
    }));
    {
        std::lock_guard l(obs->mutex);
        bool saw = false;
        for (const auto& s : obs->samples) {
            if (s.ingest_key != "live_a" || s.bitrate_kbps != 5000) continue;
            saw = true;
            EXPECT_EQ(s.stream_id, 1);
            // Single path: a connection-level rtt and no per-link detail.
            EXPECT_GE(s.rtt_ms, 0.0);
            EXPECT_FALSE(s.peers_json.has_value());
        }
        EXPECT_TRUE(saw);
    }

    registry.release_ingest(acquired.stream);
    EXPECT_EQ(obs->seen().back(), R"(stream.offline -#1 live_a {"reason":"disconnected"})");

    // A kicked publisher goes offline with its reason.
    acquired = registry.acquire_ingest("live_a", "test://peer");
    ASSERT_TRUE(acquired.stream);
    ASSERT_TRUE(registry.kick_stream("live_a"));
    EXPECT_EQ(obs->seen().back(), R"(stream.offline -#1 live_a {"reason":"kicked"})");
}

// A kick made while serving an API request names that request's key as the
// actor; what publishers do on their own stays the Relay's.
TEST(StreamRegistryObservers, AKickNamesTheKeyThatAskedForIt) {
    core::ObserverHub hub;
    auto obs = std::make_shared<RecordingObserver>();
    hub.add(obs);
    core::StreamRegistry registry(fast_opts(), make_ids());
    registry.set_observers(&hub);

    auto acquired = registry.acquire_ingest("live_a", "test://peer");
    ASSERT_TRUE(acquired.stream);
    {
        core::ActorScope request("console (#2)");
        ASSERT_TRUE(registry.kick_stream("live_a"));
    }
    EXPECT_EQ(obs->seen().back(), R"(stream.offline console (#2)#1 live_a {"reason":"kicked"})");

    acquired = registry.acquire_ingest("live_a", "test://peer");
    ASSERT_TRUE(acquired.stream);
    EXPECT_EQ(obs->seen().back(), "stream.online -#1 live_a {}");
}

TEST(Actor, ScopesNestAndRestore) {
    EXPECT_EQ(core::current_actor(), "");
    {
        core::ActorScope outer(core::api_key_actor(2, "console"));
        EXPECT_EQ(core::current_actor(), "console (#2)");
        {
            core::ActorScope inner("");
            EXPECT_EQ(core::current_actor(), "");
        }
        EXPECT_EQ(core::current_actor(), "console (#2)");
    }
    EXPECT_EQ(core::current_actor(), "");
}

TEST(StreamRegistryObservers, BondedSamplesCarryPeersJson) {
    core::ObserverHub hub;
    auto obs = std::make_shared<RecordingObserver>();
    hub.add(obs);

    core::StreamRegistry registry(fast_opts(), make_ids());
    registry.set_observers(&hub);

    auto acquired = registry.acquire_ingest("live_a", "test://peer");
    ASSERT_TRUE(acquired.stream);

    core::PublisherStats ps;
    ps.bitrate_kbps = 8000;
    ps.throughput_kbps = 8300;
    core::PeerStats a;
    a.connection_id = "a3f2b1c0";
    a.bitrate_kbps = 5000;
    a.throughput_kbps = 5200;
    a.rtt_ms = 38.5;
    core::PeerStats b; // a transport without a per-link payload rate (RIST)
    b.connection_id = "b7e4d9f1";
    b.throughput_kbps = 3100;
    b.rtt_ms = 71.0;
    ps.peers = {a, b};
    acquired.stream->update_publisher_stats(ps);
    ASSERT_TRUE(test::wait_until([&] {
        std::lock_guard l(obs->mutex);
        for (const auto& s : obs->samples)
            if (s.ingest_key == "live_a" && s.bitrate_kbps == 8000) return true;
        return false;
    }));

    std::optional<core::StatsSample> sample;
    {
        std::lock_guard l(obs->mutex);
        for (const auto& s : obs->samples)
            if (s.ingest_key == "live_a" && s.bitrate_kbps == 8000) sample = s;
    }
    registry.release_ingest(acquired.stream);

    ASSERT_TRUE(sample.has_value());
    // Bonded: no group rtt, the links carry theirs.
    EXPECT_LT(sample->rtt_ms, 0.0);
    ASSERT_TRUE(sample->peers_json.has_value());
    const auto peers = nlohmann::json::parse(*sample->peers_json);
    ASSERT_TRUE(peers.is_array());
    ASSERT_EQ(peers.size(), 2u);
    EXPECT_EQ(peers[0]["connection_id"], "a3f2b1c0");
    EXPECT_EQ(peers[0]["bitrate"], 5000);
    EXPECT_EQ(peers[0]["throughput"], 5200);
    EXPECT_DOUBLE_EQ(peers[0]["rtt"].get<double>(), 38.5);
    EXPECT_EQ(peers[1]["connection_id"], "b7e4d9f1");
    EXPECT_FALSE(peers[1].contains("bitrate")); // not measured: omitted, not 0
    EXPECT_DOUBLE_EQ(peers[1]["rtt"].get<double>(), 71.0);
}

// ---- C ABI wrappers ---------------------------------------------------------

namespace {

// Minimal plugin-side observer counting callbacks through the C vtable.
struct CObserverState {
    int samples = 0;
    std::vector<std::string> events; // "type actor#id key data"
    std::int64_t last_sample_stream = 0;
    std::uint32_t last_bitrate = 0;
};

// The C vtable's create() takes no argument; tests hand it their state here.
CObserverState* g_observer_state = nullptr;

void cobs_event(void* self, const RelayEvent* e) {
    static_cast<CObserverState*>(self)->events.push_back(
        std::string(e->type) + " " + e->actor + "#" + std::to_string(e->stream_id) + " " +
        e->ingest_key + " " + e->data_json);
}
void cobs_sample(void* self, const RelayStatsSample* sample) {
    auto* s = static_cast<CObserverState*>(self);
    s->samples++;
    s->last_sample_stream = sample->stream_id;
    s->last_bitrate = sample->bitrate_kbps;
}

} // namespace

TEST(HostApiObserverWrapper, ForwardsAllCallbacks) {
    CObserverState state;
    g_observer_state = &state;
    RelayObserverVtable vt{};
    vt.create = [] { return static_cast<void*>(g_observer_state); };
    vt.destroy = [](void*) {};
    vt.on_event = &cobs_event;
    vt.on_stats_sample = &cobs_sample;

    {
        auto observer = plugin::wrap_observer_vtable(vt);
        observer->on_event({"stream.online", "", 7, "live_x", "{}"});
        core::StatsSample s;
        s.stream_id = 7;
        s.bitrate_kbps = 999;
        observer->on_stats_sample(s);

        core::ObserverHub hub;
        hub.add(observer);
        hub.emit({"apikey.created", "api", 0, "", R"({"id":3,"name":"ci"})"});
    }
    g_observer_state = nullptr;

    EXPECT_EQ(state.events, (std::vector<std::string>{
                                "stream.online #7 live_x {}",
                                R"(apikey.created api#0  {"id":3,"name":"ci"})"}));
    EXPECT_EQ(state.samples, 1);
    EXPECT_EQ(state.last_sample_stream, 7);
    EXPECT_EQ(state.last_bitrate, 999u);
}

// ---- route registration is attributed to the initializing plugin ------------------

namespace {

void* croute_create() { return nullptr; }
void croute_destroy(void*) {}
void croute_handle(void*, const RelayApiRequest*, relay_api_respond_fn respond, void* token) {
    respond(token, 200, "application/json", "{}", 2);
}

} // namespace

TEST(HostApiBridgeRoutes, RegistersUnderTheIdOfThePluginBeingInitialized) {
    core::StreamRegistry registry(fast_opts(), make_ids());

    struct Registered {
        std::string plugin_id, method, pattern;
    };
    std::vector<Registered> registered;
    plugin::HostApiBridge::Callbacks callbacks;
    callbacks.on_register_api_route = [&](const std::string& plugin_id,
                                          const std::string& method,
                                          const std::string& pattern, core::ApiRouteHandler) {
        registered.push_back({plugin_id, method, pattern});
        return true;
    };
    plugin::HostApiBridge bridge(registry, {}, std::move(callbacks));

    RelayApiRouteVtable vt{&croute_create, &croute_destroy, &croute_handle};

    // Outside init() the host cannot tell whose namespace the route belongs to.
    EXPECT_NE(bridge.api()->register_api_route("GET", "/entries", &vt), 0);
    EXPECT_TRUE(registered.empty());

    {
        // What the PluginHost opens around manifest->init().
        const plugin::PluginInitScope scope("openirl.feature.audit_log");
        EXPECT_EQ(bridge.api()->register_api_route("GET", "/entries", &vt), 0);
    }
    ASSERT_EQ(registered.size(), 1u);
    EXPECT_EQ(registered[0].plugin_id, "openirl.feature.audit_log");
    EXPECT_EQ(registered[0].method, "GET");
    EXPECT_EQ(registered[0].pattern, "/entries");

    // The scope ends with init().
    EXPECT_NE(bridge.api()->register_api_route("GET", "/entries", &vt), 0);
    EXPECT_EQ(registered.size(), 1u);
}

TEST(HostApiBridgeEndpoints, ForwardsValidAdvertisementsOnly) {
    core::StreamRegistry registry(fast_opts(), make_ids());

    std::vector<core::PublicEndpoint> advertised;
    plugin::HostApiBridge::Callbacks callbacks;
    callbacks.on_advertise_endpoint = [&](core::PublicEndpoint e) {
        advertised.push_back(std::move(e));
    };
    plugin::HostApiBridge bridge(registry, {}, std::move(callbacks));
    const auto advertise = bridge.api()->advertise_endpoint;

    const RelayEndpoint ok{"rtmp", "ingest", 1935, "rtmp://{host}:{port}/live/{key}",
                           "Publish via RTMP"};
    EXPECT_EQ(advertise(&ok), 0);
    const RelayEndpoint no_description{"rtmp", "egress", 1936, "rtmp://{host}:{port}/{key}",
                                       nullptr};
    EXPECT_EQ(advertise(&no_description), 0);

    const RelayEndpoint no_key{"rtmp", "ingest", 1935, "rtmp://{host}:{port}/live", nullptr};
    const RelayEndpoint bad_port{"rtmp", "ingest", 0, "rtmp://{host}/{key}", nullptr};
    const RelayEndpoint bad_direction{"rtmp", "both", 1935, "rtmp://{host}/{key}", nullptr};
    const RelayEndpoint no_protocol{nullptr, "ingest", 1935, "rtmp://{host}/{key}", nullptr};
    EXPECT_NE(advertise(&no_key), 0);
    EXPECT_NE(advertise(&bad_port), 0);
    EXPECT_NE(advertise(&bad_direction), 0);
    EXPECT_NE(advertise(&no_protocol), 0);
    EXPECT_NE(advertise(nullptr), 0);

    ASSERT_EQ(advertised.size(), 2u);
    EXPECT_EQ(advertised[0].protocol, "rtmp");
    EXPECT_EQ(advertised[0].direction, "ingest");
    EXPECT_EQ(advertised[0].port, 1935);
    EXPECT_EQ(advertised[0].url_template, "rtmp://{host}:{port}/live/{key}");
    EXPECT_EQ(advertised[0].description, "Publish via RTMP");
    EXPECT_EQ(advertised[1].direction, "egress");
    EXPECT_EQ(advertised[1].description, "");
}

// ---- admission filter + kick ------------------------------------------------

namespace {

// Denies egress from one blocked address; allows everything else.
struct BlockAddrFilter : core::AdmissionFilter {
    std::string blocked;
    int calls = 0;
    bool admit(const std::string& direction, const std::string&, const std::string&,
               std::int64_t, std::int64_t, const std::string& remote_addr) override {
        ++calls;
        if (direction == "egress" && remote_addr == blocked) return false;
        return true;
    }
};

} // namespace

TEST(StreamRegistryAdmission, FilterDeniesBeforeAuthorizer) {
    core::StreamRegistry registry(fast_opts(), make_ids());
    auto filter = std::make_shared<BlockAddrFilter>();
    filter->blocked = "10.0.0.9";
    registry.add_admission_filter(filter);

    // Denied origin: fails closed with kNotAuthorized, never reaching the live
    // check (the stream isn't even live here).
    auto blocked = registry.acquire_egress("play_a", "10.0.0.9");
    EXPECT_FALSE(blocked.stream);
    EXPECT_EQ(blocked.reason, core::DenyReason::kNotAuthorized);

    // A different origin passes admission (then fails as not-live, as expected).
    auto allowed = registry.acquire_egress("play_a", "10.0.0.1");
    EXPECT_FALSE(allowed.stream);
    EXPECT_EQ(allowed.reason, core::DenyReason::kNotLive);
    EXPECT_GE(filter->calls, 2);
}

TEST(StreamRegistryKick, DropsLivePublisher) {
    core::StreamRegistry registry(fast_opts(), make_ids());
    auto acquired = registry.acquire_ingest("live_a", "srt://peer", "10.0.0.1");
    ASSERT_TRUE(acquired.stream);
    EXPECT_TRUE(registry.find_live("live_a"));

    EXPECT_TRUE(registry.kick_stream("live_a"));
    // Stream is gone and its ring closed (consumers would end).
    EXPECT_FALSE(registry.find_live("live_a"));
    EXPECT_FALSE(registry.kick_stream("live_a")); // idempotent: nothing live now
}

TEST(HostApiAdmissionWrapper, ForwardsAndFailsClosed) {
    RelayAdmissionVtable vt{};
    struct S { int calls = 0; };
    static int last_calls = 0;
    vt.create = [] { return static_cast<void*>(new S()); };
    vt.destroy = [](void* s) { delete static_cast<S*>(s); };
    static std::int64_t last_stream_id = 0;
    static std::int64_t last_player_key_id = 0;
    vt.admit = [](void* s, const char* dir, const char*, const char*, std::int64_t stream_id,
                  std::int64_t player_key_id, const char* addr) -> int {
        static_cast<S*>(s)->calls++;
        last_calls = static_cast<S*>(s)->calls;
        last_stream_id = stream_id;
        last_player_key_id = player_key_id;
        // Deny ingest from 1.2.3.4.
        return (std::string(dir) == "ingest" && std::string(addr) == "1.2.3.4") ? 1 : 0;
    };
    auto filter = plugin::wrap_admission_vtable(vt);
    EXPECT_FALSE(filter->admit("ingest", "k", "k", 7, 0, "1.2.3.4"));
    EXPECT_EQ(last_stream_id, 7);
    EXPECT_TRUE(filter->admit("egress", "k", "s", 0, 0, "1.2.3.4"));
    EXPECT_EQ(last_stream_id, 0);
    EXPECT_TRUE(filter->admit("egress", "p", "s", 9, 42, "9.9.9.9"));
    EXPECT_EQ(last_player_key_id, 42);
    EXPECT_EQ(last_calls, 3);
}

namespace {

// Records what admission saw; denies one address in both directions.
struct RecordingFilter : core::AdmissionFilter {
    // "direction key ingest_key#stream_id addr", "/player_key_id" after the
    // stream id when there is one.
    std::vector<std::string> seen;
    bool admit(const std::string& direction, const std::string& key,
               const std::string& ingest_key, std::int64_t stream_id, std::int64_t player_key_id,
               const std::string& remote_addr) override {
        seen.push_back(direction + " " + key + " " + ingest_key + "#" +
                       std::to_string(stream_id) +
                       (player_key_id ? "/" + std::to_string(player_key_id) : "") + " " +
                       remote_addr);
        return remote_addr != "203.0.113.9";
    }
};

} // namespace

// Plugin adapters (RTMP, RIST) hand the peer IP to the host, and admission
// filters see it exactly as SRT's does; the calls without an address still
// pass "" (unknown).
TEST(HostApiAdmission, PluginAdaptersPassThePeerAddress) {
    core::StreamRegistry registry(fast_opts(), make_ids());
    auto filter = std::make_shared<RecordingFilter>();
    registry.add_admission_filter(filter);
    plugin::HostApiBridge bridge(registry, {}, {});
    const RelayHostApi* api = bridge.api();
    ASSERT_NE(api->authorize_ingest_from, nullptr);
    ASSERT_NE(api->authorize_egress_from, nullptr);

    RelayStream* stream = nullptr;
    EXPECT_NE(api->authorize_ingest_from("live_a", "RTMP publisher", "203.0.113.9", &stream), 0);
    EXPECT_EQ(stream, nullptr);
    EXPECT_FALSE(registry.find_live("live_a"));
    EXPECT_NE(api->authorize_egress_from("play_a", "203.0.113.9", &stream), 0);

    ASSERT_EQ(api->authorize_ingest_from("live_a", "RTMP publisher", "198.51.100.1", &stream), 0);
    ASSERT_NE(stream, nullptr);
    RelayStream* player = nullptr;
    ASSERT_EQ(api->authorize_egress_from("play_a", "2001:db8::1", &player), 0);
    api->stream_release(player);
    api->stream_release(stream);

    RelayStream* unknown = nullptr;
    ASSERT_EQ(api->authorize_ingest_from("live_a", "RIST publisher", nullptr, &unknown), 0);
    api->stream_release(unknown);
    ASSERT_EQ(api->authorize_ingest("live_a", "old call", &unknown), 0);
    api->stream_release(unknown);

    EXPECT_EQ(filter->seen, (std::vector<std::string>{
                                "ingest live_a live_a#1 203.0.113.9",
                                "egress play_a live_a#1/1 203.0.113.9",
                                "ingest live_a live_a#1 198.51.100.1",
                                "egress play_a live_a#1/1 2001:db8::1", "ingest live_a live_a#1 ",
                                "ingest live_a live_a#1 "}));
}

// The filter learns which stream a key belongs to, by key and by id (a player
// key resolves to its stream), so per-stream rules work for players too. A key that does not
// resolve reaches the filter with no stream, and a client the filter denies is
// told "not authorized" whether its key exists or not.
TEST(StreamRegistryAdmission, FilterSeesTheStreamAndHidesKeyValidity) {
    core::StreamRegistry registry(fast_opts(), make_ids());
    auto filter = std::make_shared<RecordingFilter>();
    registry.add_admission_filter(filter);

    EXPECT_EQ(registry.acquire_egress("play_a", "198.51.100.1").reason,
              core::DenyReason::kNotLive);
    EXPECT_EQ(registry.acquire_ingest("live_nope", "t", "198.51.100.1").reason,
              core::DenyReason::kNotFound);
    EXPECT_EQ(registry.acquire_ingest("live_nope", "t", "203.0.113.9").reason,
              core::DenyReason::kNotAuthorized);
    EXPECT_EQ(registry.acquire_egress("play_nope", "203.0.113.9").reason,
              core::DenyReason::kNotAuthorized);
    EXPECT_EQ(filter->seen,
              (std::vector<std::string>{"egress play_a live_a#1/1 198.51.100.1",
                                        "ingest live_nope #0 198.51.100.1",
                                        "ingest live_nope #0 203.0.113.9",
                                        "egress play_nope #0 203.0.113.9"}));
}

// A plugin drops the players of one player key by the key's id; the key
// stays valid and other keys' players stay.
TEST(HostApiKick, DropsThePlayersOfOnePlayerKey) {
    auto ids = make_ids();
    ids::IdRegistry::UpdateSpec spec;
    spec.egress_keys = std::vector<std::string>{"play_a", "play_b"};
    const auto mapping = ids->update("live_a", spec).mapping;
    ASSERT_EQ(mapping.egress_key_ids.size(), 2u);
    core::StreamRegistry registry(fast_opts(), ids);
    plugin::HostApiBridge bridge(registry, {}, {});
    const RelayHostApi* api = bridge.api();
    ASSERT_NE(api->kick_player_key, nullptr);

    auto ingest = registry.acquire_ingest("live_a", "test://pub");
    ASSERT_TRUE(ingest.stream);
    auto a = registry.acquire_egress("play_a");
    auto b = registry.acquire_egress("play_b");
    ASSERT_TRUE(a.stream && b.stream);
    auto player_a = a.stream->open_consumer("play_a");
    auto player_b = b.stream->open_consumer("play_b");

    EXPECT_EQ(api->kick_player_key(mapping.id, mapping.egress_key_ids[0]), 1);
    EXPECT_TRUE(player_a->revoked());
    EXPECT_FALSE(player_b->revoked());
    EXPECT_TRUE(registry.acquire_egress("play_a").stream); // the key still works
    EXPECT_EQ(api->kick_player_key(mapping.id, mapping.egress_key_ids[0]), 0);
    EXPECT_LT(api->kick_player_key(mapping.id, 999), 0);
    EXPECT_LT(api->kick_player_key(999, mapping.egress_key_ids[1]), 0);
    registry.release_ingest(ingest.stream);
}

TEST(HostApiObserverWrapper, SelfLifetimeAndCounts) {
    CObserverState state;
    g_observer_state = &state;
    static int destroyed = 0;
    destroyed = 0;
    RelayObserverVtable vt{};
    vt.create = [] { return static_cast<void*>(g_observer_state); };
    vt.destroy = [](void* self) {
        EXPECT_EQ(self, g_observer_state);
        destroyed++;
    };
    vt.on_event = &cobs_event;
    vt.on_stats_sample = &cobs_sample;

    {
        auto observer = plugin::wrap_observer_vtable(vt);
        observer->on_event({"stream.online", "", 1, "live_z", "{}"});
        core::StatsSample s;
        s.bitrate_kbps = 1234;
        observer->on_stats_sample(s);
        EXPECT_EQ(destroyed, 0);
    }
    g_observer_state = nullptr;

    EXPECT_EQ(destroyed, 1);
    EXPECT_EQ(state.events.size(), 1u);
    EXPECT_EQ(state.samples, 1);
    EXPECT_EQ(state.last_bitrate, 1234u);
}

// A plugin taps a live stream by id: it reads what the publisher pushes from
// the newest data on, is no player (not counted, not revoked by key, does not
// keep the stream), and ends with the publisher.
TEST(HostApiTap, ReadsALiveStreamByIdWithoutCountingAsAPlayer) {
    core::StreamRegistry registry(fast_opts(), make_ids());
    plugin::HostApiBridge bridge(registry, {}, {});
    const RelayHostApi* api = bridge.api();
    ASSERT_NE(api->stream_tap_open, nullptr);
    EXPECT_EQ(api->stream_tap_open(1), nullptr); // no publisher yet
    EXPECT_EQ(api->stream_tap_open(0), nullptr);
    EXPECT_EQ(api->stream_tap_open(99), nullptr);

    RelayStream* producer = nullptr;
    ASSERT_EQ(api->authorize_ingest("live_a", "test://peer", &producer), 0);
    const std::uint8_t before[] = {9};
    api->stream_push(producer, before, sizeof(before));
    RelayConsumer* tap = api->stream_tap_open(1);
    ASSERT_NE(tap, nullptr);
    const auto live = registry.find_live("live_a");
    ASSERT_TRUE(live);
    EXPECT_EQ(live->consumer_count(), 0);

    const std::uint8_t a[] = {1, 2}, b[] = {3};
    api->stream_push(producer, a, sizeof(a));
    api->stream_push(producer, b, sizeof(b));
    std::uint8_t buf[8];
    ASSERT_EQ(api->consumer_next(tap, buf, sizeof(buf), 100), 2); // from the newest data on
    EXPECT_EQ(buf[0], 1);
    ASSERT_EQ(api->consumer_next(tap, buf, sizeof(buf), 100), 1);
    EXPECT_EQ(buf[0], 3);
    EXPECT_EQ(api->consumer_next(tap, buf, sizeof(buf), 0), 0);

    EXPECT_EQ(registry.revoke_egress(""), 0); // a tap holds no key
    bool players_seen = false;
    for (const auto& info : registry.live_snapshot())
        if (info.ingest_key == "live_a") players_seen = info.consumers != 0;
    EXPECT_FALSE(players_seen);

    api->stream_release(producer);
    registry.teardown_expired(); // only a tap is left: torn down like an unwatched stream
    int last = 0;
    for (int i = 0; i < 50 && last >= 0; ++i) last = api->consumer_next(tap, buf, sizeof(buf), 20);
    EXPECT_LT(last, 0);
    api->consumer_close(tap);
}

TEST(HostApiBridgeConsumer, ReportsLagEvents) {
    auto opts = fast_opts();
    opts.ring_capacity_ms = 50;
    core::StreamRegistry registry(opts, make_ids());
    plugin::HostApiBridge bridge(registry, {}, {});
    const RelayHostApi* api = bridge.api();

    RelayStream* producer = nullptr;
    ASSERT_EQ(api->authorize_ingest("live_a", "test://peer", &producer), 0);
    RelayStream* stream = nullptr;
    ASSERT_EQ(api->authorize_egress("play_a", &stream), 0);
    RelayConsumer* consumer = api->consumer_open(stream);
    ASSERT_NE(consumer, nullptr);
    EXPECT_EQ(api->consumer_lag_events(consumer), 0u);

    const std::uint8_t a[] = {1}, b[] = {2}, c[] = {3};
    api->stream_push(producer, a, sizeof(a));
    std::this_thread::sleep_for(100ms); // `a` expires before the consumer reads it
    api->stream_push(producer, b, sizeof(b));
    api->stream_push(producer, c, sizeof(c));

    std::uint8_t buf[8];
    ASSERT_EQ(api->consumer_next(consumer, buf, sizeof(buf), 0), 1);
    EXPECT_EQ(buf[0], 2);
    EXPECT_EQ(api->consumer_lag_events(consumer), 1u);
    ASSERT_EQ(api->consumer_next(consumer, buf, sizeof(buf), 0), 1);
    EXPECT_EQ(buf[0], 3);
    EXPECT_EQ(api->consumer_lag_events(consumer), 1u);

    api->consumer_close(consumer);
    api->stream_release(stream);
    api->stream_release(producer);
}
