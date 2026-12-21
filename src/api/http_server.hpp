// HTTP bootstrap: TWO separate listeners on different ports —
// management (/api/v1/* + /health, bearer auth except /health, internal-only
// binding) and public (open, exposable). Rate limiting per listener; no CORS.
// TLS terminates upstream; Relay speaks plain HTTP.
#pragma once

#include "ids/api_key_store.hpp"

#include <httplib.h>

#include <atomic>
#include <cstddef>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace relay::api {

// Longest request path served; longer ones get 414 before any route is matched.
// The longest route is /stats/ plus a 512-character key.
inline constexpr std::size_t kMaxPathLength = 2048;

// Largest request body read: management requests carry small JSON documents, the
// public listener serves GET only.
inline constexpr std::size_t kMaxManagementBody = 1024 * 1024;
inline constexpr std::size_t kMaxPublicBody = 0;

// Stack of each HTTP worker thread. Route patterns are std::regex, whose matcher
// recurses once per path character; musl gives threads only 128 KiB, which a few
// hundred characters exhaust. 4 MiB covers the longest request target httplib
// accepts (8 KiB) with a wide margin.
inline constexpr std::size_t kWorkerStackBytes = 4 * 1024 * 1024;

// Fixed-window per-caller rate limiter. A limit of 0 disables it.
class RateLimiter {
public:
    // Callers tracked per window; beyond that, new callers share one bucket.
    static constexpr std::size_t kMaxCallers = 10000;
    static constexpr const char* kOverflowCaller = "*";

    explicit RateLimiter(int per_minute) : limit_(per_minute) {}

    bool allow(const std::string& caller);

private:
    const int limit_;
    std::mutex mutex_;
    std::chrono::steady_clock::time_point window_start_{};
    std::map<std::string, int> counts_;
};

// True for loopback / RFC-1918 / link-local / ULA addresses (also handles
// IPv4-mapped IPv6). Used to recognize calls arriving through the trusted
// internal network / reverse proxy.
bool is_private_address(std::string_view address);

// The rate-limit key of a request: its peer address, or behind a reverse proxy
// on the private network the last X-Forwarded-For element.
std::string caller_key(const httplib::Request& req);

class HttpServer {
public:
    struct Options {
        std::string bind;
        int port = 0;
        int rate_limit_per_min = 60;
        // When set, requests (except /health) require Authorization: Bearer
        // with a key verified by this store.
        ids::ApiKeyStore* auth = nullptr;
        std::string name; // "management" | "public" (logs)
    };

    explicit HttpServer(Options opts);
    ~HttpServer();

    // The route table. Mount everything BEFORE start(): httplib tries routes
    // in registration order and its table must not change while serving.
    // Plugin routes are added later through api::PluginRouter instead, which
    // owns the /api/v1/plugins/ namespace (plugin_routes.hpp).
    httplib::Server& routes() { return server_; }

    void start(); // throws when the listener cannot bind; returns once serving
    void stop();

    // The bound port (the ephemeral one when Options::port is 0); 0 before start().
    int port() const { return port_; }

private:
    const Options opts_;
    httplib::Server server_;
    RateLimiter limiter_;
    std::thread thread_;
    int port_ = 0;
};

// Shared error envelope: {"error": code, "message": ...}.
std::string error_body(const std::string& code, const std::string& message);

} // namespace relay::api
