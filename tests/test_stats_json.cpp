// Golden tests: the /stats JSON must match the public compatibility contract
// exactly.
#include "api/stats_controller.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

using namespace relay;
using nlohmann::json;

TEST(StatsJson, SingleConnectionShape) {
    core::PublisherStats s;
    s.dropped_pkts = 30;
    s.rtt_ms = 15.5;
    s.buffer_ms = 2920;
    s.bitrate_kbps = 8000;
    s.throughput_kbps = 8300;
    s.uptime_s = 3600;
    s.latency_ms = 3000;

    const json expected = json::parse(R"({
      "status": "ok",
      "publisher": {
        "dropped_pkts": 30,
        "rtt": 15.5,
        "buffer": 2920,
        "bitrate": 8000,
        "throughput": 8300,
        "uptime": 3600,
        "latency": 3000
      }
    })");
    EXPECT_EQ(json::parse(api::StatsController::stats_json(s)), expected);
}

TEST(StatsJson, BondedShapeHasPeersAndNoConnectionRtt) {
    core::PublisherStats s;
    s.dropped_pkts = 30;
    s.rtt_ms.reset(); // bonded: no connection-level rtt
    s.buffer_ms = 2920;
    s.bitrate_kbps = 8000;
    s.throughput_kbps = 8300;
    s.uptime_s = 3600;
    s.latency_ms = 3000;
    s.peers = {
        {"a3f2b1c0", 5000, 5200, 12.0, 1.2, 3600},
        {"b7e4d9f1", 3000, 3100, 28.5, 2.4, 3400},
    };

    const json expected = json::parse(R"({
      "status": "ok",
      "publisher": {
        "dropped_pkts": 30,
        "buffer": 2920,
        "bitrate": 8000,
        "throughput": 8300,
        "uptime": 3600,
        "latency": 3000,
        "peers": [
          {"connection_id": "a3f2b1c0", "bitrate": 5000, "throughput": 5200,
           "rtt": 12.0, "jitter": 1.2, "uptime": 3600},
          {"connection_id": "b7e4d9f1", "bitrate": 3000, "throughput": 3100,
           "rtt": 28.5, "jitter": 2.4, "uptime": 3400}
        ]
      }
    })");
    const json actual = json::parse(api::StatsController::stats_json(s));
    EXPECT_EQ(actual, expected);
    EXPECT_FALSE(actual["publisher"].contains("rtt"));
}

// RIST negotiates no latency — it sizes a receiver-side recovery buffer, which
// `buffer` already reports. The key is omitted rather than sent as 0, which a
// consumer would render as "0 ms latency".
TEST(StatsJson, LatencyOmittedWhenTheProtocolNegotiatesNone) {
    core::PublisherStats s;
    s.dropped_pkts = 7;
    s.rtt_ms = 4.0;
    s.buffer_ms = 2100;
    s.bitrate_kbps = 6000;
    s.throughput_kbps = 6350;
    s.uptime_s = 60;
    // latency_ms deliberately left unset.

    const json actual = json::parse(api::StatsController::stats_json(s));
    EXPECT_FALSE(actual["publisher"].contains("latency"));
    EXPECT_EQ(actual["publisher"]["buffer"], 2100);
    EXPECT_EQ(actual["publisher"]["rtt"], 4.0);
}

TEST(StatsJson, OfflineHasNoPublisherKey) {
    const json actual = json::parse(api::StatsController::offline_json());
    EXPECT_EQ(actual["status"], "ok");
    EXPECT_EQ(actual["message"], "Publisher is currently not streaming");
    EXPECT_FALSE(actual.contains("publisher")); // not publisher: null
}

TEST(StatsJson, ErrorShape) {
    const json actual = json::parse(api::StatsController::error_json("unknown player key"));
    EXPECT_EQ(actual["status"], "error");
    EXPECT_EQ(actual["message"], "unknown player key");
}

TEST(StatsJson, DeliveredStandsBesideTheLinkQuality) {
    core::PublisherStats s;
    s.rtt_ms = 20.0;
    s.quality = 92.5;    // first-pass: one link of the bond is weak
    s.delivered = 100.0; // nothing reached the player late
    const auto publisher = json::parse(api::StatsController::stats_json(s))["publisher"];
    EXPECT_EQ(publisher["quality"], 92.5);
    EXPECT_EQ(publisher["delivered"], 100.0);
}

TEST(StatsJson, DeliveredIsOmittedWhenTheTransportDoesNotMeasureIt) {
    core::PublisherStats s;
    s.rtt_ms = 20.0;
    const auto publisher = json::parse(api::StatsController::stats_json(s))["publisher"];
    EXPECT_FALSE(publisher.contains("delivered"));
}

TEST(DeliveredPct, SharesOfOnTimePackets) {
    EXPECT_DOUBLE_EQ(core::delivered_pct(1000, 0), 100.0);
    EXPECT_DOUBLE_EQ(core::delivered_pct(990, 10), 99.0);
    EXPECT_DOUBLE_EQ(core::delivered_pct(0, 5), 0.0);
}

TEST(DeliveredPct, AnIdleSecondCountsAsDelivered) {
    // Nothing arrived and nothing was dropped: no evidence of damage. A
    // silent publisher shows as bitrate 0 and ends with the idle timeout.
    EXPECT_DOUBLE_EQ(core::delivered_pct(0, 0), 100.0);
}
