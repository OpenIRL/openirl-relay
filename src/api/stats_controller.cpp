#include "api/stats_controller.hpp"

#include "build_info.hpp"
#include "core/streamid.hpp"

#include <nlohmann/json.hpp>

namespace relay::api {

using nlohmann::json;

StatsController::StatsController(core::StreamRegistry& registry) : registry_(registry) {}

std::string StatsController::stats_json(const core::PublisherStats& s) {
    json publisher{
        {"dropped_pkts", s.dropped_pkts},
        {"buffer", s.buffer_ms},
        {"bitrate", s.bitrate_kbps},
        {"throughput", s.throughput_kbps},
        {"uptime", s.uptime_s},
    };
    // Omitted rather than sent as 0 when the protocol negotiates no latency —
    // same rule as `rtt` below and as the absent "publisher" key.
    if (s.latency_ms) publisher["latency"] = *s.latency_ms;
    if (s.quality) publisher["quality"] = *s.quality;
    if (s.delivered) publisher["delivered"] = *s.delivered;
    if (s.jitter_ms) publisher["jitter"] = *s.jitter_ms;
    if (s.peers.empty()) {
        // Single connection: connection-level rtt.
        publisher["rtt"] = s.rtt_ms.value_or(0.0);
    } else {
        // Bonded: no connection-level rtt; per-link values in `peers`.
        publisher["peers"] = core::peers_to_json(s.peers);
    }
    return json{{"status", "ok"}, {"publisher", std::move(publisher)}}.dump();
}

std::string StatsController::offline_json() {
    // Note: no "publisher" key at all (not publisher: null).
    return json{{"status", "ok"}, {"message", "Publisher is currently not streaming"}}.dump();
}

std::string StatsController::error_json(const std::string& message) {
    return json{{"status", "error"}, {"message", message}}.dump();
}

void StatsController::mount(httplib::Server& server) {
    // Note: /health lives on the MANAGEMENT listener (auth-exempt there); the
    // public surface serves stats only.

    // Keys may contain '/' → greedy trailing capture.
    server.Get(R"(/stats/(.+))", [this](const httplib::Request& req, httplib::Response& res) {
        res.set_header("Cache-Control", "no-store");
        const std::string raw = req.matches[1];
        const auto normalized = core::normalize_streamid(raw);
        if (!normalized) {
            res.status = 404;
            res.set_content(error_json("unknown player key"), "application/json");
            return;
        }
        // The stats surface is keyed by the PLAYER (egress) key only.
        const auto auth = registry_.authorizer()->authorize_egress(normalized->key);
        if (!auth.allowed) {
            res.status = 404;
            res.set_content(error_json("unknown player key"), "application/json");
            return;
        }
        auto stream = registry_.find_live(auth.ingest_key);
        if (!stream) {
            res.set_content(offline_json(), "application/json");
            return;
        }
        const auto stats = stream->publisher_stats();
        if (!stats) {
            res.set_content(offline_json(), "application/json");
            return;
        }
        res.set_content(stats_json(*stats), "application/json");
    });
}

} // namespace relay::api
