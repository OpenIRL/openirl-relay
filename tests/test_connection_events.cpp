// Every connection attempt is an event: connection.accepted when a publisher
// or player gets in, connection.refused (with the reason) when it does not.
// Refusals reach observers through a bounded queue on its own thread, so a
// flood of attempts can neither stall the adapter that refused them nor grow
// without bound.
#include "core/event_queue.hpp"
#include "core/observer.hpp"
#include "core/stream_registry.hpp"
#include "ids/id_registry.hpp"

#include "test_support.hpp"

#include <gtest/gtest.h>

#include <atomic>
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

// Connection events as "type actor#stream_id key data_json".
struct Connections : core::StreamObserver {
    std::mutex mutex;
    std::vector<std::string> events;
    void on_event(const core::Event& e) override {
        std::lock_guard l(mutex);
        if (e.type.rfind("connection.", 0) != 0 && e.type != "stream.online") return;
        events.push_back(e.type + " " + (e.actor.empty() ? "-" : e.actor) + "#" +
                         std::to_string(e.stream_id) + " " + e.ingest_key + " " + e.data_json);
    }
    std::vector<std::string> seen() {
        std::lock_guard l(mutex);
        return events;
    }
    bool wait_for(std::size_t n) {
        return test::wait_until([&] { return seen().size() >= n; });
    }
};

struct Deny : core::AdmissionFilter {
    bool admit(const std::string&, const std::string&, const std::string&, std::int64_t, std::int64_t,
               const std::string&) override {
        return false;
    }
};

struct Wiring {
    std::shared_ptr<ids::IdRegistry> ids = make_ids();
    core::ObserverHub hub;
    std::shared_ptr<Connections> seen = std::make_shared<Connections>();
    core::StreamRegistry registry{fast_opts(), ids};
    std::string id = std::to_string(ids->get("live_a")->id);
    Wiring() {
        hub.add(seen);
        registry.set_observers(&hub);
    }
};

} // namespace

TEST(EventQueue, DeliversInOrderOnItsOwnThread) {
    std::mutex mutex;
    std::vector<std::string> got;
    std::thread::id worker;
    {
        core::EventQueue queue(16, [&](const core::Event& e) {
            std::lock_guard l(mutex);
            got.push_back(e.type);
            worker = std::this_thread::get_id();
        });
        queue.post(core::Event{"a", "", 0, "", "{}"});
        queue.post(core::Event{"b", "", 0, "", "{}"});
        queue.post(core::Event{"c", "", 0, "", "{}"});
        ASSERT_TRUE(test::wait_until([&] {
            std::lock_guard l(mutex);
            return got.size() == 3;
        }));
    }
    EXPECT_EQ(got, (std::vector<std::string>{"a", "b", "c"}));
    EXPECT_NE(worker, std::this_thread::get_id());
}

TEST(EventQueue, DropsWhenFullInsteadOfBlocking) {
    std::atomic<bool> release{false};
    std::atomic<int> delivered{0};
    core::EventQueue queue(8, [&](const core::Event&) {
        while (!release.load()) std::this_thread::sleep_for(1ms);
        ++delivered;
    });
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 1000; ++i) queue.post(core::Event{"refused", "", 0, "", "{}"});
    EXPECT_LT(std::chrono::steady_clock::now() - start, 500ms);
    EXPECT_GE(queue.dropped(), 1000u - 9u);
    release = true;
    ASSERT_TRUE(test::wait_until([&] { return delivered.load() >= 8; }));
    std::this_thread::sleep_for(50ms);
    EXPECT_LE(delivered.load(), 9);
}

TEST(ConnectionEvents, AnUnknownKeyIsRefusedWithoutNamingIt) {
    Wiring s;
    EXPECT_FALSE(s.registry.acquire_ingest("live_nope", "test", "203.0.113.7").stream);
    EXPECT_FALSE(s.registry.acquire_egress("play_nope", "203.0.113.8").stream);
    ASSERT_TRUE(s.seen->wait_for(2));
    EXPECT_EQ(s.seen->seen(),
              (std::vector<std::string>{
                  R"(connection.refused -#0  {"direction":"ingest","reason":"unknown_key","remote_addr":"203.0.113.7"})",
                  R"(connection.refused -#0  {"direction":"egress","reason":"unknown_key","remote_addr":"203.0.113.8"})"}));
}

TEST(ConnectionEvents, AFilterDenialNamesTheStream) {
    Wiring s;
    s.registry.add_admission_filter(std::make_shared<Deny>());
    EXPECT_FALSE(s.registry.acquire_ingest("live_a", "test", "198.51.100.1").stream);
    ASSERT_TRUE(s.seen->wait_for(1));
    EXPECT_EQ(s.seen->seen()[0],
              "connection.refused -#" + s.id +
                  R"( live_a {"direction":"ingest","reason":"denied","remote_addr":"198.51.100.1"})");
}

// A blocked source that keeps guessing is still guessing.
TEST(ConnectionEvents, AnUnknownKeyStaysUnknownWhenAFilterDeniesIt) {
    Wiring s;
    s.registry.add_admission_filter(std::make_shared<Deny>());
    EXPECT_FALSE(s.registry.acquire_ingest("live_nope", "test", "198.51.100.1").stream);
    ASSERT_TRUE(s.seen->wait_for(1));
    EXPECT_EQ(
        s.seen->seen()[0],
        R"(connection.refused -#0  {"direction":"ingest","reason":"unknown_key","remote_addr":"198.51.100.1"})");
}

// Accepted and online are delivered in order on the caller's thread;
// refusals come through their queue, so they may overtake or trail them.
TEST(ConnectionEvents, AcceptedComesBeforeOnlineAndRefusalsSayWhy) {
    Wiring s;
    EXPECT_FALSE(s.registry.acquire_egress("play_a", "10.0.0.9").stream); // not live yet
    auto first = s.registry.acquire_ingest("live_a", "test", "10.0.0.1");
    ASSERT_TRUE(first.stream);
    EXPECT_FALSE(s.registry.acquire_ingest("live_a", "test", "10.0.0.2").stream); // busy
    EXPECT_TRUE(s.registry.acquire_egress("play_a", "10.0.0.9").stream);
    ASSERT_TRUE(s.seen->wait_for(5));
    std::vector<std::string> in_order;
    std::vector<std::string> refusals;
    for (const auto& e : s.seen->seen())
        (e.rfind("connection.refused", 0) == 0 ? refusals : in_order).push_back(e);
    const std::string at = "#" + s.id + " live_a ";
    EXPECT_EQ(in_order, (std::vector<std::string>{
                            "connection.accepted -" + at +
                                R"({"direction":"ingest","remote_addr":"10.0.0.1"})",
                            "stream.online -" + at + "{}",
                            "connection.accepted -" + at +
                                R"({"direction":"egress","remote_addr":"10.0.0.9"})"}));
    EXPECT_EQ(refusals, (std::vector<std::string>{
                            "connection.refused -" + at +
                                R"({"direction":"egress","reason":"not_live","remote_addr":"10.0.0.9"})",
                            "connection.refused -" + at +
                                R"({"direction":"ingest","reason":"busy","remote_addr":"10.0.0.2"})"}));
}

// The handshake (SRT) asks once and reports its own refusals; attaching the
// admitted connection reports only what happens there.
TEST(ConnectionEvents, AScreenedHandshakeReportsItsRefusal) {
    Wiring s;
    EXPECT_EQ(s.registry.screen_ingest("live_nope", "192.0.2.5"),
              core::StreamRegistry::Screen::kRefused);
    EXPECT_EQ(s.registry.screen_egress("play_a", "192.0.2.6"),
              core::StreamRegistry::Screen::kNotLive);
    EXPECT_EQ(s.registry.screen_ingest("live_a", "192.0.2.7"),
              core::StreamRegistry::Screen::kAdmitted);
    s.registry.refused("ingest", "malformed", 0, "", "192.0.2.8");
    ASSERT_TRUE(s.seen->wait_for(3));
    const auto events = s.seen->seen();
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[0],
              R"(connection.refused -#0  {"direction":"ingest","reason":"unknown_key","remote_addr":"192.0.2.5"})");
    EXPECT_EQ(events[1], "connection.refused -#" + s.id +
                             R"( live_a {"direction":"egress","reason":"not_live","remote_addr":"192.0.2.6"})");
    EXPECT_EQ(events[2],
              R"(connection.refused -#0  {"direction":"ingest","reason":"malformed","remote_addr":"192.0.2.8"})");
}
