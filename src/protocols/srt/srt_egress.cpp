#include "protocols/srt/srt_egress.hpp"

#include "core/streamid.hpp"
#include "util/log.hpp"

#include <chrono>
#include <stdexcept>
#include <system_error>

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
    // As for publishers: every attempt reaches the admission filters, and a
    // stream that is not live is refused here (503), re-checked after accept
    // for a publisher leaving in between.
    auto* self = static_cast<SrtEgressAdapter*>(opaque);
    const std::string ip = ip_of(peeraddr);
    const auto normalized = core::normalize_streamid(streamid ? streamid : "");
    if (!normalized || normalized->mode == core::StreamIdMode::kPublish) {
        self->registry_.refused("egress", "malformed", 0, "", ip);
        srt_setrejectreason(ns, SRT_REJC_PREDEFINED + 400);
        return -1;
    }
    switch (self->registry_.screen_egress(normalized->key, ip)) {
    case core::StreamRegistry::Screen::kAdmitted: {
        // Refuse a player over a limit in the handshake already; the accept loop
        // checks again when it counts the player.
        const auto auth = self->registry_.authorizer()->authorize_egress(normalized->key);
        const auto stream = auth.allowed ? self->registry_.find_live(auth.ingest_key) : nullptr;
        if (self->player_limit(normalized->key, stream.get()) != nullptr) {
            self->registry_.refused("egress", "limit", stream ? stream->stream_id() : 0,
                                    stream ? stream->ingest_key() : "", ip);
            srt_setrejectreason(ns, SRT_REJC_PREDEFINED + 429);
            return -1;
        }
        return 0;
    }
    case core::StreamRegistry::Screen::kNotLive:
        srt_setrejectreason(ns, SRT_REJC_PREDEFINED + 503);
        return -1;
    default:
        srt_setrejectreason(ns, SRT_REJC_PREDEFINED + 403);
        return -1;
    }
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
            logger->debug("rejecting player {}: {}", peer_address(sock),
                          core::deny_reason_name(acquired.reason));
            srt_close(sock);
            continue;
        }

        if (const char* limit = reserve_player(normalized->key, *acquired.stream)) {
            logger->warn("rejecting player {}: {} player limit reached", peer_address(sock), limit);
            registry_.refused("egress", "limit", acquired.stream->stream_id(),
                              acquired.stream->ingest_key(), peer_ip(sock));
            srt_close(sock);
            continue;
        }

        // Keys are credentials: logs name the stream and the player key by id.
        const std::string who = fmt::format("{} (stream {}, player key {})", peer_address(sock),
                                            acquired.stream->stream_id(),
                                            acquired.player_key_id);
        auto consumer = acquired.stream->open_consumer(normalized->key);
        // A key revoked after acquire_egress() but before the consumer existed
        // was missed by the revoke sweep: check it again now that it does. The
        // management API removes a key before it sweeps, so one of the two
        // catches every player.
        if (!registry_.authorizer()->authorize_egress(normalized->key).allowed) {
            logger->info("dropping player {}: key revoked", who);
            consumer.reset();
            release_player(normalized->key);
            srt_close(sock);
            continue;
        }
        logger->info("player {} connected", who);
        bool started = true;
        {
            std::lock_guard lock(mutex_);
            active_.insert(sock);
            reap_finished_locked();
            try {
                conn_threads_.emplace_back([this, sock, consumer = std::move(consumer),
                                            key = normalized->key, who]() mutable {
                    connection_loop(sock, std::move(consumer), std::move(key), who);
                });
            } catch (const std::system_error& e) {
                // Out of threads: refuse this player, keep serving the others.
                logger->error("dropping player {}: no thread for it ({})", who, e.what());
                active_.erase(sock);
                started = false;
            }
        }
        if (!started) {
            release_player(normalized->key);
            srt_close(sock);
        }
    }
}

const char* SrtEgressAdapter::player_limit(const std::string& key,
                                           const core::Stream* stream) const {
    std::lock_guard lock(limits_mutex_);
    if (opts_.max_players > 0 && players_ >= opts_.max_players) return "relay";
    if (stream != nullptr && opts_.max_players_per_stream > 0 &&
        stream->consumer_count() >= opts_.max_players_per_stream)
        return "stream";
    if (opts_.max_players_per_key > 0) {
        const auto it = players_per_key_.find(key);
        if (it != players_per_key_.end() && it->second >= opts_.max_players_per_key)
            return "player key";
    }
    return nullptr;
}

const char* SrtEgressAdapter::reserve_player(const std::string& key, const core::Stream& stream) {
    // The accept loop is the only caller, so no other reservation runs in between.
    if (const char* limit = player_limit(key, &stream)) return limit;
    std::lock_guard lock(limits_mutex_);
    ++players_;
    ++players_per_key_[key];
    return nullptr;
}

void SrtEgressAdapter::release_player(const std::string& key) {
    std::lock_guard lock(limits_mutex_);
    --players_;
    const auto it = players_per_key_.find(key);
    if (it != players_per_key_.end() && --it->second <= 0) players_per_key_.erase(it);
}

void SrtEgressAdapter::connection_loop(SRTSOCKET sock,
                                       std::unique_ptr<core::Consumer> consumer,
                                       std::string egress_key, const std::string& who) {
    auto logger = log::for_component("srt-egress");
    std::uint64_t reported_lag = 0;

    for (;;) {
        if (stopping_.load()) break;
        if (consumer->revoked()) {
            logger->info("dropping player {}: key revoked", who);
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
            logger->warn("player {} lagged; resynced forward ({} events)", who,
                         reported_lag);
            if (opts_.max_lag_events > 0 &&
                reported_lag > static_cast<std::uint64_t>(opts_.max_lag_events)) {
                logger->warn("dropping persistently lagging player {}", who);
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
    logger->info("player {} disconnected", who);
    release_player(egress_key);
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
