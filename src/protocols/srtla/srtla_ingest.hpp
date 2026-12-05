// SRTLA ingest adapter. The bonding protocol lives in the
// patched libsrt fork ("in-libsrt SRTLA demux") — this adapter only turns on
// the fork's SRTLA listener mode and reads its per-peer stats; everything
// else is plain SRT ingest.
#pragma once

#include "protocols/srt/srt_ingest.hpp"

namespace relay::protocols::srtla {

class SrtlaIngestAdapter : public srt::SrtIngestAdapter {
public:
    struct Options {
        int port = 5000;
        int backlog = 100;
        int latency_min_ms = 0;
        int latency_max_ms = 0;
        int idle_timeout_s = 0;
    };

    SrtlaIngestAdapter(Options opts, core::StreamRegistry& registry);

    // True when the linked libsrt actually supports SRTO_SRTLA; when false,
    // start() logs "SRTLA unavailable" and disables the listener instead of
    // failing the server.
    static bool supported();

    void start() override;

protected:
    // Bonded shape: no connection-level rtt, peers[] filled from
    // srt_srtla_stats().
    void fill_bonded_stats(SRTSOCKET sock, core::PublisherStats& stats) override;
};

} // namespace relay::protocols::srtla
