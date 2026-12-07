// C shims backing RelayHostApi. One bridge per process: the C
// ABI carries no context pointer on host functions, so the bridge installs
// itself as the process-wide instance.
#pragma once

#include "core/adapter.hpp"
#include "core/endpoints.hpp"
#include "core/observer.hpp"
#include "core/stream_registry.hpp"
#include "plugin/relay_plugin_abi.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>

namespace relay::plugin {

class HostApiBridge {
public:
    // `on_register_ingest`/`on_register_egress` hand plugin-registered
    // adapters to the engine (which owns start/stop). `on_register_authorizer`
    // swaps the registry's backend.
    struct Callbacks {
        std::function<void(const std::string& protocol_id,
                           std::shared_ptr<core::IngestAdapter>)> on_register_ingest;
        std::function<void(const std::string& protocol_id,
                           std::shared_ptr<core::EgressAdapter>)> on_register_egress;
        std::function<void(std::shared_ptr<core::Authorizer>)> on_register_authorizer;
        // Feature-plugin hooks. May be unset in tests.
        std::function<void(std::shared_ptr<core::StreamObserver>)> on_register_observer;
        // Mount a management-API route in the namespace of `plugin_id`
        // (api/plugin_routes.hpp); returns false when it is rejected or
        // routing is unavailable.
        std::function<bool(const std::string& plugin_id, const std::string& method,
                           const std::string& pattern, core::ApiRouteHandler)>
            on_register_api_route;
        std::function<void(std::shared_ptr<core::AdmissionFilter>)>
            on_register_admission_filter;
        // Validated before the call (RelayHostApi::advertise_endpoint).
        std::function<void(core::PublicEndpoint)> on_advertise_endpoint;
        // Persistence of the plugins' settings documents (settings_open/
        // load/store). The bridge only ever passes the id the handle is bound
        // to — never one a plugin supplied. Unset: settings_open returns NULL.
        std::function<std::optional<std::string>(const std::string& plugin_id)>
            on_settings_load;
        // nullopt deletes; validated as a JSON object before the call.
        std::function<bool(const std::string& plugin_id,
                           const std::optional<std::string>& document)>
            on_settings_store;
        // A plugin's own event (events_open/emit_event), validated before the
        // call; the id is the one the handle is bound to. Unset: events_open
        // returns NULL.
        std::function<void(const std::string& plugin_id, const std::string& type,
                           std::int64_t stream_id, const std::string& data_json)>
            on_emit_event;
    };

    HostApiBridge(core::StreamRegistry& registry,
                  std::map<std::string, std::string> flat_config, Callbacks callbacks);
    ~HostApiBridge();

    HostApiBridge(const HostApiBridge&) = delete;
    HostApiBridge& operator=(const HostApiBridge&) = delete;

    const RelayHostApi* api() const { return &api_; }

    // Invalidates the settings and event handles of an unloaded plugin; a
    // reload opens new ones. Handle values are never reused.
    void revoke_plugin(const std::string& plugin_id);

    // Largest settings document a plugin may store.
    static constexpr std::size_t kMaxSettingsBytes = std::size_t{1024} * 1024;
    // Largest data a plugin event may carry.
    static constexpr std::size_t kMaxEventDataBytes = std::size_t{8} * 1024;

private:
    static HostApiBridge* instance_;

    // Per-plugin handles: random, never-reused tokens. The token is the only
    // thing a plugin holds; the plugin id it maps to is set by the host from
    // the init() scope and cannot be chosen by the plugin.
    class PluginHandles {
    public:
        explicit PluginHandles(const char* what) : what_(what) {}
        // The plugin's live token, issued on first use.
        std::uintptr_t issue(const std::string& plugin_id);
        // The plugin a token belongs to; nullopt (logged) when unknown or revoked.
        std::optional<std::string> owner(const void* handle);
        void revoke(const std::string& plugin_id);

    private:
        const char* what_;
        std::mutex mutex_;
        std::map<std::uintptr_t, std::string> by_token_;  // live token -> plugin id
        std::map<std::string, std::uintptr_t> by_plugin_; // plugin id -> live token
        std::set<std::uintptr_t> issued_;                 // every token ever issued
    };
    PluginHandles settings_handles_{"settings"};
    PluginHandles event_sources_{"events"};

    core::StreamRegistry& registry_;
    const std::map<std::string, std::string> config_;
    Callbacks callbacks_;
    RelayHostApi api_{};

    friend struct HostApiTrampolines;
};

// Attributes host calls made during a plugin's init() to that plugin. The C
// ABI carries no context pointer, yet a route is mounted under the id of the
// plugin that registers it — so the PluginHost opens one of these around
// manifest->init(), and the bridge reads it on the same thread.
class PluginInitScope {
public:
    // `library` keeps the plugin's code mapped; every wrapper created during
    // the scope holds a reference to it.
    explicit PluginInitScope(std::string plugin_id, std::shared_ptr<void> library = {});
    ~PluginInitScope();

    PluginInitScope(const PluginInitScope&) = delete;
    PluginInitScope& operator=(const PluginInitScope&) = delete;

private:
    std::string previous_;
    std::shared_ptr<void> previous_library_;
};

// Id of the plugin whose init() runs on this thread; empty outside of one.
const std::string& initializing_plugin();

// Wrap a plugin's C vtable as engine-side adapters (used by the bridge; in
// the header so tests can exercise them).
std::shared_ptr<core::IngestAdapter> wrap_ingest_vtable(const std::string& protocol_id,
                                                        const RelayIngestVtable& vt);
std::shared_ptr<core::EgressAdapter> wrap_egress_vtable(const std::string& protocol_id,
                                                        const RelayEgressVtable& vt);
std::shared_ptr<core::Authorizer> wrap_authorizer_vtable(const RelayAuthorizerVtable& vt);
std::shared_ptr<core::StreamObserver> wrap_observer_vtable(const RelayObserverVtable& vt);
std::shared_ptr<core::AdmissionFilter> wrap_admission_vtable(const RelayAdmissionVtable& vt);

} // namespace relay::plugin
