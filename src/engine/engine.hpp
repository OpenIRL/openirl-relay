// Runtime orchestration: owns the registry, listeners,
// license context, plugin host and HTTP servers; wires them and manages
// lifecycle.
//
// Threading note (v1): each listener runs an accept thread and each media
// connection a dedicated service thread (ingest read loop / egress drain
// loop). `server.worker_threads` is accepted and reserved for the epoll-based
// shared event loops — a later optimization; the
// blocking-loop model was chosen first for correctness.
#pragma once

#include "api/admin_controller.hpp"
#include "api/http_server.hpp"
#include "api/plugin_routes.hpp"
#include "api/stats_controller.hpp"
#include "config/config.hpp"
#include "core/adapter.hpp"
#include "core/endpoints.hpp"
#include "core/observer.hpp"
#include "core/stream_registry.hpp"
#include "ids/api_key_store.hpp"
#include "ids/id_registry.hpp"
#include "license/activation.hpp"
#include "license/license_context.hpp"
#include "plugin/host_api.hpp"
#include "plugin/plugin_host.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace relay::engine {

struct CredentialInput {
    std::string envelope; // empty → free base
    std::string source;   // "file" | "env" | ""
};

class Engine {
public:
    explicit Engine(config::Config config);
    ~Engine();

    void start(const CredentialInput& credential);
    void stop();

    // SIGHUP: rebuild LicenseContext from the current lease and
    // re-scan plugins. Live streams survive.
    void reload();

private:
    std::map<std::string, std::string> flatten_config() const;
    // Advertised endpoint (core/endpoints.hpp): built-in adapters from config,
    // plugin adapters via RelayHostApi::advertise_endpoint. Registering the
    // same protocol + direction again replaces the entry.
    core::EndpointsInfo endpoints() const;
    void register_endpoint(core::PublicEndpoint endpoint);

    config::Config config_;

    mutable std::mutex endpoints_mutex_;
    core::EndpointsInfo endpoints_;

    // Registers a plugin-provided management route in the plugin's
    // namespace, /api/v1/plugins/<plugin_id><pattern>. Returns false when the
    // management listener is unavailable or the route is rejected.
    bool register_plugin_route(const std::string& plugin_id, const std::string& method,
                               const std::string& pattern, core::ApiRouteHandler handler);

    std::shared_ptr<ids::Storage> storage_;
    std::shared_ptr<ids::IdRegistry> ids_;
    std::unique_ptr<ids::ApiKeyStore> api_keys_;
    core::ObserverHub observers_;
    std::unique_ptr<core::StreamRegistry> registry_;

    std::shared_ptr<license::LicenseContext> license_;
    std::unique_ptr<license::ActivationManager> activation_;

    std::unique_ptr<plugin::HostApiBridge> host_api_;
    std::unique_ptr<plugin::PluginHost> plugins_;

    // Everything a plugin registered, dropped again when it unloads.
    struct PluginResources {
        std::vector<std::shared_ptr<core::IngestAdapter>> ingest;
        std::vector<std::shared_ptr<core::EgressAdapter>> egress;
        std::vector<std::shared_ptr<core::StreamObserver>> observers;
        std::vector<std::shared_ptr<core::AdmissionFilter>> filters;
        std::shared_ptr<core::Authorizer> authorizer;
        std::vector<std::pair<std::string, std::string>> endpoints; // protocol, direction
    };
    void release_plugin(const std::string& plugin_id);
    void unregister_endpoint(const std::string& protocol, const std::string& direction);

    // Guards the adapter lists and plugin_resources_: plugins register from
    // the activation thread and from SIGHUP reloads.
    std::mutex adapters_mutex_;
    std::vector<std::shared_ptr<core::IngestAdapter>> ingest_adapters_;
    std::vector<std::shared_ptr<core::EgressAdapter>> egress_adapters_;
    std::map<std::string, PluginResources> plugin_resources_;

    // Serves /api/v1/plugins/ on the management listener. Declared before the
    // HTTP servers: their handlers reference it until they stop.
    api::PluginRouter plugin_routes_{[this](std::int64_t id) -> std::optional<std::string> {
        const auto mapping = ids_ ? ids_->get_by_id(id) : std::nullopt;
        if (!mapping) return std::nullopt;
        return mapping->ingest_key;
    }};
    std::unique_ptr<api::HttpServer> mgmt_http_;
    std::unique_ptr<api::HttpServer> public_http_;
    std::unique_ptr<api::AdminController> admin_;
    std::unique_ptr<api::StatsController> stats_;

    bool started_ = false;
    // Steps left before admission opens (see StreamRegistry::hold_admission).
    std::atomic<int> admission_steps_{0};
    void admission_step_done();
};

} // namespace relay::engine
