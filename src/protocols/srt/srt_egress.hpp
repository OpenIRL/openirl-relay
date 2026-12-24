// SRT egress adapter: players connect with the egress key in the
// streamid and pull the stream (MPEG-TS passthrough).
#pragma once

#include "core/adapter.hpp"
#include "core/stream_registry.hpp"
#include "protocols/srt/srt_common.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace relay::protocols::srt {

class SrtEgressAdapter : public core::EgressAdapter {
public:
    struct Options {
        int port = 4001;
        int backlog = 100;
        // Players have no latency minimum; only the cap applies.
        int latency_max_ms = 0;
        // Consumers persistently lagging are dropped after this many resyncs.
        int max_lag_events = 20;
    };

    SrtEgressAdapter(Options opts, core::StreamRegistry& registry);
    ~SrtEgressAdapter() override;

    std::string protocol_id() const override { return "srt"; }
    void start() override;
    void stop() override;

private:
    static int listen_callback(void* opaque, SRTSOCKET ns, int hsversion,
                               const sockaddr* peeraddr, const char* streamid);
    void accept_loop();
    void connection_loop(SRTSOCKET sock, std::unique_ptr<core::Consumer> consumer,
                         std::string egress_key, const std::string& who);
    void reap_finished_locked();

    const Options opts_;
    core::StreamRegistry& registry_;

    SrtLib lib_;
    SRTSOCKET listener_ = SRT_INVALID_SOCK;
    std::atomic<bool> stopping_{false};
    std::thread accept_thread_;

    std::mutex mutex_;
    std::set<SRTSOCKET> active_;
    std::vector<std::thread> conn_threads_;
    std::vector<std::thread::id> finished_;
};

} // namespace relay::protocols::srt
