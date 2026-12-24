#include "protocols/srt/srt_ingest.hpp"

#include "core/streamid.hpp"
#include "protocols/srt/srt_trace.hpp"
#include "util/log.hpp"

#include <algorithm>
#include <chrono>
#include <optional>
#include <stdexcept>

namespace relay::protocols::srt {
namespace {

constexpr int kRecvTimeoutMs = 1000;
constexpr auto kStatsInterval = std::chrono::seconds(1);

} // namespace

SrtIngestAdapter::SrtIngestAdapter(Options opts, core::StreamRegistry& registry,
                                   std::string protocol_id)
    : opts_(opts), registry_(registry), protocol_id_(std::move(protocol_id)) {}

SrtIngestAdapter::~SrtIngestAdapter() { stop(); }

void SrtIngestAdapter::start() {
    ListenerSpec spec;
    spec.port = opts_.port;
    spec.backlog = opts_.backlog;
    spec.rcv_latency_ms = opts_.latency_min_ms;
    spec.srtla = opts_.srtla;
    spec.listen_callback = &SrtIngestAdapter::listen_callback;
    spec.callback_opaque = this;

    listener_ = create_listener(spec);
    if (listener_ == SRT_INVALID_SOCK)
        throw std::runtime_error(protocol_id_ + " ingest listener on port " +
                                 std::to_string(opts_.port) +
                                 " failed: " + srt_getlasterror_str());

    stopping_.store(false);
    accept_thread_ = std::thread([this] { accept_loop(); });
    log::for_component(protocol_id_ + "-ingest")
        ->info("listening on udp/{} (latency floor {} ms, cap {} ms, idle timeout {} s)",
               opts_.port, opts_.latency_min_ms, opts_.latency_max_ms, opts_.idle_timeout_s);
}

void SrtIngestAdapter::stop() {
    stopping_.store(true);
    if (listener_ != SRT_INVALID_SOCK) {
        srt_close(listener_);
        listener_ = SRT_INVALID_SOCK;
    }
    {
        std::lock_guard lock(mutex_);
        for (SRTSOCKET s : active_) srt_close(s);
    }
    if (accept_thread_.joinable()) accept_thread_.join();
    std::vector<std::thread> threads;
    {
        std::lock_guard lock(mutex_);
        threads.swap(conn_threads_);
    }
    for (auto& t : threads)
        if (t.joinable()) t.join();
}

int SrtIngestAdapter::listen_callback(void* opaque, SRTSOCKET ns, int /*hsversion*/,
                                      const sockaddr* peeraddr, const char* streamid) {
    // Pre-handshake gate: unknown/unmapped keys, denied sources and keys that
    // already have a publisher never complete the handshake (fail closed).
    // The admission filters see every attempt here, a guessed key too; a
    // denied one is answered like an unknown key. The producer is attached
    // post-accept.
    auto* self = static_cast<SrtIngestAdapter*>(opaque);
    const std::string ip = ip_of(peeraddr);
    const auto normalized = core::normalize_streamid(streamid ? streamid : "");
    if (!normalized || normalized->mode == core::StreamIdMode::kRequest) {
        self->registry_.refused("ingest", "malformed", 0, "", ip);
        srt_setrejectreason(ns, SRT_REJC_PREDEFINED + 400);
        return -1;
    }
    switch (self->registry_.screen_ingest(normalized->key, ip)) {
    case core::StreamRegistry::Screen::kAdmitted: return 0;
    case core::StreamRegistry::Screen::kBusy:
        srt_setrejectreason(ns, SRT_REJC_PREDEFINED + 409);
        return -1;
    default:
        srt_setrejectreason(ns, SRT_REJC_PREDEFINED + 403);
        return -1;
    }
}

void SrtIngestAdapter::accept_loop() {
    auto logger = log::for_component(protocol_id_ + "-ingest");
    while (!stopping_.load()) {
        sockaddr_storage ss{};
        int addrlen = sizeof(ss);
        SRTSOCKET sock = srt_accept(listener_, reinterpret_cast<sockaddr*>(&ss), &addrlen);
        if (sock == SRT_INVALID_SOCK) {
            if (stopping_.load()) break;
            continue;
        }

        // Latency cap is checked after the handshake.
        const int negotiated = socket_rcv_latency_ms(sock);
        if (opts_.latency_max_ms > 0 && negotiated > opts_.latency_max_ms) {
            logger->warn("rejecting publisher {}: latency {} ms exceeds cap {} ms",
                         peer_address(sock), negotiated, opts_.latency_max_ms);
            registry_.refused("ingest", "latency", 0, "", peer_ip(sock));
            srt_close(sock);
            continue;
        }

        const auto normalized = core::normalize_streamid(socket_streamid(sock));
        if (!normalized) { // raced config change; callback already filtered
            srt_close(sock);
            continue;
        }

        const std::string peer = peer_address(sock);
        auto acquired =
            registry_.acquire_ingest(normalized->key, protocol_id_ + "://" + peer, peer_ip(sock),
                                 /*admitted=*/true);
        if (!acquired.stream) {
            logger->warn("rejecting publisher {} for key '{}': {}", peer, normalized->key,
                         core::deny_reason_name(acquired.reason));
            srt_close(sock);
            continue;
        }

        const int timeout = kRecvTimeoutMs;
        srt_setsockflag(sock, SRTO_RCVTIMEO, &timeout, sizeof(timeout));

        logger->info("publisher {} connected (key '{}', latency {} ms)", peer,
                     normalized->key, negotiated);
        track(sock);
        std::lock_guard lock(mutex_);
        reap_finished_locked();
        conn_threads_.emplace_back(
            [this, sock, stream = std::move(acquired.stream)]() mutable {
                connection_loop(sock, std::move(stream));
            });
    }
}

void SrtIngestAdapter::reap_finished_locked() {
    for (auto id : finished_) {
        for (auto it = conn_threads_.begin(); it != conn_threads_.end(); ++it) {
            if (it->get_id() == id) {
                it->join();
                conn_threads_.erase(it);
                break;
            }
        }
    }
    finished_.clear();
}

void SrtIngestAdapter::connection_loop(SRTSOCKET sock, std::shared_ptr<core::Stream> stream) {
    auto logger = log::for_component(protocol_id_ + "-ingest");
    const auto started = util::mono_now();
    const int negotiated_latency = socket_rcv_latency_ms(sock);

    // TSBPD holds the first packet back for the negotiated latency, so the
    // idle clock starts once that has passed.
    const auto idle_timeout = std::chrono::seconds(opts_.idle_timeout_s);
    auto last_media = started + std::chrono::milliseconds(std::max(negotiated_latency, 0));

    auto last_stats = util::mono_now();
    std::uint64_t bytes_since_stats = 0;
    // Totals at the last sample, for the delivered share of each interval.
    std::int64_t received_before = 0;
    std::int64_t dropped_before = 0;

    std::optional<IngestTrace> trace;
    if (logger->should_log(spdlog::level::debug))
        trace.emplace(logger, fmt::format("@{} (stream {})", sock, stream->stream_id()), started);

    char buf[1500];
    for (;;) {
        if (stopping_.load()) break;
        // Kicked or mapping deleted: the registry detached the producer.
        if (!stream->has_producer()) {
            logger->info("dropping publisher for key '{}': stream kicked",
                         stream->ingest_key());
            break;
        }
        const int n = srt_recvmsg(sock, buf, sizeof(buf));
        if (n == SRT_ERROR) {
            if (srt_getlasterror(nullptr) == SRT_EASYNCRCV ||
                srt_getlasterror(nullptr) == SRT_ETIMEOUT) {
                // idle publisher: fall through to the stats cadence
            } else {
                break; // disconnected / closed
            }
        } else if (n > 0) {
            auto payload = std::make_shared<std::vector<std::uint8_t>>(
                reinterpret_cast<std::uint8_t*>(buf), reinterpret_cast<std::uint8_t*>(buf) + n);
            if (trace) trace->message(*payload, util::mono_now());
            stream->push(std::move(payload));
            bytes_since_stats += static_cast<std::uint64_t>(n);
            last_media = util::mono_now();
        }

        const auto now = util::mono_now();
        // Connected but silent (keepalives only, or nothing deliverable): free
        // the key so the publisher can reconnect.
        if (opts_.idle_timeout_s > 0 && now - last_media >= idle_timeout) {
            logger->warn("dropping publisher for key '{}': no media for {} s",
                         stream->ingest_key(), opts_.idle_timeout_s);
            break;
        }
        if (now - last_stats >= kStatsInterval) {
            SRT_TRACEBSTATS perf{};
            if (srt_bstats(sock, &perf, 0) != SRT_ERROR) {
                core::PublisherStats s;
                s.dropped_pkts = static_cast<std::uint64_t>(perf.pktRcvDropTotal);
                s.rtt_ms = perf.msRTT;
                s.buffer_ms = perf.msRcvBuf;
                const auto interval_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                             now - last_stats)
                                             .count();
                s.bitrate_kbps = interval_ms > 0
                                     ? static_cast<std::uint32_t>(bytes_since_stats * 8 /
                                                                  static_cast<std::uint64_t>(
                                                                      interval_ms))
                                     : 0;
                s.throughput_kbps = static_cast<std::uint32_t>(perf.mbpsRecvRate * 1000.0);
                s.uptime_s = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::seconds>(now - started).count());
                s.latency_ms = negotiated_latency;
                s.quality = perf.pctRcvQuality; // first-try share, % (link quality)
                const std::int64_t received = perf.pktRecvUniqueTotal;
                const std::int64_t dropped = perf.pktRcvDropTotal;
                s.delivered = core::delivered_pct(
                    static_cast<std::uint64_t>(std::max<std::int64_t>(0, received - received_before)),
                    static_cast<std::uint64_t>(std::max<std::int64_t>(0, dropped - dropped_before)));
                received_before = received;
                dropped_before = dropped;
                fill_bonded_stats(sock, s);
                if (trace) trace->links(s, now);
                stream->update_publisher_stats(s);
            }
            last_stats = now;
            bytes_since_stats = 0;
        }
        if (trace && trace->due(now)) {
            SRT_TRACEBSTATS perf{};
            const bool ok = srt_bstats(sock, &perf, 0) != SRT_ERROR;
            trace->check(now, ok ? &perf : nullptr);
        }
    }

    if (trace) { // the last seconds before it ended
        SRT_TRACEBSTATS perf{};
        const bool ok = srt_bstats(sock, &perf, 0) != SRT_ERROR;
        trace->finish(util::mono_now(), ok ? &perf : nullptr);
    }
    registry_.release_ingest(stream);
    srt_close(sock);
    logger->info("publisher for key '{}' disconnected", stream->ingest_key());
    std::lock_guard lock(mutex_);
    active_.erase(sock);
    finished_.push_back(std::this_thread::get_id());
}

void SrtIngestAdapter::track(SRTSOCKET sock) {
    std::lock_guard lock(mutex_);
    active_.insert(sock);
}

void SrtIngestAdapter::untrack(SRTSOCKET sock) {
    std::lock_guard lock(mutex_);
    active_.erase(sock);
}

} // namespace relay::protocols::srt
