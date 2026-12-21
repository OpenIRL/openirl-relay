// SRT ingest -> registry -> SRT egress over loopback with real libsrt sockets.
#include "core/observer.hpp"
#include "core/stream_registry.hpp"
#include "ids/id_registry.hpp"
#include "protocols/srt/srt_egress.hpp"
#include "protocols/srt/srt_ingest.hpp"

#include "test_support.hpp"
#include "util/log.hpp"

#include <gtest/gtest.h>
#include <spdlog/sinks/ostream_sink.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace relay;
using namespace std::chrono_literals;

namespace {

int free_udp_port() {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    ::close(fd);
    return ntohs(addr.sin_port);
}

// A libsrt caller socket; closed on destruction.
struct SrtClient {
    SRTSOCKET sock = SRT_INVALID_SOCK;

    ~SrtClient() {
        if (sock != SRT_INVALID_SOCK) srt_close(sock);
    }

    bool connect(int port, const std::string& streamid, int latency_ms = 120) {
        sock = srt_create_socket();
        const int conn_timeout_ms = 3000;
        srt_setsockflag(sock, SRTO_CONNTIMEO, &conn_timeout_ms, sizeof(conn_timeout_ms));
        srt_setsockflag(sock, SRTO_LATENCY, &latency_ms, sizeof(latency_ms));
        srt_setsockflag(sock, SRTO_STREAMID, streamid.c_str(),
                        static_cast<int>(streamid.size()));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<std::uint16_t>(port));
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return srt_connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) !=
               SRT_ERROR;
    }

    // True while libsrt still reports the connection as up.
    bool connected() const { return srt_getsockstate(sock) == SRTS_CONNECTED; }

    // The relay may accept the handshake and close right after; a read is
    // what surfaces that on the caller side.
    bool dropped_within(std::chrono::milliseconds timeout) {
        const int poll_ms = 100;
        srt_setsockflag(sock, SRTO_RCVTIMEO, &poll_ms, sizeof(poll_ms));
        return test::wait_until(
            [&] {
                if (!connected()) return true;
                char buf[1500];
                if (srt_recvmsg(sock, buf, sizeof(buf)) >= 0) return false;
                const int err = srt_getlasterror(nullptr);
                return err != SRT_ETIMEOUT && err != SRT_EASYNCRCV;
            },
            timeout);
    }
};

struct PlayerLimits {
    int total = 0;
    int per_stream = 0;
    int per_key = 0;
};

struct Relay {
    std::shared_ptr<ids::IdRegistry> ids =
        std::make_shared<ids::IdRegistry>(std::make_shared<test::FakeStorage>());
    core::StreamRegistry registry{core::StreamRegistry::Options{}, ids};
    int ingest_port = free_udp_port();
    int egress_port = free_udp_port();
    std::unique_ptr<protocols::srt::SrtIngestAdapter> ingest;
    std::unique_ptr<protocols::srt::SrtEgressAdapter> egress;

    explicit Relay(int latency_max_ms = 0, PlayerLimits limits = {}) {
        ids->create("Camera 1", "live_a", {"play_a"});
        protocols::srt::SrtIngestAdapter::Options in;
        in.port = ingest_port;
        in.latency_max_ms = latency_max_ms;
        ingest = std::make_unique<protocols::srt::SrtIngestAdapter>(in, registry, "srt");
        protocols::srt::SrtEgressAdapter::Options out;
        out.port = egress_port;
        out.max_players = limits.total;
        out.max_players_per_stream = limits.per_stream;
        out.max_players_per_key = limits.per_key;
        egress = std::make_unique<protocols::srt::SrtEgressAdapter>(out, registry);
        ingest->start();
        egress->start();
    }
    ~Relay() {
        egress->stop();
        ingest->stop();
        registry.shutdown_all();
    }

    bool live(const std::string& key) {
        return test::wait_until([&] {
            auto s = registry.find_live(key);
            return s && s->has_producer();
        });
    }
};

std::vector<char> numbered_payload(std::uint32_t n) {
    std::vector<char> buf(1316, static_cast<char>(n & 0xff));
    std::memcpy(buf.data(), &n, sizeof(n));
    return buf;
}

} // namespace

TEST(SrtEndToEnd, PublishThenPlayDeliversPayloadsInOrder) {
    Relay relay;
    SrtClient publisher;
    ASSERT_TRUE(publisher.connect(relay.ingest_port, "live_a"));
    ASSERT_TRUE(relay.live("live_a"));
    SrtClient player;
    ASSERT_TRUE(player.connect(relay.egress_port, "play_a"));

    std::vector<std::uint32_t> received;
    std::thread reader([&] {
        const int timeout_ms = 2000;
        srt_setsockflag(player.sock, SRTO_RCVTIMEO, &timeout_ms, sizeof(timeout_ms));
        char buf[1500];
        while (received.size() < 100) {
            const int n = srt_recvmsg(player.sock, buf, sizeof(buf));
            if (n <= 0) break;
            ASSERT_EQ(n, 1316);
            std::uint32_t seq = 0;
            std::memcpy(&seq, buf, sizeof(seq));
            received.push_back(seq);
        }
    });
    // The player joins at the live edge; give its consumer time to attach.
    std::this_thread::sleep_for(200ms);
    for (std::uint32_t i = 0; i < 100; ++i) {
        const auto payload = numbered_payload(i);
        ASSERT_NE(srt_sendmsg(publisher.sock, payload.data(), static_cast<int>(payload.size()),
                              -1, 1),
                  SRT_ERROR);
        std::this_thread::sleep_for(2ms);
    }
    reader.join();

    ASSERT_EQ(received.size(), 100u);
    for (std::uint32_t i = 0; i < received.size(); ++i) EXPECT_EQ(received[i], i);
}

TEST(SrtEndToEnd, UnknownIngestKeyIsRejectedAtHandshake) {
    Relay relay;
    SrtClient publisher;
    EXPECT_FALSE(publisher.connect(relay.ingest_port, "live_nope"));
    EXPECT_EQ(srt_getrejectreason(publisher.sock), SRT_REJC_PREDEFINED + 403);
}

TEST(SrtEndToEnd, PlayerKeyCannotPublish) {
    Relay relay;
    SrtClient publisher;
    EXPECT_FALSE(publisher.connect(relay.ingest_port, "play_a"));
}

TEST(SrtEndToEnd, SecondPublisherIsRejected) {
    Relay relay;
    SrtClient first;
    ASSERT_TRUE(first.connect(relay.ingest_port, "live_a"));
    ASSERT_TRUE(relay.live("live_a"));

    SrtClient second;
    EXPECT_FALSE(second.connect(relay.ingest_port, "live_a"));
    EXPECT_EQ(srt_getrejectreason(second.sock), SRT_REJC_PREDEFINED + 409);
    EXPECT_FALSE(first.dropped_within(300ms));
}

TEST(SrtEndToEnd, PlayerIsRejectedWhileNoPublisherIsLive) {
    Relay relay;
    SrtClient player;
    EXPECT_FALSE(player.connect(relay.egress_port, "play_a"));
    EXPECT_EQ(srt_getrejectreason(player.sock), SRT_REJC_PREDEFINED + 503);
}

TEST(SrtEndToEnd, PublisherAboveTheLatencyCapIsDropped) {
    Relay relay(500);
    SrtClient publisher;
    // Only known after the handshake: the relay closes the socket, which the
    // caller notices at its idle timeout.
    const bool handshake = publisher.connect(relay.ingest_port, "live_a", 2000);
    EXPECT_TRUE(!handshake || publisher.dropped_within(8s));
    auto stream = relay.registry.find_live("live_a");
    EXPECT_TRUE(!stream || !stream->has_producer());
}

TEST(SrtEndToEnd, KickDisconnectsThePublisher) {
    Relay relay;
    SrtClient publisher;
    ASSERT_TRUE(publisher.connect(relay.ingest_port, "live_a"));
    ASSERT_TRUE(relay.live("live_a"));

    ASSERT_TRUE(relay.registry.kick_stream("live_a"));

    // The adapter's read loop notices on its next read and closes the socket.
    const std::vector<char> payload = numbered_payload(1);
    srt_sendmsg(publisher.sock, payload.data(), static_cast<int>(payload.size()), -1, 1);
    EXPECT_TRUE(publisher.dropped_within(8s));
}

namespace {

// Records the address admission saw per direction.
struct AddrRecorder : core::AdmissionFilter {
    std::mutex mutex;
    std::vector<std::string> seen;
    bool admit(const std::string& direction, const std::string&, const std::string&,
               std::int64_t, std::int64_t, const std::string& remote_addr) override {
        std::lock_guard lock(mutex);
        seen.push_back(direction + " " + remote_addr);
        return true;
    }
};

} // namespace

// Regression: SRT handed "ip:port" to the admission filters, which match on
// the IP alone, so access-control rules never matched an SRT peer.
TEST(SrtEndToEnd, AdmissionSeesThePeerIpWithoutAPort) {
    Relay relay;
    auto recorder = std::make_shared<AddrRecorder>();
    relay.registry.add_admission_filter(recorder);
    SrtClient publisher;
    ASSERT_TRUE(publisher.connect(relay.ingest_port, "live_a"));
    ASSERT_TRUE(relay.live("live_a"));
    SrtClient player;
    ASSERT_TRUE(player.connect(relay.egress_port, "play_a"));
    ASSERT_TRUE(test::wait_until([&] {
        std::lock_guard lock(recorder->mutex);
        return recorder->seen.size() >= 2;
    }));
    std::lock_guard lock(recorder->mutex);
    EXPECT_EQ(recorder->seen,
              (std::vector<std::string>{"ingest 127.0.0.1", "egress 127.0.0.1"}));
}

namespace {

// Records every admission call and denies the keys it is told to.
struct KeyRecorder : core::AdmissionFilter {
    std::mutex mutex;
    std::vector<std::string> seen; // "<direction> <key> <ingest_key> <stream_id> <ip>"
    std::string deny_key;
    bool admit(const std::string& direction, const std::string& key,
               const std::string& ingest_key, std::int64_t stream_id, std::int64_t,
               const std::string& remote_addr) override {
        std::lock_guard lock(mutex);
        seen.push_back(direction + " " + key + " " + (ingest_key.empty() ? "-" : ingest_key) +
                       " " + std::to_string(stream_id) + " " + remote_addr);
        return key != deny_key;
    }
    std::vector<std::string> calls() {
        std::lock_guard lock(mutex);
        return seen;
    }
};

} // namespace

// A key guesser over SRT never got past the handshake, so no admission
// filter ever saw the attempt and none could block the source.
TEST(SrtEndToEnd, AnUnknownKeyReachesAdmissionInTheHandshake) {
    Relay relay;
    auto recorder = std::make_shared<KeyRecorder>();
    relay.registry.add_admission_filter(recorder);
    SrtClient publisher;
    EXPECT_FALSE(publisher.connect(relay.ingest_port, "live_nope"));
    EXPECT_EQ(srt_getrejectreason(publisher.sock), SRT_REJC_PREDEFINED + 403);
    SrtClient player;
    EXPECT_FALSE(player.connect(relay.egress_port, "play_nope"));
    EXPECT_EQ(srt_getrejectreason(player.sock), SRT_REJC_PREDEFINED + 403);
    EXPECT_EQ(recorder->calls(), (std::vector<std::string>{"ingest live_nope - 0 127.0.0.1",
                                                           "egress play_nope - 0 127.0.0.1"}));
}

TEST(SrtEndToEnd, ADeniedPublisherIsRefusedInTheHandshakeLikeAnUnknownKey) {
    Relay relay;
    auto recorder = std::make_shared<KeyRecorder>();
    recorder->deny_key = "live_a";
    relay.registry.add_admission_filter(recorder);
    SrtClient publisher;
    EXPECT_FALSE(publisher.connect(relay.ingest_port, "live_a"));
    EXPECT_EQ(srt_getrejectreason(publisher.sock), SRT_REJC_PREDEFINED + 403);
    EXPECT_EQ(relay.registry.find_live("live_a"), nullptr);
}

// The handshake asks the filters; attaching the connection does not ask
// again, so a filter that counts sees each connection once.
TEST(SrtEndToEnd, AdmissionIsAskedOncePerConnection) {
    Relay relay;
    auto recorder = std::make_shared<KeyRecorder>();
    relay.registry.add_admission_filter(recorder);
    SrtClient publisher;
    ASSERT_TRUE(publisher.connect(relay.ingest_port, "live_a"));
    ASSERT_TRUE(relay.live("live_a"));
    SrtClient player;
    ASSERT_TRUE(player.connect(relay.egress_port, "play_a"));
    std::this_thread::sleep_for(200ms);
    const auto id = std::to_string(relay.ids->get("live_a")->id);
    EXPECT_EQ(recorder->calls(),
              (std::vector<std::string>{"ingest live_a live_a " + id + " 127.0.0.1",
                                        "egress play_a live_a " + id + " 127.0.0.1"}));
}

namespace {

struct RefusalLog : core::StreamObserver {
    std::mutex mutex;
    std::vector<std::string> refused;
    void on_event(const core::Event& e) override {
        if (e.type != "connection.refused") return;
        std::lock_guard l(mutex);
        refused.push_back(e.data_json);
    }
    std::vector<std::string> seen() {
        std::lock_guard l(mutex);
        return refused;
    }
};

} // namespace

// What a guesser does over SRT is an event too: the handshake reports it.
TEST(SrtEndToEnd, RefusedHandshakesAreEvents) {
    core::ObserverHub hub; // outlives the relay that reports to it
    Relay relay;
    auto log = std::make_shared<RefusalLog>();
    hub.add(log);
    relay.registry.set_observers(&hub);
    SrtClient guesser;
    EXPECT_FALSE(guesser.connect(relay.ingest_port, "live_nope"));
    SrtClient wrong_mode;
    EXPECT_FALSE(wrong_mode.connect(relay.egress_port, "#!::m=publish,r=live_a"));
    ASSERT_TRUE(test::wait_until([&] { return log->seen().size() >= 2; }));
    EXPECT_EQ(log->seen(),
              (std::vector<std::string>{
                  R"({"direction":"ingest","reason":"unknown_key","remote_addr":"127.0.0.1"})",
                  R"({"direction":"egress","reason":"malformed","remote_addr":"127.0.0.1"})"}));
}

TEST(SrtEndToEnd, PlayerKeyLimitRefusesTheNextPlayerUntilOneLeaves) {
    Relay relay(0, {.per_key = 1});
    SrtClient publisher;
    ASSERT_TRUE(publisher.connect(relay.ingest_port, "live_a"));
    ASSERT_TRUE(relay.live("live_a"));

    auto first = std::make_unique<SrtClient>();
    ASSERT_TRUE(first->connect(relay.egress_port, "play_a"));
    ASSERT_TRUE(test::wait_until([&] { return relay.registry.find_live("live_a")->consumer_count() == 1; }));
    SrtClient second;
    EXPECT_FALSE(second.connect(relay.egress_port, "play_a")); // refused in the handshake
    EXPECT_TRUE(first->connected());

    first.reset(); // the slot is released when the player leaves
    ASSERT_TRUE(test::wait_until([&] { return relay.registry.find_live("live_a")->consumer_count() == 0; }, 5s));
    SrtClient third;
    ASSERT_TRUE(third.connect(relay.egress_port, "play_a"));
    EXPECT_FALSE(third.dropped_within(500ms));
}

TEST(SrtEndToEnd, StreamAndTotalPlayerLimitsRefuseTheNextPlayer) {
    for (const PlayerLimits limits : {PlayerLimits{.per_stream = 2},
                                            PlayerLimits{.total = 2}}) {
        Relay relay(0, limits);
        SrtClient publisher;
        ASSERT_TRUE(publisher.connect(relay.ingest_port, "live_a"));
        ASSERT_TRUE(relay.live("live_a"));
        SrtClient a, b, c;
        ASSERT_TRUE(a.connect(relay.egress_port, "play_a"));
        ASSERT_TRUE(b.connect(relay.egress_port, "play_a"));
        ASSERT_TRUE(test::wait_until([&] { return relay.registry.find_live("live_a")->consumer_count() == 2; }));
        EXPECT_FALSE(c.connect(relay.egress_port, "play_a")); // refused in the handshake
        EXPECT_TRUE(a.connected());
        EXPECT_TRUE(b.connected());
    }
}

// Keys are credentials: a publisher and a player coming and going log the
// stream and the player key by id, never the keys.
TEST(SrtEndToEnd, KeysStayOutOfTheLog) {
    std::ostringstream out;
    auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(out);
    std::vector<std::shared_ptr<spdlog::logger>> loggers;
    for (const char* name : {"srt-ingest", "srt-egress", "registry"}) {
        auto logger = log::for_component(name);
        logger->sinks().push_back(sink);
        loggers.push_back(logger);
    }
    {
        Relay relay;
        auto publisher = std::make_unique<SrtClient>();
        ASSERT_TRUE(publisher->connect(relay.ingest_port, "live_a"));
        ASSERT_TRUE(relay.live("live_a"));
        auto player = std::make_unique<SrtClient>();
        ASSERT_TRUE(player->connect(relay.egress_port, "play_a"));
        ASSERT_TRUE(test::wait_until(
            [&] { return relay.registry.find_live("live_a")->consumer_count() == 1; }));
        EXPECT_EQ(relay.registry.revoke_egress("play_a"), 1);
        player.reset();
        publisher.reset();
        ASSERT_TRUE(test::wait_until([&] {
            auto s = relay.registry.find_live("live_a");
            return !s || !s->has_producer();
        }, 5s));
    }
    for (auto& logger : loggers) logger->sinks().pop_back();

    const std::string text = out.str();
    EXPECT_NE(text.find("connected"), std::string::npos) << text;
    EXPECT_EQ(text.find("live_a"), std::string::npos) << text;
    EXPECT_EQ(text.find("play_a"), std::string::npos) << text;
}
