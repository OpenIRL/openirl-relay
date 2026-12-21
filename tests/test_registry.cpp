#include "core/stream_registry.hpp"
#include "ids/id_registry.hpp"

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <thread>

using namespace relay;
using namespace std::chrono_literals;

namespace {

std::shared_ptr<ids::IdRegistry> make_ids() {
    auto ids = std::make_shared<ids::IdRegistry>(std::make_shared<test::FakeStorage>());
    auto created = ids->create("Camera 1", "live_a", {"play_a", "play_b"});
    EXPECT_EQ(created.error, ids::IdRegistry::CreateResult::Error::kNone);
    return ids;
}

core::StreamRegistry::Options fast_opts() {
    core::StreamRegistry::Options o;
    o.ring_capacity_ms = 1000;
    o.publisher_exit_delay_s = 0;
    o.idle_timeout_s = 0;
    return o;
}

} // namespace

// ---- IdRegistry -------------------------------------------------------------

TEST(IdRegistry, PlayerKeysKeepTheirIdsAndTheOrderTheyWereAdded) {
    auto ids = make_ids();
    const auto before = *ids->get("live_a");
    ASSERT_EQ(before.egress_key_ids.size(), 2u);

    ids::IdRegistry::UpdateSpec spec;
    spec.egress_keys = std::vector<std::string>{"play_new", "play_b"};
    const auto result = ids->update("live_a", spec);
    ASSERT_EQ(result.error, ids::IdRegistry::CreateResult::Error::kNone);
    EXPECT_EQ(result.mapping.egress_keys, (std::vector<std::string>{"play_b", "play_new"}));
    ASSERT_EQ(result.mapping.egress_key_ids.size(), 2u);
    EXPECT_EQ(result.mapping.egress_key_ids[0], before.egress_key_ids[1]);
    EXPECT_GT(result.mapping.egress_key_ids[1], before.egress_key_ids[1]);
    EXPECT_EQ(ids->get("live_a")->egress_key_ids, result.mapping.egress_key_ids);
}

TEST(IdRegistry, FailClosedOnUnknownKeys) {
    auto ids = make_ids();
    EXPECT_FALSE(ids->authorize_ingest("live_nope").allowed);
    EXPECT_FALSE(ids->authorize_egress("play_nope").allowed);
    // Ingest keys never authorize egress and vice versa.
    EXPECT_FALSE(ids->authorize_egress("live_a").allowed);
    EXPECT_FALSE(ids->authorize_ingest("play_a").allowed);
}

TEST(IdRegistry, EgressResolvesToIngestKey) {
    auto ids = make_ids();
    const auto auth = ids->authorize_egress("play_b");
    ASSERT_TRUE(auth.allowed);
    EXPECT_EQ(auth.ingest_key, "live_a");
}

TEST(IdRegistry, GeneratesDefaultKeys) {
    auto ids = std::make_shared<ids::IdRegistry>(std::make_shared<test::FakeStorage>());
    const auto created = ids->create("Cam", "", {});
    ASSERT_EQ(created.error, ids::IdRegistry::CreateResult::Error::kNone);
    EXPECT_EQ(created.mapping.ingest_key.rfind("live_", 0), 0u);
    EXPECT_EQ(created.mapping.ingest_key.size(), 5u + 32u);
    ASSERT_EQ(created.mapping.egress_keys.size(), 1u);
    EXPECT_EQ(created.mapping.egress_keys[0].rfind("play_", 0), 0u);
    EXPECT_EQ(created.mapping.egress_keys[0].size(), 5u + 32u);
}

TEST(IdRegistry, ConflictAndMalformed) {
    auto ids = make_ids();
    EXPECT_EQ(ids->create("dup", "live_a", {}).error,
              ids::IdRegistry::CreateResult::Error::kConflict);
    EXPECT_EQ(ids->create("dup-egress", "", {"play_a"}).error,
              ids::IdRegistry::CreateResult::Error::kConflict);
    EXPECT_EQ(ids->create("bad", "no spaces", {}).error,
              ids::IdRegistry::CreateResult::Error::kMalformed);
}

TEST(IdRegistry, PatchAddsGeneratedEgressKeys) {
    auto ids = make_ids();
    ids::IdRegistry::UpdateSpec spec;
    spec.egress_keys = std::vector<std::string>{"play_a", ""}; // "" => generate
    const auto updated = ids->update("live_a", spec);
    ASSERT_EQ(updated.error, ids::IdRegistry::CreateResult::Error::kNone);
    ASSERT_EQ(updated.mapping.egress_keys.size(), 2u);
    EXPECT_EQ(updated.mapping.egress_keys[1].rfind("play_", 0), 0u);
    // play_b was dropped by the replacement set.
    EXPECT_FALSE(ids->authorize_egress("play_b").allowed);
}

TEST(IdRegistry, RemoveDropsEgressKeys) {
    auto ids = make_ids();
    EXPECT_TRUE(ids->remove("live_a"));
    EXPECT_FALSE(ids->authorize_ingest("live_a").allowed);
    EXPECT_FALSE(ids->authorize_egress("play_a").allowed);
}

// ---- StreamRegistry ----------------------------------------------------------

TEST(IdRegistry, MappingsCarryTheirStorageId) {
    auto storage = std::make_shared<test::FakeStorage>();
    std::int64_t first_id = 0;
    {
        ids::IdRegistry ids(storage);
        const auto first = ids.create("A", "live_a", {"play_a"});
        const auto second = ids.create("B", "live_b", {"play_b"});
        ASSERT_GT(first.mapping.id, 0);
        EXPECT_GT(second.mapping.id, first.mapping.id);
        EXPECT_EQ(ids.get("live_a")->id, first.mapping.id);
        first_id = first.mapping.id;
    }
    ids::IdRegistry reloaded(storage); // ids survive a restart
    EXPECT_EQ(reloaded.get("live_a")->id, first_id);
}

TEST(IdRegistry, FindsAMappingById) {
    ids::IdRegistry ids(std::make_shared<test::FakeStorage>());
    const auto created = ids.create("A", "publish/live/a", {"play_a"});

    const auto found = ids.get_by_id(created.mapping.id);
    ASSERT_TRUE(found);
    EXPECT_EQ(found->ingest_key, "publish/live/a");

    const auto renamed = ids.update(created.mapping.ingest_key, {.name = "B", .egress_keys = std::nullopt});
    EXPECT_EQ(renamed.mapping.id, created.mapping.id);
    EXPECT_EQ(ids.get_by_id(created.mapping.id)->name, "B");

    ASSERT_TRUE(ids.remove("publish/live/a"));
    EXPECT_FALSE(ids.get_by_id(created.mapping.id));
    EXPECT_FALSE(ids.get_by_id(0));
    EXPECT_FALSE(ids.get_by_id(-1));
}

TEST(StreamRegistry, IngestUnknownKeyRejected) {
    core::StreamRegistry reg(fast_opts(), make_ids());
    const auto r = reg.acquire_ingest("live_nope", "test");
    EXPECT_EQ(r.stream, nullptr);
    EXPECT_EQ(r.reason, core::DenyReason::kNotFound);
}

TEST(StreamRegistry, SecondProducerRejected) {
    core::StreamRegistry reg(fast_opts(), make_ids());
    auto first = reg.acquire_ingest("live_a", "one");
    ASSERT_NE(first.stream, nullptr);
    const auto second = reg.acquire_ingest("live_a", "two");
    EXPECT_EQ(second.stream, nullptr);
    EXPECT_EQ(second.reason, core::DenyReason::kAlreadyActive);
    reg.release_ingest(first.stream);
}

TEST(StreamRegistry, EgressNotLiveWhenPublisherOffline) {
    core::StreamRegistry reg(fast_opts(), make_ids());
    const auto r = reg.acquire_egress("play_a");
    EXPECT_EQ(r.stream, nullptr);
    EXPECT_EQ(r.reason, core::DenyReason::kNotLive);
}

TEST(StreamRegistry, EndToEndMediaFlow) {
    core::StreamRegistry reg(fast_opts(), make_ids());
    auto ingest = reg.acquire_ingest("live_a", "pub");
    ASSERT_NE(ingest.stream, nullptr);

    auto egress = reg.acquire_egress("play_a");
    ASSERT_NE(egress.stream, nullptr);
    EXPECT_EQ(egress.stream.get(), ingest.stream.get());

    auto consumer = egress.stream->open_consumer();
    ingest.stream->push(std::make_shared<std::vector<std::uint8_t>>(188, 0x47));
    const auto unit = consumer->next(1000ms);
    ASSERT_TRUE(unit.has_value());
    EXPECT_EQ(unit->payload->size(), 188u);
    EXPECT_EQ(unit->payload->at(0), 0x47);

    reg.release_ingest(ingest.stream);
}

TEST(StreamRegistry, PublisherReconnectWithinGraceKeepsStream) {
    auto opts = fast_opts();
    opts.publisher_exit_delay_s = 60; // long grace: stream must survive
    core::StreamRegistry reg(opts, make_ids());

    auto first = reg.acquire_ingest("live_a", "pub");
    ASSERT_NE(first.stream, nullptr);
    auto* raw = first.stream.get();
    reg.release_ingest(first.stream);

    const auto again = reg.acquire_ingest("live_a", "pub-reconnect");
    ASSERT_NE(again.stream, nullptr);
    EXPECT_EQ(again.stream.get(), raw); // same live Stream resumed
    reg.release_ingest(again.stream);
}

namespace {

constexpr std::int64_t kSecond = 90000; // MPEG-TS clock ticks

core::StreamRegistry::Options grace_opts() {
    auto o = fast_opts();
    o.publisher_exit_delay_s = 60;
    o.idle_timeout_s = 60;
    return o;
}

} // namespace

// An encoder that restarts begins its timestamps anew. A player that stays
// connected across that jump stutters, so its connection has to end.
TEST(StreamRegistry, RestartedPublisherEndsThePlayersOfTheOldTimeline) {
    core::StreamRegistry reg(grace_opts(), make_ids());
    auto first = reg.acquire_ingest("live_a", "pub");
    ASSERT_NE(first.stream, nullptr);
    auto player = first.stream->open_consumer("play_a");
    auto tap = first.stream->open_tap();
    first.stream->push(test::ts_payload(100 * kSecond));
    ASSERT_TRUE(player->next(1000ms).has_value());
    ASSERT_TRUE(tap->next(1000ms).has_value());
    reg.release_ingest(first.stream);

    auto again = reg.acquire_ingest("live_a", "pub-restarted");
    ASSERT_NE(again.stream, nullptr);
    EXPECT_FALSE(player->ended()); // not known yet: no timestamp so far
    auto joined = again.stream->open_consumer("play_a");
    again.stream->push(test::ts_payload(1 * kSecond));

    EXPECT_TRUE(player->ended());
    EXPECT_FALSE(player->next(10ms).has_value()); // nothing of the new timeline
    EXPECT_FALSE(player->revoked());              // its key is still good
    // Whoever joined the new publisher, and a plugin's tap, stay.
    EXPECT_FALSE(joined->ended());
    EXPECT_TRUE(joined->next(1000ms).has_value());
    EXPECT_FALSE(tap->ended());
    EXPECT_TRUE(tap->next(1000ms).has_value());
    reg.release_ingest(again.stream);
}

TEST(StreamRegistry, PublisherAheadOfTheTimePassedEndsThePlayers) {
    core::StreamRegistry reg(grace_opts(), make_ids());
    auto first = reg.acquire_ingest("live_a", "pub");
    auto player = first.stream->open_consumer("play_a");
    first.stream->push(test::ts_payload(100 * kSecond));
    reg.release_ingest(first.stream);

    auto again = reg.acquire_ingest("live_a", "pub-restarted");
    again.stream->push(test::ts_payload(5000 * kSecond));
    EXPECT_TRUE(player->ended());
    reg.release_ingest(again.stream);
}

// The encoder kept running and only its connection broke: players ride it out.
TEST(StreamRegistry, ReconnectOnTheSameTimelineKeepsThePlayers) {
    core::StreamRegistry reg(grace_opts(), make_ids());
    auto first = reg.acquire_ingest("live_a", "pub");
    auto player = first.stream->open_consumer("play_a");
    first.stream->push(test::ts_payload(100 * kSecond));
    reg.release_ingest(first.stream);

    auto again = reg.acquire_ingest("live_a", "pub-reconnected");
    again.stream->push(test::ts_payload(100 * kSecond + kSecond / 2));
    EXPECT_FALSE(player->ended());
    // Only the first timestamp after a reconnect is judged.
    again.stream->push(test::ts_payload(1 * kSecond));
    EXPECT_FALSE(player->ended());
    reg.release_ingest(again.stream);
}

TEST(StreamRegistry, ReconnectAcrossTheTimestampWrapKeepsThePlayers) {
    core::StreamRegistry reg(grace_opts(), make_ids());
    auto first = reg.acquire_ingest("live_a", "pub");
    auto player = first.stream->open_consumer("play_a");
    first.stream->push(test::ts_payload((std::int64_t{1} << 33) - kSecond / 4));
    reg.release_ingest(first.stream);

    auto again = reg.acquire_ingest("live_a", "pub-reconnected");
    again.stream->push(test::ts_payload(kSecond / 4));
    EXPECT_FALSE(player->ended());
    reg.release_ingest(again.stream);
}

TEST(StreamRegistry, ReconnectWithoutTimestampsKeepsThePlayers) {
    core::StreamRegistry reg(grace_opts(), make_ids());
    auto first = reg.acquire_ingest("live_a", "pub");
    auto player = first.stream->open_consumer("play_a");
    first.stream->push(std::make_shared<std::vector<std::uint8_t>>(188, 0x47));
    reg.release_ingest(first.stream);

    auto again = reg.acquire_ingest("live_a", "pub-reconnected");
    again.stream->push(std::make_shared<std::vector<std::uint8_t>>(100, 0x00));
    EXPECT_FALSE(player->ended());
    reg.release_ingest(again.stream);
}

TEST(StreamRegistry, RevokeEgressDropsLivePlayer) {
    core::StreamRegistry reg(fast_opts(), make_ids());
    auto ingest = reg.acquire_ingest("live_a", "pub");
    ASSERT_NE(ingest.stream, nullptr);
    auto egress = reg.acquire_egress("play_a");
    ASSERT_NE(egress.stream, nullptr);
    auto consumer = egress.stream->open_consumer("play_a");

    EXPECT_EQ(reg.revoke_egress("play_b"), 0); // a different key leaves it alone
    EXPECT_FALSE(consumer->ended());

    EXPECT_EQ(reg.revoke_egress("play_a"), 1);
    EXPECT_TRUE(consumer->ended());
    ingest.stream->push(std::make_shared<std::vector<std::uint8_t>>(188, 0x47));
    EXPECT_FALSE(consumer->next(10ms).has_value()); // no media after revocation

    reg.release_ingest(ingest.stream);
}

TEST(StreamRegistry, KickStreamDropsPublisherAndPlayers) {
    core::StreamRegistry reg(fast_opts(), make_ids());
    auto ingest = reg.acquire_ingest("live_a", "pub");
    ASSERT_NE(ingest.stream, nullptr);
    auto consumer = ingest.stream->open_consumer("play_a");

    EXPECT_TRUE(reg.kick_stream("live_a"));
    EXPECT_FALSE(ingest.stream->has_producer()); // publisher loop bails on this
    EXPECT_TRUE(consumer->ended());
    EXPECT_EQ(reg.find_live("live_a"), nullptr);
    EXPECT_FALSE(reg.kick_stream("live_a")); // no second kick

    reg.release_ingest(ingest.stream); // late publisher release stays a no-op
}

TEST(StreamRegistry, TeardownAfterGrace) {
    core::StreamRegistry reg(fast_opts(), make_ids()); // grace/idle = 0
    auto ingest = reg.acquire_ingest("live_a", "pub");
    ASSERT_NE(ingest.stream, nullptr);
    reg.release_ingest(ingest.stream);

    std::this_thread::sleep_for(50ms);
    reg.teardown_expired();
    EXPECT_EQ(reg.find_live("live_a"), nullptr);
}

namespace {

struct DenyAll : core::AdmissionFilter {
    bool admit(const std::string&, const std::string&, const std::string&, std::int64_t, std::int64_t,
               const std::string&) override {
        return false;
    }
};

} // namespace

TEST(StreamRegistry, RemovedAdmissionFilterIsNoLongerConsulted) {
    core::StreamRegistry registry(fast_opts(), make_ids());
    auto deny = std::make_shared<DenyAll>();
    registry.add_admission_filter(deny);
    ASSERT_FALSE(registry.acquire_ingest("live_a", "test").stream);

    registry.remove_admission_filter(deny);

    auto result = registry.acquire_ingest("live_a", "test");
    EXPECT_TRUE(result.stream);
    if (result.stream) registry.release_ingest(result.stream);
}

// Stress: a publisher that gets a stream must own the stream the registry
// serves, not one that a concurrent teardown or kick already closed.
namespace {

struct OrphanCheck {
    std::atomic<int> acquired{0};
    std::atomic<int> orphaned{0};

    void publish_once(core::StreamRegistry& registry) {
        auto result = registry.acquire_ingest("live_a", "stress");
        if (!result.stream) return;
        acquired++;
        auto probe = result.stream->open_consumer();
        const bool gone = registry.find_live("live_a") != result.stream || probe->ended();
        // Still attached but no longer served: a kick detaches before it removes.
        if (gone && result.stream->has_producer()) orphaned++;
        probe.reset();
        registry.release_ingest(result.stream);
    }
};

} // namespace

TEST(StreamRegistryRaces, AcquireNeverAttachesToATornDownStream) {
    core::StreamRegistry registry(fast_opts(), make_ids());
    OrphanCheck check;
    std::atomic<bool> stop{false};

    std::thread janitor([&] {
        while (!stop) registry.teardown_expired();
    });
    std::thread publisher([&] {
        for (int i = 0; i < 20000; ++i) check.publish_once(registry);
    });
    publisher.join();
    stop = true;
    janitor.join();

    EXPECT_GT(check.acquired.load(), 0);
    EXPECT_EQ(check.orphaned.load(), 0);
}

TEST(StreamRegistryRaces, AcquireNeverAttachesToAKickedStream) {
    core::StreamRegistry registry(fast_opts(), make_ids());
    OrphanCheck check;
    std::atomic<bool> stop{false};

    std::thread kicker([&] {
        while (!stop) registry.kick_stream("live_a");
    });
    std::thread publisher([&] {
        for (int i = 0; i < 20000; ++i) check.publish_once(registry);
    });
    publisher.join();
    stop = true;
    kicker.join();

    EXPECT_GT(check.acquired.load(), 0);
    EXPECT_EQ(check.orphaned.load(), 0);
}
