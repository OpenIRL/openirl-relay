// SRT egress adapter: players connect with the egress key in the
// streamid and pull the stream (MPEG-TS passthrough).
#pragma once

#include "core/adapter.hpp"
#include "core/stream_registry.hpp"
#include "protocols/srt/srt_common.hpp"

#include <atomic>
#include <map>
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
        // Players at most, in total, per stream and per player key (0 = off).
        int max_players = 0;
        int max_players_per_stream = 0;
        int max_players_per_key = 0;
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
    // The player limit a new player of this key would exceed ("relay", "stream" or
    // "player key"), or nullptr. reserve_player() counts the player when none is hit.
    const char* player_limit(const std::string& key, const core::Stream* stream) const;
    const char* reserve_player(const std::string& key, const core::Stream& stream);
    void release_player(const std::string& key);

    const Options opts_;
    core::StreamRegistry& registry_;

    SrtLib lib_;
    SRTSOCKET listener_ = SRT_INVALID_SOCK;
    std::atomic<bool> stopping_{false};
    std::thread accept_thread_;

    std::mutex mutex_;
    std::set<SRTSOCKET> active_;

    // Player counts for the limits. Held only around the counts, never around a
    // libsrt call: the listen callback takes it on libsrt's receive thread.
    mutable std::mutex limits_mutex_;
    int players_ = 0;
    std::map<std::string, int> players_per_key_;
    std::vector<std::thread> conn_threads_;
    std::vector<std::thread::id> finished_;
};

} // namespace relay::protocols::srt
