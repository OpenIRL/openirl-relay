#include "core/stats.hpp"

#include <nlohmann/json.hpp>

namespace relay::core {

nlohmann::json peers_to_json(const std::vector<PeerStats>& peers) {
    nlohmann::json out = nlohmann::json::array();
    for (const auto& p : peers) {
        nlohmann::json peer{{"connection_id", p.connection_id}};
        // Only what the transport actually measures.
        if (p.bitrate_kbps) peer["bitrate"] = *p.bitrate_kbps;
        if (p.throughput_kbps) peer["throughput"] = *p.throughput_kbps;
        if (p.rtt_ms) peer["rtt"] = *p.rtt_ms;
        if (p.jitter_ms) peer["jitter"] = *p.jitter_ms;
        if (p.uptime_s) peer["uptime"] = *p.uptime_s;
        out.push_back(std::move(peer));
    }
    return out;
}

double delivered_pct(std::uint64_t received, std::uint64_t dropped) {
    const std::uint64_t due = received + dropped;
    if (due == 0) return 100.0;
    return 100.0 * static_cast<double>(received) / static_cast<double>(due);
}

} // namespace relay::core
