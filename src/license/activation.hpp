// SPDX-License-Identifier: Elastic-2.0
// Enforcement surface. See LICENSING.md.
//
// Online activation client: fetch a short-lived lease from the
// vendor endpoint baked into the relay (build_info::kActivationUrl) at start,
// renew at ~half the lease TTL on the MONOTONIC clock, degrade gracefully to
// the free base on lapse. The free base (no credential) never contacts any
// server.
#pragma once

#include "license/license_context.hpp"
#include "license/verifier.hpp"
#include "util/time.hpp"

#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <variant>

namespace relay::license {

// Transport for the activation POST — virtual so tests inject a fake server.
class ActivationTransport {
public:
    virtual ~ActivationTransport() = default;
    struct Response {
        int status = 0;
        std::string body;
    };
    // TLS POST of `body_json` to `url`; nullopt on network failure.
    virtual std::optional<Response> post(const std::string& url,
                                         const std::string& body_json) = 0;
};

std::unique_ptr<ActivationTransport> make_http_transport();

// Best-effort local (private) IP as seen on the default route; reported to
// the activation endpoint as a NAT-disambiguation hint.
std::string detect_private_ip();

class ActivationManager {
public:
    // `on_entitlements_changed` fires after every lease apply/drop so the
    // plugin host can (un)load plugins.
    ActivationManager(Verifier verifier, std::shared_ptr<LicenseContext> context,
                      std::unique_ptr<ActivationTransport> transport,
                      std::function<void()> on_entitlements_changed);
    ~ActivationManager();

    // Called once per start(): after the first activation attempt (and the
    // entitlement change it caused) has finished, or right away when there is
    // no valid credential to activate. Set before start().
    void set_first_attempt_hook(std::function<void()> hook) { first_attempt_ = std::move(hook); }

    // Load the credential (envelope JSON) and start the background loop.
    // Without a credential this is a no-op — the free base stays offline.
    void start(const std::string& credential_envelope, const std::string& source);
    void stop();

    // One synchronous activation attempt (also used by the loop and tests).
    // Returns true when a lease was applied.
    bool activate_once();
    // activate_once(), with any exception counted as a failed attempt.
    bool try_activate();

private:
    void run_loop();

    Verifier verifier_;
    std::shared_ptr<LicenseContext> context_;
    std::unique_ptr<ActivationTransport> transport_;
    std::function<void()> on_change_;
    std::function<void()> first_attempt_;

    std::optional<Credential> credential_;

    std::mutex mutex_;
    std::condition_variable cv_;
    bool stopping_ = false;
    std::thread thread_;

    // Monotonic deadlines (a wall-clock rollback cannot extend a lease).
    std::optional<util::MonoTime> lease_dead_at_;
    std::optional<util::MonoTime> renew_at_;
};

} // namespace relay::license
