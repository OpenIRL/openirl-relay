// SPDX-License-Identifier: Elastic-2.0
// Enforcement surface. See LICENSING.md.
//
// LicenseContext: a single, thread-safe, read-mostly object
// every subsystem consults. Entitlements come from the CURRENT VALID LEASE —
// never from the static credential. No quotas; the base is unlimited.
#pragma once

#include "license/verifier.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace relay::license {

// The base set: what the free, unlicensed relay may always do.
const std::set<std::string>& base_entitlements();

struct ActivationStatus {
    bool credential_present = false;
    bool activated = false;              // a valid lease is currently held
    std::string last_error;              // "" | over_seat_cap|unreachable|revoked|expired|...
    std::optional<std::time_t> last_success;
    std::optional<std::time_t> lease_expires_at;
    std::optional<std::time_t> next_renewal_at;
};

class LicenseContext {
public:
    LicenseContext(); // free base: base entitlements, no credential

    // --- the entitlement gate ---
    bool has(std::string_view entitlement) const;

    std::string edition() const;    // "unlicensed" when no credential
    std::vector<std::string> entitlements() const; // effective set
    std::map<std::string, util::Bytes> plugin_keys() const; // from the lease

    // Metadata for /api/v1/license.
    std::optional<Credential> credential() const;
    std::string credential_source() const; // "file" | "env" | ""
    ActivationStatus activation_status() const;

    // --- atomically rebuilt by the activation manager ---
    void set_credential(const Credential& c, const std::string& source);
    void clear_credential();
    void apply_lease(const Lease& lease, std::time_t next_renewal_at);
    // Lease lapsed / activation denied: drop back to the base set.
    void drop_lease(const std::string& error);

private:
    mutable std::mutex mutex_;
    std::optional<Credential> credential_;
    std::string source_;
    std::optional<Lease> lease_;
    std::set<std::string> effective_; // base set or lease entitlements
    ActivationStatus status_;
};

} // namespace relay::license
