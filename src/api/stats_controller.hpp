// Public listener routes: /stats/{player_key} compatibility
// surface. Read-only, no token; input treated as hostile.
#pragma once

#include "core/stats.hpp"
#include "core/stream_registry.hpp"
#include "ids/id_registry.hpp"

#include <httplib.h>

#include <string>

namespace relay::api {

class StatsController {
public:
    explicit StatsController(core::StreamRegistry& registry);

    void mount(httplib::Server& server);

    // Exposed for the golden tests: serialize per the public /stats contract.
    static std::string stats_json(const core::PublisherStats& s);
    static std::string offline_json();
    static std::string error_json(const std::string& message);

private:
    core::StreamRegistry& registry_;
};

} // namespace relay::api
