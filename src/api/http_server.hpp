// HTTP bootstrap: TWO separate listeners on different ports —
// management (/api/v1/* + /health, bearer auth except /health, internal-only
// binding) and public (open, exposable). Rate limiting per listener; no CORS.
// TLS terminates upstream; Relay speaks plain HTTP.
#pragma once

#include "ids/api_key_store.hpp"

#include <httplib.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace relay::api {

// Fixed-window per-caller rate limiter. A limit of 0 disables it.
class RateLimiter {
public:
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
