#include "protocols/srtla/srtla_ingest.hpp"

#include "util/log.hpp"

#include <algorithm>
#include <cstdio>

namespace relay::protocols::srtla {
namespace {

std::string hex8(std::uint32_t v) {
    char buf[9];
    std::snprintf(buf, sizeof(buf), "%08x", v);
    return buf;
}

} // namespace

SrtlaIngestAdapter::SrtlaIngestAdapter(Options opts, core::StreamRegistry& registry)
    : SrtIngestAdapter(
          srt::SrtIngestAdapter::Options{opts.port, opts.backlog, opts.latency_min_ms,
                                         opts.latency_max_ms, /*srtla=*/true,
                                         opts.idle_timeout_s},
          registry, "srtla") {}

bool SrtlaIngestAdapter::supported() {
    // Probe at runtime so a build against a stock libsrt (without the SRTLA
    // patch) degrades gracefully instead of failing the server.
    const SRTSOCKET probe = srt_create_socket();
    if (probe == SRT_INVALID_SOCK) return false;
    const int on = 1;
    const bool ok = srt_setsockflag(probe, SRTO_SRTLA, &on, sizeof(on)) != SRT_ERROR;
    srt_close(probe);
    return ok;
}

void SrtlaIngestAdapter::start() {
    if (!supported()) {
        log::for_component("srtla-ingest")
            ->warn("SRTLA unavailable (libsrt without the SRTLA patch); listener disabled");
        return;
    }
    SrtIngestAdapter::start();
}

void SrtlaIngestAdapter::fill_bonded_stats(SRTSOCKET sock, core::PublisherStats& stats) {
    SRT_SRTLA_STATS s{};
    if (srt_srtla_stats(sock, &s) == SRT_ERROR || s.valid == 0 || s.numPeers == 0) return;

    // Bonded shape: the connection-level rtt is misleading (it reflects only
    // the fastest path) and is omitted; each peer carries its own.
    const double group_rtt = stats.rtt_ms.value_or(0.0);
    stats.rtt_ms.reset();

    // The fork reports smoothed *relative* one-way transit per link; the
    // consumer anchors to the connection msRTT: the fastest link gets msRTT,
    // slower links add twice their extra one-way transit.
    std::int32_t min_transit = s.peers[0].transitUs;
    for (int i = 1; i < s.numPeers && i < SRT_SRTLA_MAX_PEERS; ++i)
        min_transit = std::min(min_transit, s.peers[i].transitUs);

    std::uint32_t total_throughput = 0;
    stats.peers.clear();
    for (int i = 0; i < s.numPeers && i < SRT_SRTLA_MAX_PEERS; ++i) {
        const auto& p = s.peers[i];
        core::PeerStats out;
        out.connection_id = hex8(p.connectionId);
        out.bitrate_kbps = p.kbpsRecvUnique;
        out.throughput_kbps = p.kbpsRecvRate;
        out.rtt_ms = group_rtt + 2.0 * static_cast<double>(p.transitUs - min_transit) / 1000.0;
        out.jitter_ms = static_cast<double>(p.usJitter) / 1000.0;
        out.uptime_s = s.nowMs >= p.establishedMs ? (s.nowMs - p.establishedMs) / 1000 : 0;
        total_throughput += p.kbpsRecvRate;
        stats.peers.push_back(std::move(out));
    }
    // Group throughput is the sum of the peers.
    stats.throughput_kbps = total_throughput;
}

} // namespace relay::protocols::srtla
