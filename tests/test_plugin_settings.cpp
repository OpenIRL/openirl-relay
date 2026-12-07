// Per-plugin settings (RelayHostApi::settings_open/load/store): every plugin
// reaches its own document only. The plugin id comes from the init() scope,
// never from the plugin, and a handle that was not issued to a loaded plugin
// is rejected. A change reaches every plugin as an event that names the
// plugin, never the document.
#include "core/actor.hpp"
#include "core/observer.hpp"
#include "core/stream_registry.hpp"
#include "ids/id_registry.hpp"
#include "plugin/host_api.hpp"
#include "plugin/settings_store.hpp"

#include "test_support.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace relay;

namespace {

constexpr const char* kPluginA = "openirl.feature.access_control";
constexpr const char* kPluginB = "openirl.feature.webhooks";

struct EventRecorder : core::StreamObserver {
    std::vector<core::Event> events;
    void on_event(const core::Event& e) override { events.push_back(e); }
};

struct SettingsFixture : ::testing::Test {
    std::shared_ptr<test::FakeStorage> storage = std::make_shared<test::FakeStorage>();
    core::ObserverHub observers;
    std::shared_ptr<EventRecorder> recorder = std::make_shared<EventRecorder>();
    core::StreamRegistry registry{core::StreamRegistry::Options{},
                                  std::make_shared<ids::IdRegistry>(storage)};
    std::unique_ptr<plugin::HostApiBridge> bridge;
    const RelayHostApi* api = nullptr;

    void SetUp() override {
        plugin::HostApiBridge::Callbacks cb;
        cb.on_settings_load = [this](const std::string& id) {
            return storage->load_plugin_settings(id);
        };
        // The engine's own path: store, then announce.
        cb.on_settings_store = [this](const std::string& id,
                                      const std::optional<std::string>& doc) {
            return plugin::store_settings(*storage, observers, id, doc, "2026-12-06T00:00:00Z");
        };
        observers.add(recorder);
        bridge = std::make_unique<plugin::HostApiBridge>(registry,
                                                         std::map<std::string, std::string>{},
                                                         std::move(cb));
        api = bridge->api();
    }

    RelaySettings* open_as(const std::string& plugin_id) {
        plugin::PluginInitScope scope(plugin_id);
        return api->settings_open();
    }

    std::string load(RelaySettings* h) {
        const char* doc = api->settings_load(h);
        return doc ? doc : "<null>";
    }
};

} // namespace

TEST_F(SettingsFixture, OpenOutsideInitIsRefused) {
    EXPECT_EQ(api->settings_open(), nullptr);
}

TEST_F(SettingsFixture, OpenWithoutPersistenceIsRefused) {
    plugin::HostApiBridge bare(registry, {}, {});
    plugin::PluginInitScope scope(kPluginA);
    EXPECT_EQ(bare.api()->settings_open(), nullptr);
}

TEST_F(SettingsFixture, HandleIsStableWithinOnePlugin) {
    plugin::PluginInitScope scope(kPluginA);
    RelaySettings* first = api->settings_open();
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(api->settings_open(), first);
}

TEST_F(SettingsFixture, NothingStoredLoadsNull) {
    EXPECT_EQ(api->settings_load(open_as(kPluginA)), nullptr);
}

TEST_F(SettingsFixture, StoreAndLoadRoundTripUnderTheOwnersId) {
    RelaySettings* a = open_as(kPluginA);
    ASSERT_EQ(api->settings_store(a, R"({"mode": "allow"})"), 0);

    EXPECT_EQ(load(a), R"({"mode":"allow"})");
    EXPECT_EQ(storage->plugin_settings.at(kPluginA), R"({"mode":"allow"})");
    EXPECT_EQ(storage->plugin_settings.size(), 1u);
}

TEST_F(SettingsFixture, PluginsNeverSeeOrChangeEachOthersDocument) {
    RelaySettings* a = open_as(kPluginA);
    RelaySettings* b = open_as(kPluginB);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    ASSERT_NE(a, b);

    ASSERT_EQ(api->settings_store(a, R"({"owner":"a"})"), 0);
    EXPECT_EQ(api->settings_load(b), nullptr);

    ASSERT_EQ(api->settings_store(b, R"({"owner":"b"})"), 0);
    ASSERT_EQ(api->settings_store(b, nullptr), 0); // B deletes: its own only
    EXPECT_EQ(load(a), R"({"owner":"a"})");
    EXPECT_EQ(api->settings_load(b), nullptr);
    EXPECT_EQ(storage->plugin_settings.count(kPluginB), 0u);
}

TEST_F(SettingsFixture, MadeUpHandleIsRejected) {
    RelaySettings* a = open_as(kPluginA);
    ASSERT_EQ(api->settings_store(a, R"({"owner":"a"})"), 0);

    for (std::uintptr_t forged : {std::uintptr_t{0}, std::uintptr_t{1},
                                  reinterpret_cast<std::uintptr_t>(a) + 1,
                                  reinterpret_cast<std::uintptr_t>(a) - 1}) {
        auto* h = reinterpret_cast<RelaySettings*>(forged);
        EXPECT_EQ(api->settings_load(h), nullptr);
        EXPECT_NE(api->settings_store(h, R"({"owner":"forged"})"), 0);
        EXPECT_NE(api->settings_store(h, nullptr), 0);
    }
    EXPECT_EQ(load(a), R"({"owner":"a"})");
    EXPECT_EQ(storage->plugin_settings.size(), 1u);
}

TEST_F(SettingsFixture, UnloadRevokesTheHandleButKeepsTheDocument) {
    RelaySettings* old_handle = open_as(kPluginA);
    ASSERT_EQ(api->settings_store(old_handle, R"({"v":1})"), 0);

    bridge->revoke_settings(kPluginA);
    EXPECT_EQ(api->settings_load(old_handle), nullptr);
    EXPECT_NE(api->settings_store(old_handle, R"({"v":2})"), 0);

    RelaySettings* reloaded = open_as(kPluginA);
    ASSERT_NE(reloaded, nullptr);
    EXPECT_NE(reloaded, old_handle); // handle values are never reused
    EXPECT_EQ(load(reloaded), R"({"v":1})");
    EXPECT_EQ(api->settings_load(old_handle), nullptr);
}

TEST_F(SettingsFixture, OnlyJsonObjectsAreStored) {
    RelaySettings* a = open_as(kPluginA);
    ASSERT_EQ(api->settings_store(a, R"({"v":1})"), 0);

    EXPECT_NE(api->settings_store(a, "not json"), 0);
    EXPECT_NE(api->settings_store(a, "[1,2]"), 0);
    EXPECT_NE(api->settings_store(a, "\"text\""), 0);
    EXPECT_NE(api->settings_store(a, ""), 0);
    EXPECT_EQ(load(a), R"({"v":1})");
}

TEST_F(SettingsFixture, OversizedDocumentIsRefused) {
    RelaySettings* a = open_as(kPluginA);
    const std::string big =
        R"({"pad":")" + std::string(plugin::HostApiBridge::kMaxSettingsBytes, 'x') + R"("})";
    EXPECT_NE(api->settings_store(a, big.c_str()), 0);
    EXPECT_EQ(api->settings_load(a), nullptr);
}

TEST_F(SettingsFixture, StorageFailureIsReported) {
    RelaySettings* a = open_as(kPluginA);
    storage->fail_writes = true;
    EXPECT_NE(api->settings_store(a, R"({"v":1})"), 0);
    EXPECT_EQ(api->settings_load(a), nullptr);
}

// Any plugin may learn that another plugin's settings changed; none learns what
// they now say. The event names the plugin and nothing else.
TEST_F(SettingsFixture, ChangesAreEventsThatNameOnlyThePlugin) {
    RelaySettings* a = open_as(kPluginA);
    {
        core::ActorScope request("console (#2)"); // the API key the plugin route serves
        ASSERT_EQ(api->settings_store(a, R"({"token":"s3cr3t"})"), 0);
        ASSERT_EQ(api->settings_store(a, nullptr), 0);
    }

    ASSERT_EQ(recorder->events.size(), 2u);
    EXPECT_EQ(recorder->events[0].type, "plugin.settings.updated");
    EXPECT_EQ(recorder->events[1].type, "plugin.settings.deleted");
    for (const auto& e : recorder->events) {
        EXPECT_EQ(e.actor, "console (#2)");
        EXPECT_EQ(e.stream_id, 0);
        EXPECT_EQ(e.ingest_key, "");
        EXPECT_EQ(nlohmann::json::parse(e.data_json), (nlohmann::json{{"plugin", kPluginA}}));
        EXPECT_EQ(e.data_json.find("s3cr3t"), std::string::npos);
    }
}

TEST_F(SettingsFixture, ARefusedChangeIsNoEvent) {
    RelaySettings* a = open_as(kPluginA);
    storage->fail_writes = true;
    EXPECT_NE(api->settings_store(a, R"({"v":1})"), 0);
    storage->fail_writes = false;
    EXPECT_NE(api->settings_store(reinterpret_cast<RelaySettings*>(std::uintptr_t{1}), R"({"v":1})"), 0);

    EXPECT_TRUE(recorder->events.empty());
}
