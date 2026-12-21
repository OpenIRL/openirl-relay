#include "core/stream_registry.hpp"

#include "core/actor.hpp"

#include "util/log.hpp"

#include <nlohmann/json.hpp>

#include <condition_variable>

namespace relay::core {

namespace {

constexpr std::size_t kRefusalQueue = 1024;

const char* reason_name(DenyReason reason) {
    switch (reason) {
    case DenyReason::kNotFound: return "unknown_key";
    case DenyReason::kNotAuthorized: return "denied";
    case DenyReason::kNotLive: return "not_live";
    case DenyReason::kAlreadyActive: return "busy";
    }
    return "denied";
}

} // namespace

StreamRegistry::StreamRegistry(Options opts, std::shared_ptr<Authorizer> authorizer)
    : opts_(opts), authorizer_(std::move(authorizer)) {
    refusals_ = std::make_unique<EventQueue>(kRefusalQueue, [this](const Event& event) {
        if (auto* hub = observers_.load()) hub->emit(event);
    });
    janitor_ = std::thread([this] { janitor_loop(); });
}

StreamRegistry::~StreamRegistry() {
    refusals_.reset();
    {
        std::lock_guard lock(janitor_mutex_);
        stopping_ = true;
    }
    janitor_cv_.notify_all();
    if (janitor_.joinable()) janitor_.join();
    shutdown_all();
}

void StreamRegistry::set_authorizer(std::shared_ptr<Authorizer> authorizer) {
    std::lock_guard lock(mutex_);
    authorizer_ = std::move(authorizer);
}

std::shared_ptr<Authorizer> StreamRegistry::authorizer() const {
    std::lock_guard lock(mutex_);
    return authorizer_;
}

void StreamRegistry::add_admission_filter(std::shared_ptr<AdmissionFilter> filter) {
    std::lock_guard lock(mutex_);
    admission_.push_back(std::move(filter));
}

void StreamRegistry::remove_admission_filter(const std::shared_ptr<AdmissionFilter>& filter) {
    std::lock_guard lock(mutex_);
    std::erase(admission_, filter);
}

// Run admission filters (feature-access-control) once the key is resolved and
// before anything is opened; the first deny wins, fail closed. Returns true
// when admission passes. A denied origin always gets kNotAuthorized, whether
// its key was valid or not, so admission never tells a blocked client which
// keys exist.
bool StreamRegistry::admit(const std::string& direction, const std::string& key,
                           std::int64_t stream_id, std::int64_t player_key_id,
                           const std::string& ingest_key, const std::string& remote_addr) {
    if (admission_held_.load()) return false;
    std::vector<std::shared_ptr<AdmissionFilter>> filters;
    {
        std::lock_guard lock(mutex_);
        filters = admission_;
    }
    for (const auto& f : filters)
        if (!f->admit(direction, key, ingest_key, stream_id, player_key_id, remote_addr))
            return false;
    return true;
}

AcquireIngestResult StreamRegistry::acquire_ingest(const std::string& key,
                                                   const std::string& description,
                                                   const std::string& remote_addr,
                                                   bool admitted) {
    auto auth = authorizer();
    const IngestAuth decision = auth->authorize_ingest(key);
    const bool let_in =
        admitted || admit("ingest", key, decision.allowed ? decision.stream_id : 0, 0,
                          decision.allowed ? decision.ingest_key : "", remote_addr);
    if (!decision.allowed) {
        refused("ingest", reason_name(decision.reason), 0, "", remote_addr);
        return {nullptr, let_in ? decision.reason : DenyReason::kNotAuthorized};
    }
    if (!let_in) {
        refused("ingest", "denied", decision.stream_id, decision.ingest_key, remote_addr);
        return {nullptr, DenyReason::kNotAuthorized};
    }

    std::shared_ptr<Stream> stream;
    {
        // Attach under the lock: teardown_expired and kick_stream remove a
        // Stream only while it has no producer, under the same lock.
        std::lock_guard lock(mutex_);
        auto it = live_.find(decision.ingest_key);
        if (it == live_.end()) {
            stream = std::make_shared<Stream>(decision.ingest_key, opts_.ring_capacity_ms,
                                              decision.stream_id);
            live_.emplace(decision.ingest_key, stream);
        } else {
            stream = it->second;
        }
        if (!stream->attach_producer(description)) {
            refused("ingest", "busy", decision.stream_id, decision.ingest_key, remote_addr);
            return {nullptr, DenyReason::kAlreadyActive};
        }
    }

    auth->on_stream_started(decision.ingest_key);
    accepted("ingest", *stream, remote_addr);
    emit_stream_event("stream.online", *stream, "{}");
    log::for_component("registry")->info("stream {} live ({})", stream->stream_id(), description);
    return {stream, DenyReason::kNotFound};
}

// A publisher came or went: the Relay itself is the actor, unless an API
// request caused it (a kick), which names its key.
void StreamRegistry::emit_stream_event(const char* type, const Stream& stream,
                                       const char* data_json) {
    auto* hub = observers_.load();
    if (!hub) return;
    hub->emit(
        Event{type, current_actor(), stream.stream_id(), stream.ingest_key(), data_json});
}

void StreamRegistry::release_ingest(const std::shared_ptr<Stream>& stream) {
    if (!stream) return;
    if (!stream->detach_producer()) return; // already dropped by kick_stream
    authorizer()->on_stream_stopped(stream->ingest_key());
    emit_stream_event("stream.offline", *stream, R"({"reason":"disconnected"})");
    log::for_component("registry")
        ->info("stream {} publisher disconnected (grace {}s)", stream->stream_id(),
               opts_.publisher_exit_delay_s);
}

AcquireEgressResult StreamRegistry::acquire_egress(const std::string& key,
                                                   const std::string& remote_addr,
                                                   bool admitted) {
    const EgressAuth decision = authorizer()->authorize_egress(key);
    const bool let_in =
        admitted || admit("egress", key, decision.allowed ? decision.stream_id : 0,
                          decision.allowed ? decision.player_key_id : 0,
                          decision.allowed ? decision.ingest_key : "", remote_addr);
    if (!decision.allowed) {
        refused("egress", reason_name(decision.reason), 0, "", remote_addr);
        return {nullptr, let_in ? decision.reason : DenyReason::kNotAuthorized};
    }
    if (!let_in) {
        refused("egress", "denied", decision.stream_id, decision.ingest_key, remote_addr);
        return {nullptr, DenyReason::kNotAuthorized};
    }

    std::shared_ptr<Stream> stream = find_live(decision.ingest_key);
    if (!stream || !stream->has_producer()) {
        refused("egress", "not_live", decision.stream_id, decision.ingest_key, remote_addr);
        return {nullptr, DenyReason::kNotLive};
    }
    accepted("egress", *stream, remote_addr);
    return {stream, DenyReason::kNotFound, decision.player_key_id};
}

StreamRegistry::Screen StreamRegistry::screen_ingest(const std::string& key,
                                                     const std::string& remote_addr) {
    const IngestAuth decision = authorizer()->authorize_ingest(key);
    const bool let_in = admit("ingest", key, decision.allowed ? decision.stream_id : 0, 0,
                              decision.allowed ? decision.ingest_key : "", remote_addr);
    if (!decision.allowed) {
        refused("ingest", reason_name(decision.reason), 0, "", remote_addr);
        return Screen::kRefused;
    }
    if (!let_in) {
        refused("ingest", "denied", decision.stream_id, decision.ingest_key, remote_addr);
        return Screen::kRefused;
    }
    // Refused here rather than after accept: a socket closed right after the
    // handshake looks connected to the caller until its idle timeout. The
    // attach after accept still decides a race between two callers.
    if (const auto live = find_live(decision.ingest_key); live && live->has_producer()) {
        refused("ingest", "busy", decision.stream_id, decision.ingest_key, remote_addr);
        return Screen::kBusy;
    }
    return Screen::kAdmitted;
}

StreamRegistry::Screen StreamRegistry::screen_egress(const std::string& key,
                                                     const std::string& remote_addr) {
    const EgressAuth decision = authorizer()->authorize_egress(key);
    const bool let_in = admit("egress", key, decision.allowed ? decision.stream_id : 0,
                          decision.allowed ? decision.player_key_id : 0,
                              decision.allowed ? decision.ingest_key : "", remote_addr);
    if (!decision.allowed) {
        refused("egress", reason_name(decision.reason), 0, "", remote_addr);
        return Screen::kRefused;
    }
    if (!let_in) {
        refused("egress", "denied", decision.stream_id, decision.ingest_key, remote_addr);
        return Screen::kRefused;
    }
    // Not live: refused in the handshake so the player sees it at once
    // instead of a connection that dies at its idle timeout.
    if (const auto live = find_live(decision.ingest_key); !live || !live->has_producer()) {
        refused("egress", "not_live", decision.stream_id, decision.ingest_key, remote_addr);
        return Screen::kNotLive;
    }
    return Screen::kAdmitted;
}

void StreamRegistry::refused(const std::string& direction, const std::string& reason,
                             std::int64_t stream_id, const std::string& ingest_key,
                             const std::string& remote_addr) {
    if (!observers_.load()) return;
    refusals_->post(Event{"connection.refused", current_actor(), stream_id, ingest_key,
                          nlohmann::json{{"direction", direction},
                                         {"reason", reason},
                                         {"remote_addr", remote_addr}}
                              .dump()});
}

void StreamRegistry::accepted(const char* direction, const Stream& stream,
                              const std::string& remote_addr) {
    auto* hub = observers_.load();
    if (!hub) return;
    hub->emit(Event{"connection.accepted", current_actor(), stream.stream_id(),
                           stream.ingest_key(),
                           nlohmann::json{{"direction", direction}, {"remote_addr", remote_addr}}
                               .dump()});
}

bool StreamRegistry::kick_stream(const std::string& ingest_key) {
    // Drop the publisher and tear the Stream down; consumers end as the ring
    // closes. The publisher's adapter read loop bails on its next push/read.
    std::shared_ptr<Stream> stream;
    {
        std::lock_guard lock(mutex_);
        auto it = live_.find(ingest_key);
        if (it == live_.end() || !it->second->detach_producer()) return false;
        stream = it->second;
        live_.erase(it);
    }
    authorizer()->on_stream_stopped(ingest_key);
    emit_stream_event("stream.offline", *stream, R"({"reason":"kicked"})");
    stream->shutdown();
    log::for_component("registry")->info("stream {} kicked (publisher dropped)",
                                         stream->stream_id());
    return true;
}

int StreamRegistry::kick_player_key(std::int64_t stream_id, std::int64_t player_key_id) {
    const auto key = authorizer()->player_key(stream_id, player_key_id);
    return key ? revoke_egress(*key) : -1;
}

int StreamRegistry::revoke_egress(const std::string& egress_key) {
    std::vector<std::shared_ptr<Stream>> streams;
    {
        std::lock_guard lock(mutex_);
        streams.reserve(live_.size());
        for (const auto& [key, stream] : live_) streams.push_back(stream);
    }
    int dropped = 0;
    for (const auto& stream : streams) {
        const int n = stream->revoke_consumers(egress_key);
        if (n > 0)
            log::for_component("registry")->info("stream {}: player key revoked, {} player(s) dropped",
                                                 stream->stream_id(), n);
        dropped += n;
    }
    return dropped;
}

std::shared_ptr<Stream> StreamRegistry::find_live(const std::string& ingest_key) const {
    std::lock_guard lock(mutex_);
    auto it = live_.find(ingest_key);
    return it == live_.end() ? nullptr : it->second;
}

std::shared_ptr<Stream> StreamRegistry::find_published(std::int64_t stream_id) const {
    if (stream_id <= 0) return nullptr;
    std::lock_guard lock(mutex_);
    for (const auto& [key, stream] : live_)
        if (stream->stream_id() == stream_id && stream->has_producer()) return stream;
    return nullptr;
}

std::vector<StreamRegistry::LiveInfo> StreamRegistry::live_snapshot() const {
    std::vector<LiveInfo> out;
    std::lock_guard lock(mutex_);
    out.reserve(live_.size());
    for (const auto& [key, stream] : live_) {
        out.push_back({key, stream->has_producer(), stream->consumer_count()});
    }
    return out;
}

void StreamRegistry::teardown_expired() {
    const auto now = util::mono_now();
    std::vector<std::shared_ptr<Stream>> doomed;
    {
        std::lock_guard lock(mutex_);
        for (auto it = live_.begin(); it != live_.end();) {
            const auto& stream = it->second;
            bool expired = false;
            if (!stream->has_producer()) {
                // Publisher exit delay: keep the Stream so a reconnecting
                // publisher resumes without tearing down consumers.
                const auto left = stream->producer_left_at();
                const bool grace_over =
                    left && (now - *left) > std::chrono::seconds(opts_.publisher_exit_delay_s);
                const bool idle =
                    stream->consumer_count() == 0 &&
                    (now - stream->last_activity()) > std::chrono::seconds(opts_.idle_timeout_s);
                expired = grace_over || idle;
            }
            if (expired) {
                doomed.push_back(stream);
                it = live_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& s : doomed) {
        s->shutdown();
        log::for_component("registry")->info("stream {} torn down", s->stream_id());
    }
}

void StreamRegistry::shutdown_all() {
    std::map<std::string, std::shared_ptr<Stream>> live;
    {
        std::lock_guard lock(mutex_);
        live.swap(live_);
    }
    for (auto& [key, stream] : live) stream->shutdown();
}

void StreamRegistry::emit_stats_samples() {
    auto* hub = observers_.load();
    if (!hub || hub->empty()) return;
    // Snapshot live streams, then sample outside the registry lock.
    std::vector<std::shared_ptr<Stream>> streams;
    {
        std::lock_guard lock(mutex_);
        streams.reserve(live_.size());
        for (const auto& [key, stream] : live_) streams.push_back(stream);
    }
    for (const auto& stream : streams) {
        const auto stats = stream->publisher_stats();
        if (!stats) continue; // not live
        StatsSample sample;
        sample.ingest_key = stream->ingest_key();
        sample.stream_id = stream->stream_id();
        sample.bitrate_kbps = stats->bitrate_kbps;
        sample.throughput_kbps = stats->throughput_kbps;
        sample.rtt_ms = stats->peers.empty() ? stats->rtt_ms.value_or(0.0) : -1.0;
        // Bonded: the per-link figures travel as JSON, the same shape the
        // public stats surface serves under `peers`.
        if (!stats->peers.empty()) sample.peers_json = peers_to_json(stats->peers).dump();
        sample.dropped_pkts = stats->dropped_pkts;
        sample.uptime_s = stats->uptime_s;
        sample.consumer_count = stream->consumer_count();
        hub->stats_sample(sample);
    }
}

void StreamRegistry::janitor_loop() {
    std::unique_lock lock(janitor_mutex_);
    while (!stopping_) {
        janitor_cv_.wait_for(lock, std::chrono::seconds(1), [this] { return stopping_; });
        if (stopping_) break;
        lock.unlock();
        teardown_expired();
        emit_stats_samples();
        lock.lock();
    }
}

} // namespace relay::core
