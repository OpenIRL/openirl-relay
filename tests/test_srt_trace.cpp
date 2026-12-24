#include "protocols/srt/srt_trace.hpp"

#include "test_support.hpp"

#include <spdlog/sinks/ostream_sink.h>

#include <gtest/gtest.h>

#include <sstream>

using namespace relay;
using protocols::srt::EgressTrace;
using protocols::srt::IngestTrace;
using std::chrono::seconds;

namespace {

struct Captured {
    std::ostringstream out;
    std::shared_ptr<spdlog::logger> logger;

    Captured() {
        auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(out);
        sink->set_pattern("%v");
        logger = std::make_shared<spdlog::logger>("trace-test", sink);
        logger->set_level(spdlog::level::debug);
    }
    std::string text() const { return out.str(); }
};

// An audio PES start on PID 0x101.
std::vector<std::uint8_t> audio(std::int64_t pts, int cc) {
    auto p = *test::ts_payload(pts);
    p[1] = 0x41, p[2] = 0x01, p[3] = static_cast<std::uint8_t>(0x10 | cc);
    p[4 + 3] = 0xC0;
    return p;
}

} // namespace

TEST(SrtTrace, QuietWhileAllIsWell) {
    Captured log;
    const auto t0 = util::mono_now();
    IngestTrace in(log.logger, "@1 (stream 3)", t0);
    EgressTrace out(log.logger, "@2 (stream 3)", t0);
    for (int i = 1; i <= 60; ++i) { // every 500 ms for 30 s
        const auto now = t0 + std::chrono::milliseconds(500 * i);
        in.message(*test::ts_payload(45000 * i), now);
        in.message(audio(45000 * i, i & 0x0F), now);
        out.sent(376, now, now);
        in.check(now, nullptr);
        out.check(now, nullptr);
    }
    EXPECT_TRUE(log.text().empty()) << log.text();
}

TEST(SrtTrace, IngestSaysOnceWhenVideoStopsWhileDataFlowsAndWhenItIsBack) {
    Captured log;
    const auto t0 = util::mono_now();
    IngestTrace trace(log.logger, "@1 (stream 3)", t0);
    trace.message(*test::ts_payload(90000), t0 + seconds(1));
    trace.check(t0 + seconds(1), nullptr);
    for (int i = 3; i <= 12; ++i) { // audio only, every 500 ms
        const auto now = t0 + std::chrono::milliseconds(500 * i);
        trace.message(audio(45000 * i, i), now);
        trace.check(now, nullptr);
    }
    trace.message(*test::ts_payload(90000 * 7), t0 + seconds(7));
    trace.check(t0 + seconds(7), nullptr);
    const auto text = log.text();
    EXPECT_NE(text.find("publisher @1 (stream 3): video stopped, data still coming "
                        "(video at 1.000 s, audio at 3.000 s)"),
              std::string::npos)
        << text;
    EXPECT_EQ(text.find("video stopped"), text.rfind("video stopped"));
    EXPECT_NE(text.find("video back after 6 s"), std::string::npos) << text;
    EXPECT_EQ(text.find("audio stopped"), std::string::npos);
}

TEST(SrtTrace, IngestTellsAGapInsteadOfTheTracksWhenNothingComes) {
    Captured log;
    const auto t0 = util::mono_now();
    IngestTrace trace(log.logger, "@1 (stream 3)", t0);
    trace.message(*test::ts_payload(90000), t0 + seconds(2)); // the latency: no gap
    trace.check(t0 + seconds(3), nullptr);
    for (int i = 4; i <= 9; ++i) trace.check(t0 + seconds(i), nullptr);
    trace.message(*test::ts_payload(90000 * 2), t0 + seconds(10));
    trace.check(t0 + seconds(10), nullptr);
    const auto text = log.text();
    EXPECT_NE(text.find("publisher @1 (stream 3): no data for 8000 ms"), std::string::npos)
        << text;
    EXPECT_EQ(text.find("stopped"), std::string::npos) << text;
    EXPECT_EQ(text.find("back after"), std::string::npos) << text;
    EXPECT_EQ(text.find("no data"), text.rfind("no data")) << text;
}

TEST(SrtTrace, IngestTellsAnIncidentOnceWhenItIsOver) {
    Captured log;
    const auto t0 = util::mono_now();
    IngestTrace trace(log.logger, "@1 (stream 3)", t0);
    SRT_TRACEBSTATS perf{};
    trace.check(t0 + seconds(1), &perf);
    for (int i = 2; i <= 4; ++i) { // 5 dropped a second for 3 s
        perf.pktRcvDropTotal += 5;
        trace.check(t0 + seconds(i), &perf);
    }
    EXPECT_TRUE(log.text().empty()) << log.text();
    trace.check(t0 + seconds(5), &perf);
    trace.check(t0 + seconds(6), &perf);
    const auto text = log.text();
    EXPECT_NE(text.find("publisher @1 (stream 3): srt dropped 15 packets over 3 s"),
              std::string::npos)
        << text;
    EXPECT_EQ(text.find("srt dropped"), text.rfind("srt dropped"));
}

TEST(SrtTrace, IngestNamesTheLinksThatJoinGoSilentAndLeave) {
    Captured log;
    const auto t0 = util::mono_now();
    IngestTrace trace(log.logger, "@1 (stream 3)", t0);
    core::PublisherStats s;
    s.peers.resize(2);
    s.peers[0].connection_id = "aaaa0001";
    s.peers[1].connection_id = "bbbb0002";
    s.peers[0].throughput_kbps = s.peers[1].throughput_kbps = 900;
    s.peers[1].throughput_kbps = 0; // new: no data yet
    trace.links(s, t0);
    s.peers[1].throughput_kbps = 900;
    trace.links(s, t0 + std::chrono::milliseconds(500));
    s.peers[1].throughput_kbps = 0;
    trace.links(s, t0 + seconds(1));
    trace.links(s, t0 + seconds(4));
    s.peers[1].throughput_kbps = 500;
    trace.links(s, t0 + seconds(5));
    s.peers.erase(s.peers.begin());
    trace.links(s, t0 + seconds(6));
    const auto text = log.text();
    EXPECT_NE(text.find("link aaaa0001 joined (2 links)"), std::string::npos) << text;
    EXPECT_NE(text.find("link bbbb0002 back after 4 s silent"), std::string::npos) << text;
    EXPECT_NE(text.find("link aaaa0001 left (1 links)"), std::string::npos) << text;
    EXPECT_EQ(text.find("bbbb0002 left"), std::string::npos);
}

TEST(SrtTrace, IngestSumsUpWhenTheConnectionEnds) {
    Captured log;
    const auto t0 = util::mono_now();
    IngestTrace trace(log.logger, "@1 (stream 3)", t0);
    SRT_TRACEBSTATS perf{};
    trace.message(*test::ts_payload(90000), t0 + seconds(1));
    trace.check(t0 + seconds(1), &perf);
    perf.pktRcvDropTotal = 4; // still dropping when it ends
    trace.finish(t0 + seconds(2), &perf);
    const auto text = log.text();
    EXPECT_NE(text.find("srt dropped 4 packets over 1 s"), std::string::npos) << text;
    EXPECT_NE(text.find("publisher @1 (stream 3) ended after 2 s, last data 1000 ms before: "
                        "0.0 MiB, video 1 frames "
                        "(0 key), audio 0 frames, 0 gaps, 0 continuity errors, "
                        "0 timestamp jumps, srt dropped 4"),
              std::string::npos)
        << text;
}

TEST(SrtTrace, EgressTellsGapsLatenessAndTheEnd) {
    Captured log;
    const auto t0 = util::mono_now();
    EgressTrace trace(log.logger, "@2 (stream 3)", t0);
    using std::chrono::milliseconds;
    trace.sent(1000, t0, t0);
    trace.sent(1000, t0, t0 + milliseconds(1500)); // after a 1.5 s gap, 1.5 s late
    trace.check(t0 + milliseconds(1600), nullptr);
    trace.sent(1000, t0 + milliseconds(1400), t0 + milliseconds(2000)); // 600 ms late
    trace.check(t0 + milliseconds(2600), nullptr);
    trace.sent(1000, t0 + milliseconds(2900), t0 + milliseconds(2900)); // on time
    trace.check(t0 + milliseconds(3600), nullptr);
    trace.finish(t0 + seconds(5), 2, nullptr);
    const auto text = log.text();
    EXPECT_NE(text.find("player @2 (stream 3): nothing to send for 1500 ms"), std::string::npos)
        << text;
    EXPECT_NE(text.find("up to 1500 ms behind the publisher for 2 s"), std::string::npos)
        << text;
    EXPECT_NE(text.find("player @2 (stream 3) ended after 5 s, last sent 2100 ms before: "
                        "0.0 MiB, 1 gaps, 2 lag events, "
                        "srt dropped 0"),
              std::string::npos)
        << text;
}

TEST(SrtTrace, IngestSaysNothingOfTheStartWhileTheLatencyFills) {
    Captured log;
    const auto t0 = util::mono_now();
    IngestTrace trace(log.logger, "@1 (stream 3)", t0);
    trace.message(*test::ts_payload(90000), t0 + seconds(1));
    trace.message(*test::ts_payload(90000 * 2), t0 + seconds(3)); // 2 s apart, at the start
    trace.check(t0 + seconds(3), nullptr);
    EXPECT_TRUE(log.text().empty()) << log.text();
}
