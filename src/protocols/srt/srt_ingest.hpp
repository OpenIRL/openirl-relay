// SRT ingest adapter. Also the shared machinery for the SRTLA
// ingest adapter, which differs only in the listener flag and
// the bonded per-peer stats.
#pragma once

#include "core/adapter.hpp"
#include "core/stats.hpp"
#include "core/stream_registry.hpp"
#include "protocols/srt/srt_common.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace relay::protocols::srt {

class SrtIngestAdapter : public core::IngestAdapter {
public:
    struct Options {
        int port = 4000;
        int backlog = 100;
        int latency_min_ms = 0; // floor on the listener socket (0 = off)
        int latency_max_ms = 0; // post-handshake reject above (0 = off)
        bool srtla = false;     // fork's SRTLA demux listener
        // Drop a publisher that has delivered no media for this long (0 = off).
        // libsrt alone keeps a connection up as long as anything arrives, so a
        // sender that only sends keepalives would hold the key forever.
        int idle_timeout_s = 0;
    };

    SrtIngestAdapter(Options opts, core::StreamRegistry& registry, std::string protocol_id);
    ~SrtIngestAdapter() override;

    std::string protocol_id() const override { return protocol_id_; }
    void start() override; // throws std::runtime_error on bind failure
    void stop() override;

protected:
    // SRTLA overrides: fill `peers`, drop the connection-level rtt.
    virtual void fill_bonded_stats(SRTSOCKET /*sock*/, core::PublisherStats& /*stats*/) {}

private:
    static int listen_callback(void* opaque, SRTSOCKET ns, int hsversion,
                               const sockaddr* peeraddr, const char* streamid);
    void accept_loop();
    void connection_loop(SRTSOCKET sock, std::shared_ptr<core::Stream> stream);
    void track(SRTSOCKET sock);
    void untrack(SRTSOCKET sock);
    void reap_finished_locked();

    const Options opts_;
    core::StreamRegistry& registry_;
    const std::string protocol_id_;

    SrtLib lib_;
    SRTSOCKET listener_ = SRT_INVALID_SOCK;
    std::atomic<bool> stopping_{false};
    std::thread accept_thread_;

    std::mutex mutex_;
    std::set<SRTSOCKET> active_;
    std::vector<std::thread> conn_threads_;
    std::vector<std::thread::id> finished_; // reaped by the accept loop
};

} // namespace relay::protocols::srt
