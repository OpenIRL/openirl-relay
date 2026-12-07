#include "plugin/host_api.hpp"

#include "util/log.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <random>
#include <stdexcept>
#include <vector>

namespace relay::plugin {

HostApiBridge* HostApiBridge::instance_ = nullptr;

namespace {

// The plugin whose init() runs on this thread; empty outside of one.
thread_local std::string t_initializing_plugin;
// The library of that plugin; captured by every wrapper created meanwhile.
thread_local std::shared_ptr<void> t_initializing_library;

// Opaque C handles.
struct StreamWrapper {
    std::shared_ptr<core::Stream> stream;
    bool producer = false;  // release detaches the producer
    std::string egress_key; // consumers only; carried to open_consumer()
};

struct ConsumerWrapper {
    std::unique_ptr<core::Consumer> consumer;
    std::vector<std::uint8_t> pending; // remainder of a unit larger than the buffer
    std::size_t pending_off = 0;
};

int deny_code(core::DenyReason r) {
    switch (r) {
        case core::DenyReason::kNotFound: return RELAY_DENY_NOT_FOUND;
        case core::DenyReason::kNotAuthorized: return RELAY_DENY_NOT_AUTHORIZED;
        case core::DenyReason::kNotLive: return RELAY_DENY_NOT_LIVE;
        case core::DenyReason::kAlreadyActive: return RELAY_DENY_ALREADY_ACTIVE;
    }
    return RELAY_DENY_NOT_FOUND;
}

// Adapter wrappers around plugin vtables. The plugin owns the listener
// machinery; the engine owns lifecycle.
class VtIngestAdapter : public core::IngestAdapter {
public:
    // Destroyed last: keeps the plugin's code mapped until destroy() returns.
    const std::shared_ptr<void> library_ = t_initializing_library;

    VtIngestAdapter(std::string id, RelayIngestVtable vt) : id_(std::move(id)), vt_(vt) {}
    ~VtIngestAdapter() override {
        if (self_ && vt_.destroy) vt_.destroy(self_);
    }
    std::string protocol_id() const override { return id_; }
    void start() override {
        self_ = vt_.create ? vt_.create() : nullptr;
        if (!self_ || (vt_.start && vt_.start(self_) != 0))
            throw std::runtime_error("plugin ingest adapter '" + id_ + "' failed to start");
    }
    void stop() override {
        if (self_ && vt_.stop) vt_.stop(self_);
    }

private:
    std::string id_;
    RelayIngestVtable vt_;
    void* self_ = nullptr;
};

class VtEgressAdapter : public core::EgressAdapter {
public:
    // Destroyed last: keeps the plugin's code mapped until destroy() returns.
    const std::shared_ptr<void> library_ = t_initializing_library;

    VtEgressAdapter(std::string id, RelayEgressVtable vt) : id_(std::move(id)), vt_(vt) {}
    ~VtEgressAdapter() override {
        if (self_ && vt_.destroy) vt_.destroy(self_);
    }
    std::string protocol_id() const override { return id_; }
    void start() override {
        self_ = vt_.create ? vt_.create() : nullptr;
        if (!self_ || (vt_.start && vt_.start(self_) != 0))
            throw std::runtime_error("plugin egress adapter '" + id_ + "' failed to start");
    }
    void stop() override {
        if (self_ && vt_.stop) vt_.stop(self_);
    }

private:
    std::string id_;
    RelayEgressVtable vt_;
    void* self_ = nullptr;
};

class VtAuthorizer : public core::Authorizer {
public:
    // Destroyed last: keeps the plugin's code mapped until destroy() returns.
    const std::shared_ptr<void> library_ = t_initializing_library;

    explicit VtAuthorizer(RelayAuthorizerVtable vt) : vt_(vt) {
        self_ = vt_.create ? vt_.create() : nullptr;
    }
    ~VtAuthorizer() override {
        if (self_ && vt_.destroy) vt_.destroy(self_);
    }

    core::IngestAuth authorize_ingest(const std::string& key) override {
        char buf[513] = {0};
        const int rc = vt_.authorize_ingest
                           ? vt_.authorize_ingest(self_, key.c_str(), buf, sizeof(buf))
                           : RELAY_DENY_NOT_FOUND;
        if (rc != 0) return {false, from_code(rc), {}};
        buf[sizeof(buf) - 1] = '\0';
        return {true, core::DenyReason::kNotFound, buf};
    }
    core::EgressAuth authorize_egress(const std::string& key) override {
        char buf[513] = {0};
        const int rc = vt_.authorize_egress
                           ? vt_.authorize_egress(self_, key.c_str(), buf, sizeof(buf))
                           : RELAY_DENY_NOT_FOUND;
        if (rc != 0) return {false, from_code(rc), {}};
        buf[sizeof(buf) - 1] = '\0';
        return {true, core::DenyReason::kNotFound, buf};
    }
    void on_stream_started(const std::string& ingest_key) override {
        if (vt_.on_stream_started) vt_.on_stream_started(self_, ingest_key.c_str());
    }
    void on_stream_stopped(const std::string& ingest_key) override {
        if (vt_.on_stream_stopped) vt_.on_stream_stopped(self_, ingest_key.c_str());
    }
    bool owns_mappings_externally() const override { return true; }

private:
    static core::DenyReason from_code(int rc) {
        switch (rc) {
            case RELAY_DENY_NOT_AUTHORIZED: return core::DenyReason::kNotAuthorized;
            case RELAY_DENY_NOT_LIVE: return core::DenyReason::kNotLive;
            case RELAY_DENY_ALREADY_ACTIVE: return core::DenyReason::kAlreadyActive;
            default: return core::DenyReason::kNotFound;
        }
    }

    RelayAuthorizerVtable vt_;
    void* self_ = nullptr;
};

} // namespace

std::shared_ptr<core::IngestAdapter> wrap_ingest_vtable(const std::string& protocol_id,
                                                        const RelayIngestVtable& vt) {
    return std::make_shared<VtIngestAdapter>(protocol_id, vt);
}
std::shared_ptr<core::EgressAdapter> wrap_egress_vtable(const std::string& protocol_id,
                                                        const RelayEgressVtable& vt) {
    return std::make_shared<VtEgressAdapter>(protocol_id, vt);
}
std::shared_ptr<core::Authorizer> wrap_authorizer_vtable(const RelayAuthorizerVtable& vt) {
    return std::make_shared<VtAuthorizer>(vt);
}

namespace {

// Observer wrapper around a plugin vtable: events and stats samples, as C
// structs valid for the call. Owns the plugin's self pointer for its
// lifetime; every callback is optional.
class VtObserver : public core::StreamObserver {
public:
    // Destroyed last: keeps the plugin's code mapped until destroy() returns.
    const std::shared_ptr<void> library_ = t_initializing_library;

    explicit VtObserver(RelayObserverVtable vt) : vt_(vt) {
        self_ = vt_.create ? vt_.create() : nullptr;
    }
    ~VtObserver() override {
        if (self_ && vt_.destroy) vt_.destroy(self_);
    }

    void on_event(const core::Event& e) override {
        if (!vt_.on_event) return;
        const RelayEvent c{e.type.c_str(), e.actor.c_str(), e.stream_id, e.ingest_key.c_str(),
                           e.data_json.c_str()};
        vt_.on_event(self_, &c);
    }
    void on_stats_sample(const core::StatsSample& s) override {
        if (!vt_.on_stats_sample) return;
        RelayStatsSample c{};
        c.ingest_key = s.ingest_key.c_str();
        c.stream_id = s.stream_id;
        c.bitrate_kbps = s.bitrate_kbps;
        c.throughput_kbps = s.throughput_kbps;
        c.rtt_ms = s.rtt_ms;
        c.dropped_pkts = s.dropped_pkts;
        c.uptime_s = s.uptime_s;
        c.consumer_count = s.consumer_count;
        c.peers_json = s.peers_json ? s.peers_json->c_str() : nullptr;
        vt_.on_stats_sample(self_, &c);
    }

private:
    RelayObserverVtable vt_;
    void* self_ = nullptr;
};

// Route wrapper: turns a plugin RelayApiRouteVtable into a core::ApiRouteHandler.
// The vtable self is shared so the handler std::function can outlive this call.
core::ApiRouteHandler wrap_api_route(const RelayApiRouteVtable& vt) {
    struct Impl {
        std::shared_ptr<void> library = t_initializing_library;
        RelayApiRouteVtable vt;
        void* self;
        ~Impl() {
            if (self && vt.destroy) vt.destroy(self);
        }
    };
    auto impl = std::make_shared<Impl>();
    impl->vt = vt;
    impl->self = vt.create ? vt.create() : nullptr;

    return [impl](const core::ApiRequest& req) -> core::ApiResponse {
        core::ApiResponse resp;
        if (!impl->vt.handle) {
            resp.status = 500;
            return resp;
        }
        RelayApiRequest c{};
        c.method = req.method.c_str();
        c.path = req.path.c_str();
        c.query = req.query.c_str();
        c.params_json = req.params_json.c_str();
        c.body = req.body.c_str();
        c.body_len = req.body.size();

        // Response is delivered through a one-shot writer; the host copies.
        struct Sink {
            core::ApiResponse* out;
            bool written = false;
        } sink{&resp, false};
        auto writer = [](void* token, int status, const char* content_type,
                         const char* body, size_t body_len) {
            auto* s = static_cast<Sink*>(token);
            s->out->status = status;
            if (content_type && *content_type) s->out->content_type = content_type;
            s->out->body.assign(body ? body : "", body ? body_len : 0);
            s->written = true;
        };
        impl->vt.handle(impl->self, &c, writer, &sink);
        if (!sink.written) resp.status = 500;
        return resp;
    };
}

} // namespace

PluginInitScope::PluginInitScope(std::string plugin_id, std::shared_ptr<void> library)
    : previous_(std::move(t_initializing_plugin)),
      previous_library_(std::move(t_initializing_library)) {
    t_initializing_plugin = std::move(plugin_id);
    t_initializing_library = std::move(library);
}

PluginInitScope::~PluginInitScope() {
    t_initializing_plugin = std::move(previous_);
    t_initializing_library = std::move(previous_library_);
}

const std::string& initializing_plugin() { return t_initializing_plugin; }

std::shared_ptr<core::StreamObserver> wrap_observer_vtable(const RelayObserverVtable& vt) {
    return std::make_shared<VtObserver>(vt);
}

namespace {

// Admission filter wrapper (feature-access-control). Owns the plugin self.
class VtAdmission : public core::AdmissionFilter {
public:
    // Destroyed last: keeps the plugin's code mapped until destroy() returns.
    const std::shared_ptr<void> library_ = t_initializing_library;

    explicit VtAdmission(RelayAdmissionVtable vt) : vt_(vt) {
        self_ = vt_.create ? vt_.create() : nullptr;
    }
    ~VtAdmission() override {
        if (self_ && vt_.destroy) vt_.destroy(self_);
    }
    bool admit(const std::string& direction, const std::string& key,
               const std::string& ingest_key, std::int64_t stream_id, std::int64_t player_key_id,
               const std::string& remote_addr) override {
        if (!vt_.admit) return true;
        return vt_.admit(self_, direction.c_str(), key.c_str(), ingest_key.c_str(), stream_id,
                         player_key_id, remote_addr.c_str()) == 0;
    }

private:
    RelayAdmissionVtable vt_;
    void* self_ = nullptr;
};

} // namespace

std::shared_ptr<core::AdmissionFilter> wrap_admission_vtable(const RelayAdmissionVtable& vt) {
    return std::make_shared<VtAdmission>(vt);
}

// ---- C trampolines ----------------------------------------------------------

struct HostApiTrampolines {
    static HostApiBridge& self() { return *HostApiBridge::instance_; }

    static void log_fn(int level, const char* component, const char* msg) {
        auto logger = log::for_component(component ? component : "plugin");
        switch (level) {
            case RELAY_LOG_ERROR: logger->error("{}", msg ? msg : ""); break;
            case RELAY_LOG_WARN: logger->warn("{}", msg ? msg : ""); break;
            case RELAY_LOG_DEBUG: logger->debug("{}", msg ? msg : ""); break;
            default: logger->info("{}", msg ? msg : ""); break;
        }
    }

    static const char* config_get(const char* key) {
        if (!key) return nullptr;
        thread_local std::string value;
        const auto& cfg = self().config_;
        auto it = cfg.find(key);
        if (it == cfg.end()) return nullptr;
        value = it->second;
        return value.c_str();
    }

    static int register_ingest(const char* protocol_id, const RelayIngestVtable* vt) {
        if (!protocol_id || !vt || !self().callbacks_.on_register_ingest) return -1;
        self().callbacks_.on_register_ingest(protocol_id, wrap_ingest_vtable(protocol_id, *vt));
        return 0;
    }

    static int register_egress(const char* protocol_id, const RelayEgressVtable* vt) {
        if (!protocol_id || !vt || !self().callbacks_.on_register_egress) return -1;
        self().callbacks_.on_register_egress(protocol_id, wrap_egress_vtable(protocol_id, *vt));
        return 0;
    }

    static int register_authorizer(const RelayAuthorizerVtable* vt) {
        if (!vt || !self().callbacks_.on_register_authorizer) return -1;
        self().callbacks_.on_register_authorizer(wrap_authorizer_vtable(*vt));
        return 0;
    }

    static int register_observer(const RelayObserverVtable* vt) {
        if (!vt || !self().callbacks_.on_register_observer) return -1;
        self().callbacks_.on_register_observer(wrap_observer_vtable(*vt));
        return 0;
    }

    static int register_api_route(const char* method, const char* pattern,
                                  const RelayApiRouteVtable* vt) {
        if (!method || !pattern || !vt || !self().callbacks_.on_register_api_route)
            return -1;
        // A route lives in the namespace of the plugin that registers it, and
        // only init() tells us which plugin that is.
        if (t_initializing_plugin.empty()) {
            log::for_component("plugin")->error(
                "register_api_route {} {}: only valid during plugin init()", method, pattern);
            return -1;
        }
        return self().callbacks_.on_register_api_route(t_initializing_plugin, method, pattern,
                                                       wrap_api_route(*vt))
                   ? 0
                   : -1;
    }

    static int register_admission_filter(const RelayAdmissionVtable* vt) {
        if (!vt || !self().callbacks_.on_register_admission_filter) return -1;
        self().callbacks_.on_register_admission_filter(wrap_admission_vtable(*vt));
        return 0;
    }

    static int kick_stream(const char* ingest_key) {
        if (!ingest_key) return -1;
        return self().registry_.kick_stream(ingest_key) ? 1 : 0;
    }

    static int kick_player_key(std::int64_t stream_id, std::int64_t player_key_id) {
        return self().registry_.kick_player_key(stream_id, player_key_id);
    }

    static RelayConsumer* stream_tap_open(std::int64_t stream_id) {
        auto stream = self().registry_.find_published(stream_id);
        if (!stream) return nullptr;
        auto* c = new ConsumerWrapper{stream->open_tap(), {}, 0};
        return reinterpret_cast<RelayConsumer*>(c);
    }

    static int advertise_endpoint(const RelayEndpoint* e) {
        if (!e || !self().callbacks_.on_advertise_endpoint) return -1;
        auto logger = log::for_component("plugin");
        const std::string protocol = e->protocol_id ? e->protocol_id : "";
        const std::string direction = e->direction ? e->direction : "";
        const std::string url_template = e->url_template ? e->url_template : "";
        if (protocol.empty() || (direction != "ingest" && direction != "egress")) {
            logger->error("advertise_endpoint: invalid protocol '{}' / direction '{}'",
                          protocol, direction);
            return -1;
        }
        if (e->port < 1 || e->port > 65535) {
            logger->error("advertise_endpoint {} {}: invalid port {}", direction, protocol,
                          e->port);
            return -1;
        }
        if (url_template.find("{key}") == std::string::npos) {
            logger->error("advertise_endpoint {} {}: url_template '{}' lacks {{key}}", direction,
                          protocol, url_template);
            return -1;
        }
        self().callbacks_.on_advertise_endpoint(
            {protocol, direction, e->port, url_template, e->description ? e->description : ""});
        return 0;
    }

    static int authorize_ingest(const char* key, const char* description, RelayStream** out) {
        return authorize_ingest_from(key, description, nullptr, out);
    }

    static int authorize_ingest_from(const char* key, const char* description,
                                     const char* remote_addr, RelayStream** out) {
        if (!key || !out) return RELAY_DENY_NOT_FOUND;
        auto result = self().registry_.acquire_ingest(key, description ? description : "plugin",
                                                      remote_addr ? remote_addr : "");
        if (!result.stream) return deny_code(result.reason);
        auto* w = new StreamWrapper{std::move(result.stream), true, ""};
        *out = reinterpret_cast<RelayStream*>(w);
        return 0;
    }

    static int stream_push(RelayStream* stream, const uint8_t* data, size_t len) {
        if (!stream || !data || len == 0) return -1;
        auto* w = reinterpret_cast<StreamWrapper*>(stream);
        if (!w->producer) return -1;
        // Kicked or mapping deleted; the plugin's read loop bails on the error.
        if (!w->stream->has_producer()) return -1;
        w->stream->push(std::make_shared<std::vector<std::uint8_t>>(data, data + len));
        return 0;
    }

    static void stream_release(RelayStream* stream) {
        if (!stream) return;
        auto* w = reinterpret_cast<StreamWrapper*>(stream);
        if (w->producer) self().registry_.release_ingest(w->stream);
        delete w;
    }

    static void stream_update_stats(RelayStream* stream, const RelayPublisherStats* in) {
        if (!stream || !in) return;
        auto* w = reinterpret_cast<StreamWrapper*>(stream);
        if (!w->producer) return; // consumers do not report publisher stats
        core::PublisherStats s;
        s.dropped_pkts = in->dropped_pkts;
        s.buffer_ms = in->buffer_ms;
        s.bitrate_kbps = in->bitrate_kbps;
        s.throughput_kbps = in->throughput_kbps;
        s.uptime_s = in->uptime_s;
        // Negative means "omit", so the JSON matches what the protocol can
        // actually report instead of claiming a 0.
        if (in->rtt_ms >= 0.0) s.rtt_ms = in->rtt_ms;
        if (in->latency_ms >= 0) s.latency_ms = in->latency_ms;
        if (in->quality >= 0.0) s.quality = in->quality;
        if (in->delivered >= 0.0) s.delivered = in->delivered;
        if (in->jitter_ms >= 0.0) s.jitter_ms = in->jitter_ms;
        if (in->peers) {
            s.peers.reserve(in->peer_count);
            for (std::size_t i = 0; i < in->peer_count; ++i) {
                const auto& p = in->peers[i];
                core::PeerStats out;
                out.connection_id = p.connection_id ? p.connection_id : "";
                if (p.bitrate_kbps >= 0)
                    out.bitrate_kbps = static_cast<std::uint32_t>(p.bitrate_kbps);
                if (p.throughput_kbps >= 0)
                    out.throughput_kbps = static_cast<std::uint32_t>(p.throughput_kbps);
                if (p.rtt_ms >= 0.0) out.rtt_ms = p.rtt_ms;
                if (p.jitter_ms >= 0.0) out.jitter_ms = p.jitter_ms;
                if (p.uptime_s >= 0) out.uptime_s = static_cast<std::uint64_t>(p.uptime_s);
                s.peers.push_back(std::move(out));
            }
        }
        w->stream->update_publisher_stats(s);
    }

    static int authorize_egress(const char* key, RelayStream** out) {
        return authorize_egress_from(key, nullptr, out);
    }

    static int authorize_egress_from(const char* key, const char* remote_addr,
                                     RelayStream** out) {
        if (!key || !out) return RELAY_DENY_NOT_FOUND;
        auto result = self().registry_.acquire_egress(key, remote_addr ? remote_addr : "");
        if (!result.stream) return deny_code(result.reason);
        auto* w = new StreamWrapper{std::move(result.stream), false, key};
        *out = reinterpret_cast<RelayStream*>(w);
        return 0;
    }

    static RelayConsumer* consumer_open(RelayStream* stream) {
        if (!stream) return nullptr;
        auto* w = reinterpret_cast<StreamWrapper*>(stream);
        auto* c = new ConsumerWrapper{w->stream->open_consumer(w->egress_key), {}, 0};
        return reinterpret_cast<RelayConsumer*>(c);
    }

    static int consumer_next(RelayConsumer* consumer, uint8_t* buf, size_t cap,
                             int timeout_ms) {
        if (!consumer || !buf || cap == 0) return -1;
        auto* c = reinterpret_cast<ConsumerWrapper*>(consumer);
        if (c->pending_off >= c->pending.size()) {
            auto unit = c->consumer->next(std::chrono::milliseconds(timeout_ms));
            if (!unit) return c->consumer->ended() ? -1 : 0;
            c->pending.assign(unit->payload->begin(), unit->payload->end());
            c->pending_off = 0;
        }
        const std::size_t n = std::min(cap, c->pending.size() - c->pending_off);
        std::memcpy(buf, c->pending.data() + c->pending_off, n);
        c->pending_off += n;
        return static_cast<int>(n);
    }

    static void consumer_close(RelayConsumer* consumer) {
        delete reinterpret_cast<ConsumerWrapper*>(consumer);
    }

    static uint64_t consumer_lag_events(RelayConsumer* consumer) {
        if (!consumer) return 0;
        return reinterpret_cast<ConsumerWrapper*>(consumer)->consumer->lag_events();
    }

    // ---- per-plugin settings ------------------------------------------------
    // The plugin id comes from the init() scope (the manifest the host itself
    // loaded and verified) and is bound to a random handle; later calls carry
    // only that handle. No call accepts an id, so one plugin cannot name
    // another's document.

    static RelaySettings* settings_open() {
        auto& b = self();
        if (t_initializing_plugin.empty()) {
            log::for_component("plugin")->error("settings_open: only valid during plugin init()");
            return nullptr;
        }
        if (!b.callbacks_.on_settings_load || !b.callbacks_.on_settings_store) return nullptr;
        return reinterpret_cast<RelaySettings*>(b.settings_handles_.issue(t_initializing_plugin));
    }

    static const char* settings_load(RelaySettings* handle) {
        auto& b = self();
        const auto owner = b.settings_handles_.owner(handle);
        if (!owner) return nullptr;
        auto doc = b.callbacks_.on_settings_load(*owner);
        if (!doc) return nullptr;
        thread_local std::string value;
        value = std::move(*doc);
        return value.c_str();
    }

    static int settings_store(RelaySettings* handle, const char* json) {
        auto& b = self();
        const auto owner = b.settings_handles_.owner(handle);
        if (!owner) return -1;
        auto logger = log::for_component("plugin");
        if (!json) return b.callbacks_.on_settings_store(*owner, std::nullopt) ? 0 : -1;
        const std::size_t len = std::strlen(json);
        if (len > HostApiBridge::kMaxSettingsBytes) {
            logger->error("settings_store {}: document of {} bytes exceeds {}", *owner, len,
                          HostApiBridge::kMaxSettingsBytes);
            return -1;
        }
        const auto parsed = nlohmann::json::parse(json, json + len, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            logger->error("settings_store {}: not a JSON object", *owner);
            return -1;
        }
        return b.callbacks_.on_settings_store(*owner, parsed.dump()) ? 0 : -1;
    }

    // ---- plugin events ------------------------------------------------------
    // Same binding as the settings: the handle names the plugin, the host
    // prefixes its namespace (plugin/settings_store.hpp emit_plugin_event).

    static RelayEventSource* events_open() {
        auto& b = self();
        if (t_initializing_plugin.empty()) {
            log::for_component("plugin")->error("events_open: only valid during plugin init()");
            return nullptr;
        }
        if (!b.callbacks_.on_emit_event) return nullptr;
        return reinterpret_cast<RelayEventSource*>(b.event_sources_.issue(t_initializing_plugin));
    }

    // 1..64 of [a-z0-9_] in dot-separated, non-empty parts.
    static bool valid_event_type(const char* type) {
        if (!type) return false;
        const std::string_view t(type);
        if (t.empty() || t.size() > 64 || t.front() == '.' || t.back() == '.') return false;
        char previous = 0;
        for (const char c : t) {
            const bool word = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
            if (!word && c != '.') return false;
            if (c == '.' && previous == '.') return false;
            previous = c;
        }
        return true;
    }

    static int emit_event(RelayEventSource* source, const char* type, int64_t stream_id,
                          const char* data_json) {
        auto& b = self();
        const auto owner = b.event_sources_.owner(source);
        if (!owner) return -1;
        auto logger = log::for_component("plugin");
        if (!valid_event_type(type)) {
            logger->error("emit_event {}: malformed type", *owner);
            return -1;
        }
        if (stream_id < 0) {
            logger->error("emit_event {}: negative stream id", *owner);
            return -1;
        }
        std::string data = "{}";
        if (data_json) {
            const std::size_t len = std::strlen(data_json);
            if (len > HostApiBridge::kMaxEventDataBytes) {
                logger->error("emit_event {}: data of {} bytes exceeds {}", *owner, len,
                              HostApiBridge::kMaxEventDataBytes);
                return -1;
            }
            const auto parsed = nlohmann::json::parse(data_json, data_json + len, nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object()) {
                logger->error("emit_event {}: data is not a JSON object", *owner);
                return -1;
            }
            data = parsed.dump();
        }
        b.callbacks_.on_emit_event(*owner, type, stream_id, data);
        return 0;
    }
};

HostApiBridge::HostApiBridge(core::StreamRegistry& registry,
                             std::map<std::string, std::string> flat_config,
                             Callbacks callbacks)
    : registry_(registry), config_(std::move(flat_config)), callbacks_(std::move(callbacks)) {
    instance_ = this;
    api_.abi_version = RELAY_ABI_VERSION;
    api_.log = &HostApiTrampolines::log_fn;
    api_.config_get = &HostApiTrampolines::config_get;
    api_.register_ingest = &HostApiTrampolines::register_ingest;
    api_.register_egress = &HostApiTrampolines::register_egress;
    api_.register_authorizer = &HostApiTrampolines::register_authorizer;
    api_.authorize_ingest = &HostApiTrampolines::authorize_ingest;
    api_.stream_push = &HostApiTrampolines::stream_push;
    api_.stream_release = &HostApiTrampolines::stream_release;
    api_.stream_update_stats = &HostApiTrampolines::stream_update_stats;
    api_.authorize_egress = &HostApiTrampolines::authorize_egress;
    api_.consumer_open = &HostApiTrampolines::consumer_open;
    api_.consumer_next = &HostApiTrampolines::consumer_next;
    api_.consumer_close = &HostApiTrampolines::consumer_close;
    api_.register_observer = &HostApiTrampolines::register_observer;
    api_.register_api_route = &HostApiTrampolines::register_api_route;
    api_.register_admission_filter = &HostApiTrampolines::register_admission_filter;
    api_.kick_stream = &HostApiTrampolines::kick_stream;
    api_.advertise_endpoint = &HostApiTrampolines::advertise_endpoint;
    api_.consumer_lag_events = &HostApiTrampolines::consumer_lag_events;
    api_.settings_open = &HostApiTrampolines::settings_open;
    api_.settings_load = &HostApiTrampolines::settings_load;
    api_.settings_store = &HostApiTrampolines::settings_store;
    api_.authorize_ingest_from = &HostApiTrampolines::authorize_ingest_from;
    api_.authorize_egress_from = &HostApiTrampolines::authorize_egress_from;
    api_.events_open = &HostApiTrampolines::events_open;
    api_.emit_event = &HostApiTrampolines::emit_event;
    api_.kick_player_key = &HostApiTrampolines::kick_player_key;
    api_.stream_tap_open = &HostApiTrampolines::stream_tap_open;
}

HostApiBridge::~HostApiBridge() {
    if (instance_ == this) instance_ = nullptr;
}

std::uintptr_t HostApiBridge::PluginHandles::issue(const std::string& plugin_id) {
    std::lock_guard lock(mutex_);
    if (auto it = by_plugin_.find(plugin_id); it != by_plugin_.end()) return it->second;
    static std::random_device rd;
    std::uintptr_t token = 0;
    do {
        token = (static_cast<std::uintptr_t>(rd()) << 32) ^ rd();
    } while (token == 0 || issued_.count(token) != 0);
    issued_.insert(token);
    by_token_.emplace(token, plugin_id);
    by_plugin_.emplace(plugin_id, token);
    return token;
}

std::optional<std::string> HostApiBridge::PluginHandles::owner(const void* handle) {
    std::lock_guard lock(mutex_);
    auto it = by_token_.find(reinterpret_cast<std::uintptr_t>(handle));
    if (it == by_token_.end()) {
        log::for_component("plugin")->error("{}: rejected an unknown or revoked handle", what_);
        return std::nullopt;
    }
    return it->second;
}

void HostApiBridge::PluginHandles::revoke(const std::string& plugin_id) {
    std::lock_guard lock(mutex_);
    auto it = by_plugin_.find(plugin_id);
    if (it == by_plugin_.end()) return;
    by_token_.erase(it->second); // the token stays in issued_
    by_plugin_.erase(it);
}

void HostApiBridge::revoke_plugin(const std::string& plugin_id) {
    settings_handles_.revoke(plugin_id);
    event_sources_.revoke(plugin_id);
}

} // namespace relay::plugin
