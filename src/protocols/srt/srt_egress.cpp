#include "protocols/srt/srt_egress.hpp"

#include "core/streamid.hpp"
#include "util/log.hpp"

#include <chrono>
#include <stdexcept>

namespace relay::protocols::srt {
namespace {

// SRT live-mode payload ceiling; media units are sent in chunks of at most
// this size, aligned to whole units coming off the ring.
constexpr int kMaxPayload = 1316;
constexpr auto kConsumerPoll = std::chrono::milliseconds(100);

} // namespace

SrtEgressAdapter::SrtEgressAdapter(Options opts, core::StreamRegistry& registry)
    : opts_(opts), registry_(registry) {}

SrtEgressAdapter::~SrtEgressAdapter() { stop(); }

void SrtEgressAdapter::start() {
    ListenerSpec spec;
    spec.port = opts_.port;
    spec.backlog = opts_.backlog;
    spec.rcv_latency_ms = 0; // no player minimum
    spec.listen_callback = &SrtEgressAdapter::listen_callback;
    spec.callback_opaque = this;

    listener_ = create_listener(spec);
    if (listener_ == SRT_INVALID_SOCK)
        throw std::runtime_error("srt egress listener on port " + std::to_string(opts_.port) +
                                 " failed: " + srt_getlasterror_str());

    stopping_.store(false);
    accept_thread_ = std::thread([this] { accept_loop(); });
    log::for_component("srt-egress")->info("listening on udp/{} (latency cap {} ms)",
                                           opts_.port, opts_.latency_max_ms);
}

void SrtEgressAdapter::stop() {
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

int SrtEgressAdapter::listen_callback(void* opaque, SRTSOCKET ns, int /*hsversion*/,
                                      const sockaddr* peeraddr, const char* streamid) {
    auto* self = static_cast<SrtEgressAdapter*>(opaque);
    const auto normalized = core::normalize_streamid(streamid ? streamid : "");
    if (!normalized || normalized->mode == core::StreamIdMode::kPublish) {
        srt_setrejectreason(ns, SRT_REJC_PREDEFINED + 400);
        return -1;
    }
    const auto auth = self->registry_.authorizer()->authorize_egress(normalized->key);
    // As for publishers: every attempt reaches the admission filters.
    const bool admitted =
        self->registry_.admit("egress", normalized->key, auth.allowed ? auth.stream_id : 0,
                              auth.allowed ? auth.ingest_key : "", ip_of(peeraddr));
    if (!admitted || !auth.allowed) {
        srt_setrejectreason(ns, SRT_REJC_PREDEFINED + 403);
        return -1;
    }
    // Not live: refused in the handshake (503) so the player sees it at once
    // instead of a connection that dies at its idle timeout. Re-checked after
    // accept for a publisher leaving in between.
    if (const auto live = self->registry_.find_live(auth.ingest_key);
        !live || !live->has_producer()) {
        srt_setrejectreason(ns, SRT_REJC_PREDEFINED + 503);
        return -1;
    }
    return 0;
}

void SrtEgressAdapter::accept_loop() {
    auto logger = log::for_component("srt-egress");
    while (!stopping_.load()) {
        sockaddr_storage ss{};
        int addrlen = sizeof(ss);
        SRTSOCKET sock = srt_accept(listener_, reinterpret_cast<sockaddr*>(&ss), &addrlen);
        if (sock == SRT_INVALID_SOCK) {
            if (stopping_.load()) break;
            continue;
        }

        const int negotiated = socket_peer_latency_ms(sock);
        if (opts_.latency_max_ms > 0 && negotiated > opts_.latency_max_ms) {
            logger->warn("rejecting player {}: latency {} ms exceeds cap {} ms",
                         peer_address(sock), negotiated, opts_.latency_max_ms);
            srt_close(sock);
            continue;
        }

        const auto normalized = core::normalize_streamid(socket_streamid(sock));
        if (!normalized) {
            srt_close(sock);
            continue;
        }

        auto acquired = registry_.acquire_egress(normalized->key, peer_ip(sock), /*admitted=*/true);
        if (!acquired.stream) {
            // Players retrying an offline stream or a revoked key are expected
            // — keep that off the default log level.
            logger->debug("rejecting player {} for key '{}': {}", peer_address(sock),
                          normalized->key, core::deny_reason_name(acquired.reason));
            srt_close(sock);
            continue;
        }

        logger->info("player {} connected (key '{}', stream '{}')", peer_address(sock),
                     normalized->key, acquired.stream->ingest_key());
        auto consumer = acquired.stream->open_consumer(normalized->key);
        std::lock_guard lock(mutex_);
        active_.insert(sock);
        reap_finished_locked();
        conn_threads_.emplace_back([this, sock, consumer = std::move(consumer),
                                    key = normalized->key]() mutable {
            connection_loop(sock, std::move(consumer), std::move(key));
        });
    }
}

void SrtEgressAdapter::connection_loop(SRTSOCKET sock,
                                       std::unique_ptr<core::Consumer> consumer,
                                       std::string egress_key) {
    auto logger = log::for_component("srt-egress");
    std::uint64_t reported_lag = 0;

    for (;;) {
        if (stopping_.load()) break;
        if (consumer->revoked()) {
            logger->info("dropping player '{}': key revoked", egress_key);
            break;
        }
        auto unit = consumer->next(kConsumerPoll);
        if (!unit) {
            if (consumer->ended()) break; // producer gone for good
            // SRT detects a dead peer itself; also bail once the socket died.
            if (srt_getsockstate(sock) != SRTS_CONNECTED) break;
            continue;
        }

        if (consumer->lag_events() > reported_lag) {
            reported_lag = consumer->lag_events();
            logger->warn("player '{}' lagged; resynced forward ({} events)", egress_key,
                         reported_lag);
            if (opts_.max_lag_events > 0 &&
                reported_lag > static_cast<std::uint64_t>(opts_.max_lag_events)) {
                logger->warn("dropping persistently lagging player '{}'", egress_key);
                break;
            }
        }

        const auto& data = *unit->payload;
        bool failed = false;
        for (std::size_t off = 0; off < data.size() && !failed; off += kMaxPayload) {
            const int len = static_cast<int>(
                std::min<std::size_t>(kMaxPayload, data.size() - off));
            if (srt_sendmsg(sock, reinterpret_cast<const char*>(data.data() + off), len, -1,
                            1) == SRT_ERROR)
                failed = true;
        }
        if (failed) break;
    }

    srt_close(sock);
    logger->info("player '{}' disconnected", egress_key);
    std::lock_guard lock(mutex_);
    active_.erase(sock);
    finished_.push_back(std::this_thread::get_id());
}

void SrtEgressAdapter::reap_finished_locked() {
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

} // namespace relay::protocols::srt
