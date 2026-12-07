// Delivers events on a thread of its own, in order, through a bounded queue.
// For events a client can cause at will (a refused connection): the thread
// that refused it only posts, so a slow observer never stalls an adapter, and
// a flood of attempts is dropped beyond the capacity instead of growing
// without bound.
#pragma once

#include "core/observer.hpp"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace relay::core {

class EventQueue {
public:
    using Sink = std::function<void(const Event&)>;

    EventQueue(std::size_t capacity, Sink sink)
        : capacity_(capacity), sink_(std::move(sink)), worker_([this] { run(); }) {}

    ~EventQueue() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        cv_.notify_all();
        worker_.join();
    }

    EventQueue(const EventQueue&) = delete;
    EventQueue& operator=(const EventQueue&) = delete;

    // Never blocks; drops the event when the queue is full.
    void post(Event event) {
        {
            std::lock_guard lock(mutex_);
            if (pending_.size() >= capacity_) {
                ++dropped_;
                return;
            }
            pending_.push_back(std::move(event));
        }
        cv_.notify_one();
    }

    std::uint64_t dropped() const {
        std::lock_guard lock(mutex_);
        return dropped_;
    }

private:
    void run() {
        std::unique_lock lock(mutex_);
        for (;;) {
            cv_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
            if (stopping_) return; // what is still queued is dropped on shutdown
            Event next = std::move(pending_.front());
            pending_.pop_front();
            lock.unlock();
            sink_(next);
            lock.lock();
        }
    }

    const std::size_t capacity_;
    const Sink sink_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Event> pending_;
    std::uint64_t dropped_ = 0;
    bool stopping_ = false;
    std::thread worker_; // last: starts once everything above exists
};

} // namespace relay::core
