#include "engine/engine.hpp"

#include "build_info.hpp"
#include "ids/sqlite_storage.hpp"
#include "plugin/settings_store.hpp"
#include "protocols/srt/srt_egress.hpp"
#include "protocols/srt/srt_ingest.hpp"
#include "protocols/srtla/srtla_ingest.hpp"
#include "util/log.hpp"
#include "util/time.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <exception>
#include <filesystem>

namespace relay::engine {

namespace {

// A plugin adapter that cannot start (port taken, bad config) disables only
// itself: log why and leave it unregistered instead of letting the exception
// escape plugin init and terminate the relay with every other protocol.
template <typename Adapter>
bool start_plugin_adapter(Adapter& adapter, const char* direction, const std::string& id) {
    try {
        adapter.start();
        return true;
    } catch (const std::exception& e) {
        log::for_component("engine")->error(
            "{} adapter '{}' disabled: {} (check the plugins.{}_{} section)", direction, id,
            e.what(), direction, id);
        return false;
    }
}

} // namespace

Engine::Engine(config::Config config) : config_(std::move(config)) {
    if (const char* host = std::getenv("RELAY_PUBLIC_HOST"); host && *host)
        endpoints_.host = host;
}

void Engine::register_endpoint(core::PublicEndpoint endpoint) {
    std::lock_guard lock(endpoints_mutex_);
    for (auto& e : endpoints_.protocols) {
        if (e.protocol == endpoint.protocol && e.direction == endpoint.direction) {
            e = std::move(endpoint);
            return;
        }
    }
    endpoints_.protocols.push_back(std::move(endpoint));
}

core::EndpointsInfo Engine::endpoints() const {
    std::lock_guard lock(endpoints_mutex_);
    return endpoints_;
}

Engine::~Engine() { stop(); }

std::map<std::string, std::string> Engine::flatten_config() const {
    // Read-only view for plugins (RelayHostApi::config_get). Everything under
    // [plugins.<name>] is forwarded verbatim on top of the curated server keys
    // — without it a plugin's own settings never reach it and it silently runs
    // on compiled-in defaults. The view is shared by all loaded plugins.
    std::map<std::string, std::string> kv{
        {"server.worker_threads", std::to_string(config_.server.worker_threads)},
        {"server.ring_capacity_ms", std::to_string(config_.server.ring_capacity_ms)},
        {"server.publisher_exit_delay_s", std::to_string(config_.server.publisher_exit_delay_s)},
        {"server.idle_timeout_s", std::to_string(config_.server.idle_timeout_s)},
        {"server.srt.ingest_port", std::to_string(config_.srt.ingest_port)},
        {"server.srt.egress_port", std::to_string(config_.srt.egress_port)},
        {"server.srt.backlog", std::to_string(config_.srt.backlog)},
        {"server.srt.latency_min_ms", std::to_string(config_.srt.latency_min_ms)},
        {"server.srt.latency_max_ms", std::to_string(config_.srt.latency_max_ms)},
        {"server.srt.ingest_idle_timeout_s", std::to_string(config_.srt.ingest_idle_timeout_s)},
        {"server.srt.max_players", std::to_string(config_.srt.max_players)},
        {"server.srt.max_players_per_stream", std::to_string(config_.srt.max_players_per_stream)},
        {"server.srt.max_players_per_key", std::to_string(config_.srt.max_players_per_key)},
        {"server.srtla.ingest_port", std::to_string(config_.srtla.ingest_port)},
        {"server.srtla.enabled", config_.srtla.enabled ? "true" : "false"},
        {"plugins.dir", config_.plugins.dir},
        {"log.level", config_.log.level},
    };
    // Plugin sections last, but they cannot shadow a server key: the keys above
    // are all "server.*"/"log.*"/"plugins.dir", the settings all
    // "plugins.<name>.<key>".
    kv.insert(config_.plugins.settings.begin(), config_.plugins.settings.end());
    return kv;
}

void Engine::start(const CredentialInput& credential) {
    auto logger = log::for_component("engine");

    // --- persistence ----------------------------------------------------------
    std::error_code ec;
    const auto db_dir = std::filesystem::path(config_.database.path).parent_path();
    if (!db_dir.empty()) std::filesystem::create_directories(db_dir, ec);
    storage_ = std::make_shared<ids::SqliteStorage>(config_.database.path);
    ids_ = std::make_shared<ids::IdRegistry>(storage_);
    api_keys_ = std::make_unique<ids::ApiKeyStore>(storage_);
    if (const auto bootstrap = api_keys_->ensure_bootstrap_key()) {
        // Printed once, as today's servers do; the hash is stored.
        logger->warn("bootstrap management API key (shown once): {}", *bootstrap);
    }

    // --- streaming core -------------------------------------------------------
    core::StreamRegistry::Options reg_opts;
    reg_opts.ring_capacity_ms = config_.server.ring_capacity_ms;
    reg_opts.publisher_exit_delay_s = config_.server.publisher_exit_delay_s;
    reg_opts.idle_timeout_s = config_.server.idle_timeout_s;
    registry_ = std::make_unique<core::StreamRegistry>(reg_opts, ids_);
    registry_->set_observers(&observers_);

    // --- license + plugins ------------------------------------------------------
    license_ = std::make_shared<license::LicenseContext>();

    plugin::HostApiBridge::Callbacks callbacks;
    callbacks.on_register_ingest = [this](const std::string& id,
                                          std::shared_ptr<core::IngestAdapter> adapter) {
        log::for_component("engine")->debug("plugin registered ingest adapter '{}'", id);
        if (!start_plugin_adapter(*adapter, "ingest", id)) return;
        std::lock_guard lock(adapters_mutex_);
        plugin_resources_[plugin::initializing_plugin()].ingest.push_back(adapter);
        ingest_adapters_.push_back(std::move(adapter));
    };
    callbacks.on_register_egress = [this](const std::string& id,
                                          std::shared_ptr<core::EgressAdapter> adapter) {
        log::for_component("engine")->debug("plugin registered egress adapter '{}'", id);
        if (!start_plugin_adapter(*adapter, "egress", id)) return;
        std::lock_guard lock(adapters_mutex_);
        plugin_resources_[plugin::initializing_plugin()].egress.push_back(adapter);
        egress_adapters_.push_back(std::move(adapter));
    };
    callbacks.on_register_authorizer = [this](std::shared_ptr<core::Authorizer> authorizer) {
        log::for_component("engine")->debug(
            "plugin registered a remote authorizer backend; local stream-id CRUD is read-only");
        {
            std::lock_guard lock(adapters_mutex_);
            plugin_resources_[plugin::initializing_plugin()].authorizer = authorizer;
        }
        registry_->set_authorizer(std::move(authorizer));
    };
    callbacks.on_register_observer = [this](std::shared_ptr<core::StreamObserver> observer) {
        log::for_component("engine")->debug("plugin registered a stream observer");
        {
            std::lock_guard lock(adapters_mutex_);
            plugin_resources_[plugin::initializing_plugin()].observers.push_back(observer);
        }
        observers_.add(std::move(observer));
    };
    callbacks.on_register_api_route = [this](const std::string& plugin_id,
                                             const std::string& method,
                                             const std::string& pattern,
                                             core::ApiRouteHandler handler) {
        return register_plugin_route(plugin_id, method, pattern, std::move(handler));
    };
    callbacks.on_register_admission_filter =
        [this](std::shared_ptr<core::AdmissionFilter> filter) {
            log::for_component("engine")->debug("plugin registered an admission filter");
            {
                std::lock_guard lock(adapters_mutex_);
                plugin_resources_[plugin::initializing_plugin()].filters.push_back(filter);
            }
            registry_->add_admission_filter(std::move(filter));
        };
    callbacks.on_advertise_endpoint = [this](core::PublicEndpoint endpoint) {
        log::for_component("engine")->debug("plugin advertised {} endpoint '{}' on port {}",
                                            endpoint.direction, endpoint.protocol,
                                            endpoint.port);
        {
            std::lock_guard lock(adapters_mutex_);
            plugin_resources_[plugin::initializing_plugin()].endpoints.emplace_back(
                endpoint.protocol, endpoint.direction);
        }
        register_endpoint(std::move(endpoint));
    };
    // Each plugin's settings document; the id is the one the bridge bound the
    // handle to. A change is a management-plane mutation, so it reaches the
    // audit trail like a stream or key change.
    callbacks.on_settings_load = [this](const std::string& plugin_id) {
        return storage_->load_plugin_settings(plugin_id);
    };
    callbacks.on_settings_store = [this](const std::string& plugin_id,
                                         const std::optional<std::string>& document) {
        return plugin::store_settings(*storage_, observers_, plugin_id, document,
                                      util::iso8601_now());
    };
    // A plugin's own events, named after it; observers match stats by key.
    callbacks.on_emit_event = [this](const std::string& plugin_id, const std::string& type,
                                     std::int64_t stream_id, const std::string& data_json) {
        plugin::emit_plugin_event(
            observers_,
            [this](std::int64_t id) {
                const auto mapping = ids_->get_by_id(id);
                return mapping ? mapping->ingest_key : std::string();
            },
            plugin_id, type, stream_id, data_json);
    };
    host_api_ = std::make_unique<plugin::HostApiBridge>(*registry_, flatten_config(),
                                                        std::move(callbacks));

    // The plugin host trusts the same build_info keys as the verifier; an
    // all-zero placeholder key (dev build) is never trusted.
    auto verifier = license::Verifier::from_build_info();
    std::vector<license::TrustedKey> trusted;
    for (const auto& k : build_info::kVendorKeys) {
        bool all_zero = true;
        for (auto b : k.key)
            if (b != 0) all_zero = false;
        if (!all_zero) trusted.push_back({std::string(k.kid), k.key});
    }
    plugins_ = std::make_unique<plugin::PluginHost>(std::move(trusted), license_,
                                                    host_api_->api());
    plugins_->set_unload_hook([this](const std::string& id) { release_plugin(id); });

    activation_ = std::make_unique<license::ActivationManager>(
        std::move(verifier), license_, license::make_http_transport(), [this] {
            plugins_->reconcile(config_.plugins.dir, config_.plugins.allow);
        });

    // --- base adapters ----------------------------------------------------------
    {
        protocols::srt::SrtIngestAdapter::Options in_opts;
        in_opts.port = config_.srt.ingest_port;
        in_opts.backlog = config_.srt.backlog;
        in_opts.latency_min_ms = config_.srt.latency_min_ms;
        in_opts.latency_max_ms = config_.srt.latency_max_ms;
        in_opts.idle_timeout_s = config_.srt.ingest_idle_timeout_s;
        ingest_adapters_.push_back(std::make_shared<protocols::srt::SrtIngestAdapter>(
            in_opts, *registry_, "srt"));
    }
    if (config_.srtla.enabled) {
        protocols::srtla::SrtlaIngestAdapter::Options la_opts;
        la_opts.port = config_.srtla.ingest_port;
        la_opts.backlog = config_.srt.backlog;
        la_opts.latency_min_ms = config_.srt.latency_min_ms;
        la_opts.latency_max_ms = config_.srt.latency_max_ms;
        la_opts.idle_timeout_s = config_.srt.ingest_idle_timeout_s;
        ingest_adapters_.push_back(
            std::make_shared<protocols::srtla::SrtlaIngestAdapter>(la_opts, *registry_));
    }
    {
        protocols::srt::SrtEgressAdapter::Options out_opts;
        out_opts.port = config_.srt.egress_port;
        out_opts.backlog = config_.srt.backlog;
        out_opts.latency_max_ms = config_.srt.latency_max_ms;
        out_opts.max_players = config_.srt.max_players;
        out_opts.max_players_per_stream = config_.srt.max_players_per_stream;
        out_opts.max_players_per_key = config_.srt.max_players_per_key;
        egress_adapters_.push_back(
            std::make_shared<protocols::srt::SrtEgressAdapter>(out_opts, *registry_));
    }
    // With a credential, plugins may bring admission filters (access rules).
    // Until the first activation attempt and the plugin scan are done, refuse
    // every connection rather than admit it on its key alone.
    if (!credential.envelope.empty()) {
        admission_steps_ = 2;
        registry_->hold_admission(true);
    }
    for (auto& a : ingest_adapters_) a->start();
    for (auto& a : egress_adapters_) a->start();

    register_endpoint({"srt", "ingest", config_.srt.ingest_port,
                       "srt://{host}:{port}?streamid={key}",
                       "Publish the stream via SRT (single uplink)"});
    register_endpoint({"srt", "egress", config_.srt.egress_port,
                       "srt://{host}:{port}?streamid={key}", "Play via SRT"});
    if (config_.srtla.enabled && protocols::srtla::SrtlaIngestAdapter::supported())
        register_endpoint({"srtla", "ingest", config_.srtla.ingest_port,
                           "srtla://{host}:{port}?streamid={key}",
                           "Publish via SRTLA — bonded uplinks (e.g. multiple modems)"});

    // --- HTTP: two listeners, two exposure policies -------------------
    const auto started_at = std::chrono::steady_clock::now();

    api::HttpServer::Options mgmt_opts;
    mgmt_opts.bind = config_.api.bind;
    mgmt_opts.port = config_.api.port;
    mgmt_opts.rate_limit_per_min = config_.api.rate_limit;
    mgmt_opts.auth = api_keys_.get();
    mgmt_opts.name = "management";
    mgmt_http_ = std::make_unique<api::HttpServer>(mgmt_opts);
    admin_ = std::make_unique<api::AdminController>(
        *registry_, *ids_, *api_keys_, license_, plugins_.get(),
        [this] { return endpoints(); }, started_at, &observers_);
    admin_->mount(mgmt_http_->routes());
    // The plugin namespace is part of the fixed route table; plugins fill it
    // once they load (after the listener is up) and on reload.
    plugin_routes_.mount(mgmt_http_->routes());

    api::HttpServer::Options pub_opts;
    pub_opts.bind = config_.public_.bind;
    pub_opts.port = config_.public_.port;
    pub_opts.rate_limit_per_min = config_.public_.rate_limit;
    pub_opts.auth = nullptr; // open, read-only surface
    pub_opts.name = "public";
    public_http_ = std::make_unique<api::HttpServer>(pub_opts);
    stats_ = std::make_unique<api::StatsController>(*registry_);
    stats_->mount(public_http_->routes());

    mgmt_http_->start();
    public_http_->start();

    // --- license activation + plugin load ---------------------------------------
    // The free base (no credential) never contacts any server;
    // scan_and_load still runs so a lease-less start logs gated plugins once.
    activation_->set_first_attempt_hook([this] { admission_step_done(); });
    activation_->start(credential.envelope, credential.source);
    plugins_->scan_and_load(config_.plugins.dir, config_.plugins.allow);
    admission_step_done();

    started_ = true;
    logger->info("{} {} up — SRT ingest udp/{}, SRT egress udp/{}, SRTLA {}",
                 build_info::kProductName, build_info::kVersion, config_.srt.ingest_port,
                 config_.srt.egress_port,
                 config_.srtla.enabled ? "udp/" + std::to_string(config_.srtla.ingest_port)
                                       : "disabled");
}

void Engine::stop() {
    if (!started_) return;
    started_ = false;

    if (activation_) activation_->stop();
    if (plugins_) plugins_->unload_all();
    std::vector<std::shared_ptr<core::IngestAdapter>> ingest;
    std::vector<std::shared_ptr<core::EgressAdapter>> egress;
    {
        std::lock_guard lock(adapters_mutex_);
        ingest.swap(ingest_adapters_);
        egress.swap(egress_adapters_);
    }
    for (auto& a : ingest) a->stop();
    for (auto& a : egress) a->stop();
    if (mgmt_http_) mgmt_http_->stop();
    if (public_http_) public_http_->stop();
    if (registry_) registry_->shutdown_all();
    log::for_component("engine")->info("shut down");
}

void Engine::admission_step_done() {
    // Only counts while a hold is pending; without a credential there is none.
    int left = admission_steps_.load();
    while (left > 0 && !admission_steps_.compare_exchange_weak(left, left - 1)) {
    }
    if (left == 1) {
        registry_->hold_admission(false);
        log::for_component("engine")->info("plugins loaded — accepting connections");
    }
}

void Engine::unregister_endpoint(const std::string& protocol, const std::string& direction) {
    std::lock_guard lock(endpoints_mutex_);
    std::erase_if(endpoints_.protocols, [&](const core::PublicEndpoint& e) {
        return e.protocol == protocol && e.direction == direction;
    });
}

void Engine::release_plugin(const std::string& plugin_id) {
    PluginResources r;
    {
        std::lock_guard lock(adapters_mutex_);
        auto it = plugin_resources_.find(plugin_id);
        if (it != plugin_resources_.end()) {
            r = std::move(it->second);
            plugin_resources_.erase(it);
        }
        std::erase_if(ingest_adapters_, [&](const auto& a) {
            return std::find(r.ingest.begin(), r.ingest.end(), a) != r.ingest.end();
        });
        std::erase_if(egress_adapters_, [&](const auto& a) {
            return std::find(r.egress.begin(), r.egress.end(), a) != r.egress.end();
        });
    }
    for (auto& a : r.ingest) a->stop();
    for (auto& a : r.egress) a->stop();
    for (auto& o : r.observers) observers_.remove(o);
    if (!r.filters.empty())
        log::for_component("engine")->warn(
            "plugin {} unloaded: its admission rules are no longer enforced", plugin_id);
    for (auto& f : r.filters) registry_->remove_admission_filter(f);
    if (r.authorizer && registry_->authorizer() == r.authorizer) registry_->set_authorizer(ids_);
    for (const auto& [protocol, direction] : r.endpoints) unregister_endpoint(protocol, direction);
    plugin_routes_.remove_plugin(plugin_id);
    if (host_api_) host_api_->revoke_plugin(plugin_id);
}

bool Engine::register_plugin_route(const std::string& plugin_id, const std::string& method,
                                   const std::string& pattern,
                                   core::ApiRouteHandler handler) {
    auto logger = log::for_component("engine");
    if (!mgmt_http_) return false; // routes live on the management listener

    std::string error;
    if (!plugin_routes_.add(plugin_id, method, pattern, std::move(handler), &error)) {
        logger->error("plugin {}: management route {} {} rejected: {}", plugin_id, method,
                      pattern, error);
        return false;
    }
    logger->debug("plugin registered management route {} {}", method,
                  api::plugin_route_path(plugin_id, pattern));
    return true;
}

void Engine::reload() {
    if (!started_) return;
    log::for_component("engine")->info("reload: re-scanning plugins");
    plugins_->reconcile(config_.plugins.dir, config_.plugins.allow);
}

} // namespace relay::engine
