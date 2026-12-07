// Plugin host C ABI: handle semantics of the stream/consumer trampolines and
// the vtable wrappers' handling of optional callbacks.
#include "core/stream_registry.hpp"
#include "ids/id_registry.hpp"
#include "plugin/host_api.hpp"

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <cstring>
#include <string>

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

int g_dummy_self = 0;

} // namespace

TEST(HostApiStreamHandles, StreamPushOnConsumerHandleIsRejected) {
    core::StreamRegistry registry(fast_opts(), make_ids());
    plugin::HostApiBridge bridge(registry, {}, {});
    const RelayHostApi* api = bridge.api();

    RelayStream* producer = nullptr;
    ASSERT_EQ(api->authorize_ingest("live_a", "test://peer", &producer), 0);
    RelayStream* egress = nullptr;
    ASSERT_EQ(api->authorize_egress("play_a", &egress), 0);
    RelayConsumer* consumer = api->consumer_open(egress);
    ASSERT_NE(consumer, nullptr);

    const std::uint8_t forged[] = {0xAA};
    EXPECT_EQ(api->stream_push(egress, forged, sizeof(forged)), -1);

    std::uint8_t buf[8];
    EXPECT_EQ(api->consumer_next(consumer, buf, sizeof(buf), 0), 0);

    api->consumer_close(consumer);
    api->stream_release(egress);
    api->stream_release(producer);
}

TEST(HostApiStreamHandles, ConsumerNextSplitsUnitLargerThanBuffer) {
    core::StreamRegistry registry(fast_opts(), make_ids());
    plugin::HostApiBridge bridge(registry, {}, {});
    const RelayHostApi* api = bridge.api();

    RelayStream* producer = nullptr;
    ASSERT_EQ(api->authorize_ingest("live_a", "test://peer", &producer), 0);
    RelayStream* egress = nullptr;
    ASSERT_EQ(api->authorize_egress("play_a", &egress), 0);
    RelayConsumer* consumer = api->consumer_open(egress);

    const std::uint8_t unit[] = {1, 2, 3, 4, 5};
    ASSERT_EQ(api->stream_push(producer, unit, sizeof(unit)), 0);

    std::uint8_t buf[2];
    ASSERT_EQ(api->consumer_next(consumer, buf, sizeof(buf), 0), 2);
    EXPECT_EQ(buf[0], 1);
    EXPECT_EQ(buf[1], 2);
    ASSERT_EQ(api->consumer_next(consumer, buf, sizeof(buf), 0), 2);
    EXPECT_EQ(buf[0], 3);
    EXPECT_EQ(buf[1], 4);
    ASSERT_EQ(api->consumer_next(consumer, buf, sizeof(buf), 0), 1);
    EXPECT_EQ(buf[0], 5);
    EXPECT_EQ(api->consumer_next(consumer, buf, sizeof(buf), 0), 0);

    api->consumer_close(consumer);
    api->stream_release(egress);
    api->stream_release(producer);
}

TEST(HostApiStreamHandles, StreamPushAfterKickFails) {
    core::StreamRegistry registry(fast_opts(), make_ids());
    plugin::HostApiBridge bridge(registry, {}, {});
    const RelayHostApi* api = bridge.api();

    RelayStream* producer = nullptr;
    ASSERT_EQ(api->authorize_ingest("live_a", "test://peer", &producer), 0);
    ASSERT_EQ(api->kick_stream("live_a"), 1);

    const std::uint8_t unit[] = {1};
    EXPECT_EQ(api->stream_push(producer, unit, sizeof(unit)), -1);
    api->stream_release(producer);
}

TEST(HostApiStreamHandles, NullHandlesAreHarmless) {
    core::StreamRegistry registry(fast_opts(), make_ids());
    plugin::HostApiBridge bridge(registry, {}, {});
    const RelayHostApi* api = bridge.api();

    std::uint8_t buf[4];
    EXPECT_EQ(api->consumer_lag_events(nullptr), 0u);
    EXPECT_EQ(api->consumer_next(nullptr, buf, sizeof(buf), 0), -1);
    EXPECT_EQ(api->stream_push(nullptr, buf, sizeof(buf)), -1);
    EXPECT_EQ(api->consumer_open(nullptr), nullptr);
    api->consumer_close(nullptr);
    api->stream_release(nullptr);
}

TEST(HostApiPublisherStats, IngestPluginReportsLinkQualityAndDeliveredShare) {
    core::StreamRegistry registry(fast_opts(), make_ids());
    plugin::HostApiBridge bridge(registry, {}, {});
    const RelayHostApi* api = bridge.api();
    RelayStream* producer = nullptr;
    ASSERT_EQ(api->authorize_ingest("live_a", "test://peer", &producer), 0);

    RelayPublisherStats in{};
    in.rtt_ms = 20.0;
    in.latency_ms = -1;
    in.jitter_ms = -1.0;
    in.quality = 92.5;
    in.delivered = 99.8;
    api->stream_update_stats(producer, &in);

    const auto stats = registry.find_live("live_a")->publisher_stats();
    ASSERT_TRUE(stats);
    EXPECT_EQ(stats->quality, 92.5);
    EXPECT_EQ(stats->delivered, 99.8);

    // A transport that measures neither leaves both out instead of reporting 0.
    in.quality = -1.0;
    in.delivered = -1.0;
    api->stream_update_stats(producer, &in);
    const auto omitted = registry.find_live("live_a")->publisher_stats();
    ASSERT_TRUE(omitted);
    EXPECT_FALSE(omitted->quality);
    EXPECT_FALSE(omitted->delivered);

    api->stream_release(producer);
}

TEST(HostApiVtableWrappers, IngestAdapterWithoutDestroyIsReleasedSafely) {
    RelayIngestVtable vt{};
    vt.create = [] { return static_cast<void*>(&g_dummy_self); };
    auto adapter = plugin::wrap_ingest_vtable("test.ingest", vt);
    adapter->start();
    adapter->stop();
    adapter.reset();
    SUCCEED();
}

TEST(HostApiVtableWrappers, EgressAdapterWithoutDestroyIsReleasedSafely) {
    RelayEgressVtable vt{};
    vt.create = [] { return static_cast<void*>(&g_dummy_self); };
    auto adapter = plugin::wrap_egress_vtable("test.egress", vt);
    adapter->start();
    adapter->stop();
    adapter.reset();
    SUCCEED();
}

TEST(HostApiVtableWrappers, AuthorizerOutputWithoutTerminatorIsBounded) {
    RelayAuthorizerVtable vt{};
    vt.create = [] { return static_cast<void*>(&g_dummy_self); };
    vt.authorize_ingest = [](void*, const char*, char* out, size_t cap) -> int {
        std::memset(out, 'k', cap); // fills the whole buffer, no NUL
        return 0;
    };
    auto authorizer = plugin::wrap_authorizer_vtable(vt);

    auto result = authorizer->authorize_ingest("live_a");

    ASSERT_TRUE(result.allowed);
    EXPECT_LT(result.ingest_key.size(), 513u);
    EXPECT_EQ(result.ingest_key.find_first_not_of('k'), std::string::npos);
}
