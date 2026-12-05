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

} // namespace relay::core
