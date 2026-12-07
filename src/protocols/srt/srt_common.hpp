// Shared SRT plumbing for the base adapters: library lifetime,
// listener setup, streamid/latency accessors.
#pragma once

#include <srt/srt.h>

#include <cstdint>
#include <string>

namespace relay::protocols::srt {

// Process-wide srt_startup()/srt_cleanup() (refcounted).
class SrtLib {
public:
    SrtLib();
    ~SrtLib();
    SrtLib(const SrtLib&) = delete;
    SrtLib& operator=(const SrtLib&) = delete;
};

struct ListenerSpec {
    int port = 0;
    int backlog = 100;
    // Receiver-side latency floor applied on the listener socket (publisher
    // listeners). <= 0 leaves the SRT default.
    int rcv_latency_ms = 0;
    bool srtla = false; // designate the fork's SRTLA demux listener
    srt_listen_callback_fn* listen_callback = nullptr;
    void* callback_opaque = nullptr;
};

// Create + bind + listen. Returns SRT_INVALID_SOCK on failure (logged by the
// caller with srt_getlasterror_str()).
SRTSOCKET create_listener(const ListenerSpec& spec);

// The negotiated streamid of an accepted socket (raw, un-normalized).
std::string socket_streamid(SRTSOCKET sock);

// Negotiated receiver latency of the connection, ms (-1 on error).
int socket_rcv_latency_ms(SRTSOCKET sock);
int socket_peer_latency_ms(SRTSOCKET sock);

// "ip:port" of the connected peer (for logs; may be empty on error).
std::string peer_address(SRTSOCKET sock);
// The peer's IP alone ("" when unknown): what admission filters match on.
std::string peer_ip(SRTSOCKET sock);
// The same for an address handed to a listen callback (nullptr -> "").
std::string ip_of(const sockaddr* addr);

} // namespace relay::protocols::srt
