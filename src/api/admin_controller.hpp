// Management listener routes /api/v1/*: streams CRUD, API keys,
// system, license. Consumed server-to-server by the management UI's backend.
#pragma once

#include "core/endpoints.hpp"
#include "core/observer.hpp"
#include "core/stream_registry.hpp"
#include "ids/api_key_store.hpp"
#include "ids/id_registry.hpp"
#include "license/license_context.hpp"
#include "plugin/plugin_host.hpp"

#include <httplib.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string>

namespace relay::api {

class AdminController {
public:
    AdminController(core::StreamRegistry& registry, ids::IdRegistry& ids,
                    ids::ApiKeyStore& keys, std::shared_ptr<license::LicenseContext> license,
                    plugin::PluginHost* plugins, core::EndpointsProvider endpoints,
                    std::chrono::steady_clock::time_point started,
                    core::ObserverHub* observers = nullptr);

    void mount(httplib::Server& server);

private:
    // With a remote authorizer active, local stream-id CRUD is read-only.
    // Returns true (and writes the 409 response) when writes
    // are disabled.
    bool writes_disabled(httplib::Response& res) const;
    std::optional<ids::Mapping> find_stream(const std::string& id) const;

    core::StreamRegistry& registry_;
    ids::IdRegistry& ids_;
    ids::ApiKeyStore& keys_;
    std::shared_ptr<license::LicenseContext> license_;
    plugin::PluginHost* plugins_; // may be null in tests
    core::EndpointsProvider endpoints_;
    const std::chrono::steady_clock::time_point started_;
    core::ObserverHub* observers_; // audit fan-out; may be null

    // Emit an audit action to observers (feature-audit-log). No-op without a hub.
    void audit(const std::string& action, const std::string& detail) const;
};

} // namespace relay::api
