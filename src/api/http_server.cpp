#include "api/http_server.hpp"

#include "core/actor.hpp"

#include "util/log.hpp"

#include <nlohmann/json.hpp>

#include <pthread.h>

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <deque>
#include <stdexcept>
#include <vector>

namespace relay::api {

using nlohmann::json;

std::string error_body(const std::string& code, const std::string& message) {
    return json{{"error", code}, {"message", message}}.dump();
}

bool RateLimiter::allow(const std::string& caller) {
    if (limit_ <= 0) return true; // disabled
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(mutex_);
    if (now - window_start_ >= std::chrono::minutes(1)) {
        window_start_ = now;
        counts_.clear();
    }
    // Bounded table: once full, callers not in it yet share one bucket, so a
    // flood of distinct keys cannot grow it without limit.
    auto it = counts_.find(caller);
    if (it == counts_.end())
        it = counts_.size() < kMaxCallers ? counts_.emplace(caller, 0).first
                                          : counts_.try_emplace(kOverflowCaller, 0).first;
    return ++it->second <= limit_;
}

bool is_private_address(std::string_view address) {
    // IPv4-mapped IPv6 ("::ffff:10.0.0.5") -> check the IPv4 part.
    constexpr std::string_view kMapped = "::ffff:";
    if (address.size() > kMapped.size()) {
        bool mapped = true;
        for (std::size_t i = 0; i < kMapped.size(); ++i)
            if (std::tolower(static_cast<unsigned char>(address[i])) != kMapped[i]) mapped = false;
        if (mapped) return is_private_address(address.substr(kMapped.size()));
    }

    if (address == "::1" || address == "localhost") return true;
    // IPv6 ULA fc00::/7 and link-local fe80::/10.
    if (address.size() >= 2) {
        const char a = static_cast<char>(std::tolower(address[0]));
        const char b = static_cast<char>(std::tolower(address[1]));
        if (a == 'f' && (b == 'c' || b == 'd')) return true;
        // fe80::/10: fe80 through febf, written as a full first group.
        if (address.size() >= 5 && a == 'f' && b == 'e' &&
            std::isxdigit(static_cast<unsigned char>(address[3])) && address[4] == ':') {
            const char c = static_cast<char>(std::tolower(address[2]));
            if (c == '8' || c == '9' || c == 'a' || c == 'b') return true;
        }
    }

    // IPv4 dotted-quad.
    int octets[4] = {0, 0, 0, 0};
    int idx = 0, value = 0, digits = 0;
    for (char c : address) {
        if (c >= '0' && c <= '9') {
            value = value * 10 + (c - '0');
            if (++digits > 3 || value > 255) return false;
        } else if (c == '.') {
            if (digits == 0 || idx >= 3) return false;
            octets[idx++] = value;
            value = 0;
            digits = 0;
        } else {
            return false; // not IPv4
        }
    }
    if (digits == 0 || idx != 3) return false;
    octets[3] = value;

    if (octets[0] == 10 || octets[0] == 127) return true;
    if (octets[0] == 192 && octets[1] == 168) return true;
    if (octets[0] == 172 && octets[1] >= 16 && octets[1] <= 31) return true;
    if (octets[0] == 169 && octets[1] == 254) return true; // link-local
    return false;
}

// Rate-limit key: the direct peer — except when the request arrives through
// the trusted internal network with an X-Forwarded-For (the reverse proxy),
// where the client the proxy saw keys the bucket. That is the LAST element:
// a proxy appends the address it received the request from, and everything
// before it came from the client. XFF from a non-private peer is
// attacker-controlled and ignored, and so is an element that is no address.
std::string caller_key(const httplib::Request& req) {
    if (is_private_address(req.remote_addr)) {
        const std::string forwarded = req.get_header_value("X-Forwarded-For");
        const auto comma = forwarded.rfind(',');
        std::string_view last(forwarded);
        if (comma != std::string::npos) last.remove_prefix(comma + 1);
        while (!last.empty() && (last.front() == ' ' || last.front() == '\t')) last.remove_prefix(1);
        while (!last.empty() && (last.back() == ' ' || last.back() == '\t')) last.remove_suffix(1);
        // An IPv4 or IPv6 address: at most 45 characters of hex digits, '.' and ':'.
        const bool address = !last.empty() && last.size() <= 45 &&
                             std::all_of(last.begin(), last.end(), [](char c) {
                                 return std::isxdigit(static_cast<unsigned char>(c)) ||
                                        c == '.' || c == ':';
                             });
        if (address) return std::string(last);
    }
    return req.remote_addr;
}

namespace {

// httplib's own pool runs its workers as std::thread, whose stack size cannot be
// chosen. This one runs the same loop on threads with kWorkerStackBytes of stack.
class WorkerPool final : public httplib::TaskQueue {
public:
    WorkerPool(std::size_t count, std::size_t stack_bytes) {
        pthread_attr_t attr;
        if (pthread_attr_init(&attr) != 0) throw std::runtime_error("http worker attributes");
        pthread_attr_setstacksize(&attr, stack_bytes);
        for (std::size_t i = 0; i < count; ++i) {
            pthread_t t;
            if (pthread_create(&t, &attr, &WorkerPool::run, this) == 0) threads_.push_back(t);
        }
        pthread_attr_destroy(&attr);
        if (threads_.empty()) throw std::runtime_error("no http worker thread could be started");
    }

    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    bool enqueue(std::function<void()> fn) override {
        {
            std::lock_guard lock(mutex_);
            if (shutdown_) return false;
            jobs_.push_back(std::move(fn));
        }
        cond_.notify_one();
        return true;
    }

    void shutdown() override {
        {
            std::lock_guard lock(mutex_);
            shutdown_ = true;
        }
        cond_.notify_all();
        for (pthread_t t : threads_) pthread_join(t, nullptr);
        threads_.clear();
    }

private:
    static void* run(void* self) {
        static_cast<WorkerPool*>(self)->loop();
        return nullptr;
    }

    void loop() {
        for (;;) {
            std::function<void()> fn;
            {
                std::unique_lock lock(mutex_);
                cond_.wait(lock, [this] { return !jobs_.empty() || shutdown_; });
                if (shutdown_ && jobs_.empty()) break;
                fn = std::move(jobs_.front());
                jobs_.pop_front();
            }
            fn();
        }
#if defined(CPPHTTPLIB_OPENSSL_SUPPORT) && !defined(OPENSSL_IS_BORINGSSL) &&                      \
    !defined(LIBRESSL_VERSION_NUMBER)
        OPENSSL_thread_stop();
#endif
    }

    std::vector<pthread_t> threads_;
    std::deque<std::function<void()>> jobs_;
    std::mutex mutex_;
    std::condition_variable cond_;
    bool shutdown_ = false;
};

std::size_t worker_count() {
    // httplib's default: CPPHTTPLIB_THREAD_POOL_COUNT.
    const unsigned hw = std::thread::hardware_concurrency();
    return std::max<std::size_t>(8, hw > 0 ? hw - 1 : 0);
}

} // namespace

HttpServer::HttpServer(Options opts) : opts_(std::move(opts)), limiter_(opts_.rate_limit_per_min) {
    server_.new_task_queue = [] { return new WorkerPool(worker_count(), kWorkerStackBytes); };
    server_.set_payload_max_length(opts_.auth != nullptr ? kMaxManagementBody : kMaxPublicBody);
    server_.set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
        // Runs before any body is read and before any route pattern is matched.
        if (req.path.size() > kMaxPathLength) {
            res.status = 414;
            res.set_content(error_body("uri_too_long", "request path too long"), "application/json");
            return httplib::Server::HandlerResponse::Handled;
        }
        if (opts_.auth != nullptr) {
            // Authenticated (management) listener: successful bearer auth is
            // never throttled — the rate limit only brakes FAILED auth
            // attempts (brute force). /health stays open.
            // The request runs as the key that authenticated it: events it
            // causes name that key (core/actor.hpp). A worker serves one
            // request at a time, so the actor is set here and cleared after.
            core::set_current_actor("");
            if (req.path == "/health" && (req.method == "GET" || req.method == "HEAD"))
                return httplib::Server::HandlerResponse::Unhandled;
            const std::string header = req.get_header_value("Authorization");
            constexpr std::string_view kBearer = "Bearer ";
            if (header.rfind(kBearer, 0) == 0) {
                if (const auto key = opts_.auth->verify(header.substr(kBearer.size()))) {
                    core::set_current_actor(core::api_key_actor(key->id, key->name));
                    return httplib::Server::HandlerResponse::Unhandled;
                }
            }
            if (!limiter_.allow(caller_key(req))) {
                res.status = 429;
                res.set_content(error_body("rate_limited", "too many failed auth attempts"),
                                "application/json");
                return httplib::Server::HandlerResponse::Handled;
            }
            res.status = 401;
            res.set_content(error_body("unauthorized", "missing or invalid API key"),
                            "application/json");
            return httplib::Server::HandlerResponse::Handled;
        }

        // Open (public) listener: read-only, plain per-caller limit.
        if (req.method != "GET" && req.method != "HEAD") {
            res.status = 405;
            res.set_header("Allow", "GET, HEAD");
            res.set_content(error_body("method_not_allowed", "the public listener is read-only"),
                            "application/json");
            return httplib::Server::HandlerResponse::Handled;
        }
        if (!limiter_.allow(caller_key(req))) {
            res.status = 429;
            res.set_content(error_body("rate_limited", "too many requests"), "application/json");
            return httplib::Server::HandlerResponse::Handled;
        }
        return httplib::Server::HandlerResponse::Unhandled;
    });
    server_.set_post_routing_handler(
        [](const httplib::Request&, httplib::Response&) { core::set_current_actor(""); });
}

HttpServer::~HttpServer() { stop(); }

void HttpServer::start() {
    auto logger = log::for_component("http-" + opts_.name);
    if (opts_.port == 0) {
        // Ephemeral port (tests): httplib reports the one it picked.
        const int bound = server_.bind_to_any_port(opts_.bind);
        if (bound < 0)
            throw std::runtime_error(opts_.name + " listener failed to bind " + opts_.bind +
                                     " (ephemeral port)");
        port_ = bound;
    } else {
        if (!server_.bind_to_port(opts_.bind, opts_.port))
            throw std::runtime_error(opts_.name + " listener failed to bind " + opts_.bind + ":" +
                                     std::to_string(opts_.port));
        port_ = opts_.port;
    }
    thread_ = std::thread([this, logger] {
        logger->info("listening on {}:{}", opts_.bind, port_);
        server_.listen_after_bind();
    });
    // Return once the accept loop runs, so callers (and tests) can rely on
    // the listener being up.
    server_.wait_until_ready();
}

void HttpServer::stop() {
    server_.stop();
    if (thread_.joinable()) thread_.join();
}

} // namespace relay::api
