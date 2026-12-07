// Plugin events (RelayHostApi::events_open/emit_event): a plugin tells the
// others what it changed. The host names the event after the plugin, so no
// plugin can speak for the Relay or for another plugin, and the plugin decides
// what its data reveals; nobody reads another plugin's settings.
#include "core/actor.hpp"
#include "core/observer.hpp"
#include "core/stream_registry.hpp"
#include "ids/id_registry.hpp"
#include "plugin/host_api.hpp"
#include "plugin/settings_store.hpp"

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace relay;

namespace {

constexpr const char* kPluginA = "openirl.feature.access_control";
constexpr const char* kPluginB = "openirl.feature.webhooks";

struct Emitted {
    std::string plugin_id, type;
    std::int64_t stream_id;
    std::string data_json;
};

struct EventsFixture : ::testing::Test {
    std::shared_ptr<test::FakeStorage> storage = std::make_shared<test::FakeStorage>();
    core::StreamRegistry registry{core::StreamRegistry::Options{},
                                  std::make_shared<ids::IdRegistry>(storage)};
    std::vector<Emitted> emitted;
    std::unique_ptr<plugin::HostApiBridge> bridge;
    const RelayHostApi* api = nullptr;

    void SetUp() override {
        plugin::HostApiBridge::Callbacks cb;
        cb.on_emit_event = [this](const std::string& plugin_id, const std::string& type,
                                  std::int64_t stream_id, const std::string& data_json) {
            emitted.push_back({plugin_id, type, stream_id, data_json});
        };
        bridge = std::make_unique<plugin::HostApiBridge>(
            registry, std::map<std::string, std::string>{}, std::move(cb));
        api = bridge->api();
    }

    RelayEventSource* open_as(const std::string& plugin_id) {
        plugin::PluginInitScope scope(plugin_id);
        return api->events_open();
    }
};

struct EventRecorder : core::StreamObserver {
    std::vector<core::Event> events;
    void on_event(const core::Event& e) override { events.push_back(e); }
};

} // namespace

TEST_F(EventsFixture, OpenOutsideInitIsRefused) { EXPECT_EQ(api->events_open(), nullptr); }

TEST_F(EventsFixture, OpenWithoutAnEventSinkIsRefused) {
    plugin::HostApiBridge bare(registry, {}, {});
    plugin::PluginInitScope scope(kPluginA);
    EXPECT_EQ(bare.api()->events_open(), nullptr);
}

TEST_F(EventsFixture, EachPluginEmitsUnderItsOwnId) {
    RelayEventSource* a = open_as(kPluginA);
    RelayEventSource* b = open_as(kPluginB);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(a, b);
    {
        plugin::PluginInitScope again(kPluginA);
        EXPECT_EQ(api->events_open(), a); // stable within one plugin
    }

    ASSERT_EQ(api->emit_event(a, "rule.created", 5, R"({"rule":{"id":"r1"}})"), 0);
    ASSERT_EQ(api->emit_event(b, "hook.deleted", 0, nullptr), 0);

    ASSERT_EQ(emitted.size(), 2u);
    EXPECT_EQ(emitted[0].plugin_id, kPluginA);
    EXPECT_EQ(emitted[0].type, "rule.created");
    EXPECT_EQ(emitted[0].stream_id, 5);
    EXPECT_EQ(emitted[0].data_json, R"({"rule":{"id":"r1"}})");
    EXPECT_EQ(emitted[1].plugin_id, kPluginB);
    EXPECT_EQ(emitted[1].data_json, "{}"); // NULL: no data
}

TEST_F(EventsFixture, MalformedEventsAreRejected) {
    RelayEventSource* a = open_as(kPluginA);
    for (const char* type : {"", ".rule", "rule.", "rule..created", "Rule.created",
                             "rule created", "rule/created", static_cast<const char*>(nullptr)})
        EXPECT_NE(api->emit_event(a, type, 0, "{}"), 0) << (type ? type : "NULL");
    EXPECT_NE(api->emit_event(a, std::string(65, 'a').c_str(), 0, "{}"), 0);
    EXPECT_EQ(api->emit_event(a, std::string(64, 'a').c_str(), 0, "{}"), 0);

    for (const char* data : {"[]", "\"x\"", "{", "not json"})
        EXPECT_NE(api->emit_event(a, "rule.created", 0, data), 0) << data;
    const std::string big = R"({"x":")" + std::string(16 * 1024, 'a') + R"("})";
    EXPECT_NE(api->emit_event(a, "rule.created", 0, big.c_str()), 0);
    EXPECT_NE(api->emit_event(a, "rule.created", -1, "{}"), 0);

    EXPECT_EQ(emitted.size(), 1u); // only the 64-character type
}

TEST_F(EventsFixture, MadeUpOrRevokedSourcesAreRejected) {
    RelayEventSource* a = open_as(kPluginA);
    for (std::uintptr_t forged : {std::uintptr_t{0}, std::uintptr_t{1},
                                  reinterpret_cast<std::uintptr_t>(a) + 1})
        EXPECT_NE(api->emit_event(reinterpret_cast<RelayEventSource*>(forged), "x", 0, "{}"), 0);

    bridge->revoke_plugin(kPluginA);
    EXPECT_NE(api->emit_event(a, "rule.created", 0, "{}"), 0);
    RelayEventSource* reloaded = open_as(kPluginA);
    ASSERT_NE(reloaded, nullptr);
    EXPECT_NE(reloaded, a); // never reused
    EXPECT_TRUE(emitted.empty());
}

// The Relay prefixes the plugin's route namespace, fills in the stream's key
// for observers that match stats samples, and names the API key whose request
// the plugin was serving.
TEST(PluginEvents, AreNamedAfterThePluginAndCarryTheRequestsActor) {
    core::ObserverHub hub;
    auto recorder = std::make_shared<EventRecorder>();
    hub.add(recorder);
    const auto key_of = [](std::int64_t id) -> std::string { return id == 5 ? "live_e" : ""; };

    {
        core::ActorScope request("console (#2)");
        plugin::emit_plugin_event(hub, key_of, kPluginA, "rule.created", 5, R"({"n":1})");
    }
    plugin::emit_plugin_event(hub, key_of, "openirl.ingest.rist", "peer.lost", 9, "{}");

    ASSERT_EQ(recorder->events.size(), 2u);
    const auto& first = recorder->events[0];
    EXPECT_EQ(first.type, "access_control.rule.created");
    EXPECT_EQ(first.actor, "console (#2)");
    EXPECT_EQ(first.stream_id, 5);
    EXPECT_EQ(first.ingest_key, "live_e");
    EXPECT_EQ(first.data_json, R"({"n":1})");
    const auto& second = recorder->events[1];
    EXPECT_EQ(second.type, "ingest.rist.peer.lost");
    EXPECT_EQ(second.actor, "");
    EXPECT_EQ(second.ingest_key, ""); // a stream that is gone
}

// A plugin that answers events with events cannot loop forever.
TEST(PluginEvents, EventsRaisedByEventsStopAtAFixedDepth) {
    core::ObserverHub hub;
    struct Echo : core::StreamObserver {
        core::ObserverHub* hub = nullptr;
        int seen = 0;
        void on_event(const core::Event&) override {
            ++seen;
            plugin::emit_plugin_event(*hub, [](std::int64_t) { return std::string(); },
                                      kPluginA, "echo", 0, "{}");
        }
    };
    auto echo = std::make_shared<Echo>();
    echo->hub = &hub;
    hub.add(echo);

    EXPECT_TRUE(plugin::emit_plugin_event(hub, [](std::int64_t) { return std::string(); },
                                          kPluginA, "echo", 0, "{}"));
    EXPECT_EQ(echo->seen, plugin::kMaxEventDepth);
}
