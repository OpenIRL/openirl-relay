// Advertised public endpoint of this relay: the hostname + one entry per
// adapter clients connect to. Built-in adapters are advertised by the engine,
// plugin adapters advertise themselves (RelayHostApi::advertise_endpoint);
// the hostname comes from RELAY_PUBLIC_HOST.
//
// Served through GET /api/v1/system so the management UI renders connection
// URLs without knowing any protocol.
#pragma once

#include <functional>
#include <string>
#include <vector>

namespace relay::core {

struct PublicEndpoint {
    std::string protocol;     // "srt", "srtla", "rist", "rtmp", ...
    std::string direction;    // "ingest" | "egress"
    int port = 0;             // bound listen port
    std::string url_template; // {host}, {port}, {key} filled in by the UI
    std::string description;  // "" = none
};

struct EndpointsInfo {
    std::string host; // "" when not configured
    std::vector<PublicEndpoint> protocols;
};

using EndpointsProvider = std::function<EndpointsInfo()>;

} // namespace relay::core
