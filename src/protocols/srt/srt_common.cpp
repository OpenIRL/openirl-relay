#include "protocols/srt/srt_common.hpp"

#include "util/log.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/syslog.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

namespace relay::protocols::srt {
namespace {

std::mutex g_lib_mutex;
int g_lib_refs = 0;

// Route libsrt's internal logging through our logger instead of raw stderr.
// libsrt is chatty about per-connection details (handshake rejects, address
// parsing quirks), so its errors/warnings surface only at debug level; only
// fatals reach the default (info) output.
void srt_log_bridge(void* /*opaque*/, int level, const char* /*file*/, int /*line*/,
                    const char* area, const char* message) {
    static auto logger = log::for_component("libsrt");
    const char* text = message ? message : "";
    const char* component = area ? area : "srt";
    switch (level) {
        case LOG_CRIT:
            logger->warn("[{}] {}", component, text);
            break;
        case LOG_ERR:
        case LOG_WARNING:
            logger->debug("[{}] {}", component, text);
            break;
        default:
            logger->trace("[{}] {}", component, text);
            break;
    }
}

} // namespace

SrtLib::SrtLib() {
    std::lock_guard lock(g_lib_mutex);
    if (g_lib_refs++ == 0) {
        srt_startup();
        srt_setloglevel(LOG_NOTICE);
        srt_setloghandler(nullptr, &srt_log_bridge);
    }
}

SrtLib::~SrtLib() {
    std::lock_guard lock(g_lib_mutex);
    if (--g_lib_refs == 0) srt_cleanup();
}

SRTSOCKET create_listener(const ListenerSpec& spec) {
    SRTSOCKET sock = srt_create_socket();
    if (sock == SRT_INVALID_SOCK) return SRT_INVALID_SOCK;

    auto fail = [&] {
        srt_close(sock);
        return SRT_INVALID_SOCK;
    };

    const int live = SRTT_LIVE;
    if (srt_setsockflag(sock, SRTO_TRANSTYPE, &live, sizeof(live)) == SRT_ERROR) return fail();

    if (spec.rcv_latency_ms > 0) {
        const int lat = spec.rcv_latency_ms;
        if (srt_setsockflag(sock, SRTO_RCVLATENCY, &lat, sizeof(lat)) == SRT_ERROR) return fail();
    }

    if (spec.srtla) {
        const int on = 1;
        if (srt_setsockflag(sock, SRTO_SRTLA, &on, sizeof(on)) == SRT_ERROR) {
            // Stock libsrt without the SRTLA patch: the caller degrades
            // gracefully.
            return fail();
        }
    }

    if (spec.listen_callback != nullptr) {
        if (srt_listen_callback(sock, spec.listen_callback, spec.callback_opaque) == SRT_ERROR)
            return fail();
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(static_cast<std::uint16_t>(spec.port));
    if (srt_bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SRT_ERROR)
        return fail();
    if (srt_listen(sock, spec.backlog) == SRT_ERROR) return fail();
    return sock;
}

std::string socket_streamid(SRTSOCKET sock) {
    char buf[1024];
    int len = sizeof(buf);
    if (srt_getsockflag(sock, SRTO_STREAMID, buf, &len) == SRT_ERROR) return {};
    return std::string(buf, static_cast<std::size_t>(len));
}

int socket_rcv_latency_ms(SRTSOCKET sock) {
    int v = -1, len = sizeof(v);
    if (srt_getsockflag(sock, SRTO_RCVLATENCY, &v, &len) == SRT_ERROR) return -1;
    return v;
}

int socket_peer_latency_ms(SRTSOCKET sock) {
    int v = -1, len = sizeof(v);
    if (srt_getsockflag(sock, SRTO_PEERLATENCY, &v, &len) == SRT_ERROR) return -1;
    return v;
}

namespace {
// IP text and port of an address; {"", 0} for nullptr or another family.
std::pair<std::string, std::uint16_t> endpoint_of(const sockaddr* addr) {
    if (addr == nullptr) return {};
    char host[INET6_ADDRSTRLEN] = {0};
    std::uint16_t port = 0;
    if (addr->sa_family == AF_INET) {
        const auto* a = reinterpret_cast<const sockaddr_in*>(addr);
        inet_ntop(AF_INET, &a->sin_addr, host, sizeof(host));
        port = ntohs(a->sin_port);
    } else if (addr->sa_family == AF_INET6) {
        const auto* a = reinterpret_cast<const sockaddr_in6*>(addr);
        inet_ntop(AF_INET6, &a->sin6_addr, host, sizeof(host));
        port = ntohs(a->sin6_port);
    }
    return {host, port};
}

// Peer IP text and port; {"", 0} when the socket has no peer.
std::pair<std::string, std::uint16_t> peer_endpoint(SRTSOCKET sock) {
    sockaddr_storage ss{};
    int len = sizeof(ss);
    if (srt_getpeername(sock, reinterpret_cast<sockaddr*>(&ss), &len) == SRT_ERROR) return {};
    return endpoint_of(reinterpret_cast<const sockaddr*>(&ss));
}
} // namespace

std::string ip_of(const sockaddr* addr) { return endpoint_of(addr).first; }

std::string peer_address(SRTSOCKET sock) {
    const auto [host, port] = peer_endpoint(sock);
    if (host.empty()) return {};
    return host + ":" + std::to_string(port);
}

std::string peer_ip(SRTSOCKET sock) { return peer_endpoint(sock).first; }

} // namespace relay::protocols::srt
