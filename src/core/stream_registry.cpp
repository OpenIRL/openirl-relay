#include "core/stream_registry.hpp"

#include "core/actor.hpp"

#include "util/log.hpp"

#include <nlohmann/json.hpp>

#include <condition_variable>

namespace relay::core {

StreamRegistry::StreamRegistry(Options opts, std::shared_ptr<Authorizer> authorizer)
    : opts_(opts), authorizer_(std::move(authorizer)) {
    janitor_ = std::thread([this] { janitor_loop(); });
}

StreamRegistry::~StreamRegistry() {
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
                           std::int64_t stream_id, const std::string& ingest_key,
                           const std::string& remote_addr) {
    std::vector<std::shared_ptr<AdmissionFilter>> filters;
    {
        std::lock_guard lock(mutex_);
        filters = admission_;
    }
    for (const auto& f : filters)
        if (!f->admit(direction, key, ingest_key, stream_id, remote_addr)) return false;
    return true;
}

AcquireIngestResult StreamRegistry::acquire_ingest(const std::string& key,
                                                   const std::string& description,
                                                   const std::string& remote_addr,
                                                   bool admitted) {
    auto auth = authorizer();
    const IngestAuth decision = auth->authorize_ingest(key);
    if (!admitted && !admit("ingest", key, decision.allowed ? decision.stream_id : 0,
               decision.allowed ? decision.ingest_key : "", remote_addr))
        return {nullptr, DenyReason::kNotAuthorized};
    if (!decision.allowed) return {nullptr, decision.reason};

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
        if (!stream->attach_producer(description))
            return {nullptr, DenyReason::kAlreadyActive};
    }

    auth->on_stream_started(decision.ingest_key);
    emit_stream_event("stream.online", *stream, "{}");
    log::for_component("registry")->info("stream '{}' live ({})", decision.ingest_key,
                                         description);
    return {stream, DenyReason::kNotFound};
}

// A publisher came or went: the Relay itself is the actor, unless an API
// request caused it (a kick), which names its key.
void StreamRegistry::emit_stream_event(const char* type, const Stream& stream,
                                       const char* data_json) {
    if (!observers_) return;
    observers_->emit(
        Event{type, current_actor(), stream.stream_id(), stream.ingest_key(), data_json});
}

void StreamRegistry::release_ingest(const std::shared_ptr<Stream>& stream) {
    if (!stream) return;
    if (!stream->detach_producer()) return; // already dropped by kick_stream
    authorizer()->on_stream_stopped(stream->ingest_key());
    emit_stream_event("stream.offline", *stream, R"({"reason":"disconnected"})");
    log::for_component("registry")
        ->info("stream '{}' publisher disconnected (grace {}s)", stream->ingest_key(),
               opts_.publisher_exit_delay_s);
}

AcquireEgressResult StreamRegistry::acquire_egress(const std::string& key,
                                                   const std::string& remote_addr,
                                                   bool admitted) {
    const EgressAuth decision = authorizer()->authorize_egress(key);
    if (!admitted && !admit("egress", key, decision.allowed ? decision.stream_id : 0,
               decision.allowed ? decision.ingest_key : "", remote_addr))
        return {nullptr, DenyReason::kNotAuthorized};
    if (!decision.allowed) return {nullptr, decision.reason};

    std::shared_ptr<Stream> stream = find_live(decision.ingest_key);
    if (!stream || !stream->has_producer()) return {nullptr, DenyReason::kNotLive};
    return {stream, DenyReason::kNotFound};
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
    log::for_component("registry")->info("stream '{}' kicked (publisher dropped)",
                                         ingest_key);
    return true;
}

int StreamRegistry::revoke_egress(const std::string& egress_key) {
    std::vector<std::shared_ptr<Stream>> streams;
    {
        std::lock_guard lock(mutex_);
        streams.reserve(live_.size());
        for (const auto& [key, stream] : live_) streams.push_back(stream);
    }
    int dropped = 0;
    for (const auto& stream : streams) dropped += stream->revoke_consumers(egress_key);
    if (dropped > 0)
        log::for_component("registry")->info("player key '{}' revoked, {} player(s) dropped",
                                             egress_key, dropped);
    return dropped;
}

std::shared_ptr<Stream> StreamRegistry::find_live(const std::string& ingest_key) const {
    std::lock_guard lock(mutex_);
    auto it = live_.find(ingest_key);
    return it == live_.end() ? nullptr : it->second;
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
        log::for_component("registry")->info("stream '{}' torn down", s->ingest_key());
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
    if (!observers_ || observers_->empty()) return;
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
        observers_->stats_sample(sample);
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
