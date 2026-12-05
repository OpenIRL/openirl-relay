#include "media/ring_buffer.hpp"

#include <gtest/gtest.h>

#include <thread>

using namespace relay::media;
using namespace std::chrono_literals;

namespace {

std::shared_ptr<const std::vector<std::uint8_t>> payload(std::size_t n, std::uint8_t fill) {
    return std::make_shared<std::vector<std::uint8_t>>(n, fill);
}

} // namespace

TEST(RingBuffer, ProducerConsumerInOrder) {
    RingBuffer ring(3000);
    ring.push(payload(10, 1));
    ring.push(payload(10, 2));

    auto a = ring.read_from(0, 0ms);
    ASSERT_TRUE(a.has_value());
    EXPECT_EQ(a->unit.offset, 0u);
    EXPECT_FALSE(a->lagged);
    EXPECT_EQ(a->unit.payload->at(0), 1);

    auto b = ring.read_from(1, 0ms);
    ASSERT_TRUE(b.has_value());
    EXPECT_EQ(b->unit.offset, 1u);
    EXPECT_EQ(b->unit.payload->at(0), 2);
}

TEST(RingBuffer, ReadTimesOutWithoutData) {
    RingBuffer ring(3000);
    const auto r = ring.read_from(0, 20ms);
    EXPECT_FALSE(r.has_value());
}

TEST(RingBuffer, BlockedReaderWakesOnPush) {
    RingBuffer ring(3000);
    std::thread producer([&] {
        std::this_thread::sleep_for(30ms);
        ring.push(payload(4, 7));
    });
    const auto r = ring.read_from(0, 2000ms);
    producer.join();
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->unit.payload->at(0), 7);
}

TEST(RingBuffer, LaggedConsumerResyncsForward) {
    // Tiny byte budget forces eviction of the oldest units.
    RingBuffer ring(60000, /*capacity_bytes=*/64);
    for (int i = 0; i < 10; ++i) ring.push(payload(32, static_cast<std::uint8_t>(i)));

    const auto r = ring.read_from(0, 0ms);
    ASSERT_TRUE(r.has_value());
    EXPECT_TRUE(r->lagged);
    EXPECT_GT(r->unit.offset, 0u); // gap dropped, resynced to the oldest retained
}

TEST(RingBuffer, OverflowNeverBlocksProducer) {
    RingBuffer ring(60000, 64);
    for (int i = 0; i < 1000; ++i) ring.push(payload(32, 0));
    EXPECT_EQ(ring.next_offset(), 1000u);
}

TEST(RingBuffer, CloseWakesAndDrains) {
    RingBuffer ring(3000);
    ring.push(payload(4, 9));
    ring.close();

    // Data still drains after close...
    const auto r = ring.read_from(0, 0ms);
    ASSERT_TRUE(r.has_value());
    // ...then reads end.
    const auto end = ring.read_from(1, 0ms);
    EXPECT_FALSE(end.has_value());
    EXPECT_TRUE(ring.closed());
}
