// SPDX-License-Identifier: Elastic-2.0
// Enforcement surface. See LICENSING.md.
#include "license/activation.hpp"

#include "build_info.hpp"
#include "util/bytes.hpp"
#include "util/log.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>

namespace relay::license {

using nlohmann::json;

namespace {

// Split "https://host[:port]/path" into base + path for httplib.
bool split_url(const std::string& url, std::string* base, std::string* path) {
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) return false;
    const auto path_start = url.find('/', scheme_end + 3);
    if (path_start == std::string::npos) {
        *base = url;
        *path = "/";
    } else {
        *base = url.substr(0, path_start);
        *path = url.substr(path_start);
    }
    return true;
}

class HttpTransport : public ActivationTransport {
public:
    std::optional<Response> post(const std::string& url, const std::string& body) override {
        std::string base, path;
        if (!split_url(url, &base, &path)) return std::nullopt;
        httplib::Client cli(base);
        cli.set_connection_timeout(10);
        cli.set_read_timeout(20);
        cli.enable_server_certificate_verification(true);
        auto res = cli.Post(path, body, "application/json");
        if (!res) return std::nullopt;
        return Response{res->status, res->body};
    }
};

} // namespace

std::unique_ptr<ActivationTransport> make_http_transport() {
    return std::make_unique<HttpTransport>();
}

std::string detect_private_ip() {
    // UDP "connect" to a public address: no packet is sent; the kernel picks
    // the outbound interface, whose address we read back.
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return "";
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    inet_pton(AF_INET, "1.1.1.1", &dst.sin_addr);
    std::string out;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) == 0) {
        sockaddr_in local{};
        socklen_t len = sizeof(local);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            char buf[INET_ADDRSTRLEN] = {0};
            inet_ntop(AF_INET, &local.sin_addr, buf, sizeof(buf));
            out = buf;
        }
    }
    ::close(fd);
    return out;
}

ActivationManager::ActivationManager(Verifier verifier,
                                     std::shared_ptr<LicenseContext> context,
                                     std::unique_ptr<ActivationTransport> transport,
                                     std::function<void()> on_entitlements_changed)
    : verifier_(std::move(verifier)),
      context_(std::move(context)),
      transport_(std::move(transport)),
      on_change_(std::move(on_entitlements_changed)) {}

ActivationManager::~ActivationManager() { stop(); }

void ActivationManager::start(const std::string& credential_envelope,
                              const std::string& source) {
    auto logger = log::for_component("license");
    if (credential_envelope.empty()) {
        logger->info("no credential configured — running the free base (no activation)");
        if (first_attempt_) first_attempt_();
        return;
    }

    std::variant<Credential, VerifyError> result = VerifyError{"malformed", ""};
    try {
        result = verifier_.verify_credential(credential_envelope, std::time(nullptr));
    } catch (const std::exception& e) {
        result = VerifyError{"malformed", e.what()};
    }
    if (auto* err = std::get_if<VerifyError>(&result)) {
        // A malformed credential never crashes the relay — free base + log.
        logger->error("credential rejected ({}): {} — running the free base", err->reason,
                      err->detail);
        context_->drop_lease(err->reason == "expired" ? "expired" : "invalid_credential");
        if (first_attempt_) first_attempt_();
        return;
    }
    credential_ = std::get<Credential>(result);
    context_->set_credential(*credential_, source);
    logger->info("credential '{}' for '{}' (edition {}, seats {}) — activating online",
                 credential_->license_id, credential_->customer, credential_->edition,
                 credential_->seat_cap);

    stopping_ = false;
    thread_ = std::thread([this] { run_loop(); });
}

void ActivationManager::stop() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

bool ActivationManager::activate_once() {
    if (!credential_) return false;
    auto logger = log::for_component("license");

    // Refuse leases past the contract term.
    const std::time_t now = std::time(nullptr);
    if (now > credential_->valid_thru) {
        context_->drop_lease("expired");
        return false;
    }

    const std::string nonce = util::to_hex(util::random_bytes(16));
    json req{
        {"license_id", credential_->license_id},
        {"private_ip", detect_private_ip()},
        {"version", std::string(build_info::kVersion)},
        {"requested_entitlements", credential_->entitlements},
        {"fresh_nonce", nonce},
        // The credential authenticates the request.
        {"credential", credential_->raw_envelope},
    };

    // The endpoint is baked into the relay at build time (build_info) — one
    // vendor-hosted endpoint for every relay, deliberately no runtime override
    // (that would be a swap vector).
    auto response =
        transport_->post(std::string(build_info::kActivationUrl), req.dump());
    if (!response) {
        logger->warn("activation endpoint unreachable");
        return false;
    }

    auto lease_result =
        verifier_.verify_lease(response->body, credential_->license_id, nonce, now);
    if (auto* err = std::get_if<VerifyError>(&lease_result)) {
        if (auto denial = verifier_.verify_denial(response->body, credential_->license_id)) {
            logger->warn("activation denied: {}", *denial);
            context_->drop_lease(*denial);
            if (on_change_) on_change_();
            return false;
        }
        logger->warn("lease rejected ({}): {}", err->reason, err->detail);
        return false;
    }

    const Lease& lease = std::get<Lease>(lease_result);
    const auto ttl = std::chrono::seconds(std::max<std::time_t>(60, lease.expires_at - now));
    const auto mono_now = util::mono_now();
    {
        std::lock_guard lock(mutex_);
        lease_dead_at_ = mono_now + ttl;
        renew_at_ = mono_now + ttl / 2; // ~half the TTL
    }
    context_->apply_lease(lease, now + std::chrono::duration_cast<std::chrono::seconds>(ttl).count() / 2);
    logger->info("lease '{}' active: {} entitlement(s), expires {}", lease.lease_id,
                 lease.entitlements.size(), util::iso8601_from_time(lease.expires_at));
    if (on_change_) on_change_();
    return true;
}

bool ActivationManager::try_activate() {
    // A response the verifier does not expect must not end the relay: it
    // counts as a failed attempt, retried with backoff like any other.
    try {
        return activate_once();
    } catch (const std::exception& e) {
        log::for_component("license")->warn("activation attempt failed: {}", e.what());
        return false;
    }
}

void ActivationManager::run_loop() {
    auto logger = log::for_component("license");
    std::chrono::seconds backoff(15);
    constexpr std::chrono::seconds kMaxBackoff(300);

    bool had_lease = try_activate();
    if (!had_lease && context_->activation_status().last_error.empty())
        context_->drop_lease("unreachable");
    if (first_attempt_) first_attempt_();

    std::unique_lock lock(mutex_);
    while (!stopping_) {
        // Next wake-up: renewal when leased, else retry backoff — always on
        // the monotonic clock.
        auto wake = util::mono_now() + backoff;
        if (renew_at_) wake = *renew_at_;
        cv_.wait_until(lock, wake, [this] { return stopping_; });
        if (stopping_) break;

        const auto now = util::mono_now();
        const bool lease_expired = lease_dead_at_ && now >= *lease_dead_at_;
        lock.unlock();

        if (lease_expired) {
            // Graceful degrade: premium lapses, the free base keeps running.
            logger->warn("lease expired without renewal — premium entitlements lapse");
            {
                std::lock_guard inner(mutex_);
                lease_dead_at_.reset();
                renew_at_.reset();
            }
            context_->drop_lease("unreachable");
            if (on_change_) on_change_();
        }

        if (try_activate()) {
            backoff = std::chrono::seconds(15);
        } else {
            backoff = std::min(backoff * 2, kMaxBackoff);
            std::lock_guard inner(mutex_);
            if (renew_at_) *renew_at_ = util::mono_now() + backoff; // retry before expiry
        }
        lock.lock();
    }
}

} // namespace relay::license
