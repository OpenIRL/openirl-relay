// Live publisher statistics snapshot, filled by the ingest adapter on a ~1 s
// cadence and served by the stats controller.
#pragma once

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace relay::core {

// One bonded link (SRTLA / multipath RIST). Absent values are omitted from the
// JSON rather than sent as 0 — librist, for one, measures no per-link payload
// rate or jitter, and a 0 there reads as "no traffic" instead of "not measured".
struct PeerStats {
    std::string connection_id; // 8-hex, anonymized
    std::optional<std::uint32_t> bitrate_kbps;    // usable payload, this link
    std::optional<std::uint32_t> throughput_kbps; // incl. retransmits, this link
    std::optional<double> rtt_ms;
    std::optional<double> jitter_ms;
    std::optional<std::uint64_t> uptime_s;
};

struct PublisherStats {
    std::uint64_t dropped_pkts = 0;
    std::optional<double> rtt_ms; // absent for bonded ingest (peers carry rtt)
    std::int64_t buffer_ms = 0;
    std::uint32_t bitrate_kbps = 0;    // usable payload (group total when bonded)
    std::uint32_t throughput_kbps = 0; // incl. retransmits (Σ peers when bonded)
    std::uint64_t uptime_s = 0;
    // Negotiated latency; absent for protocols that negotiate none (RIST sizes
    // a receiver buffer instead — `buffer_ms` carries the meaning there).
    std::optional<std::int64_t> latency_ms;
    // Delivered share in %, from SRT receive-side quality (whole stream,
    // aggregate for bonded). Absent for transports that do not report it.
    std::optional<double> quality;
    // Connection-level jitter; absent when measured per link (SRT/SRTLA).
    std::optional<double> jitter_ms;
    std::vector<PeerStats> peers; // non-empty => bonded shape
};

// The bonded links as a JSON array: the `peers` shape of /stats/{key},
// also handed to observers as StatsSample::peers_json. A value
// the transport does not measure is omitted, never sent as 0.
nlohmann::json peers_to_json(const std::vector<PeerStats>& peers);

} // namespace relay::core
