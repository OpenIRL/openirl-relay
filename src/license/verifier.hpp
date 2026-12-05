// SPDX-License-Identifier: Elastic-2.0
// Enforcement surface: source-visible, not modifiable to
// circumvent the license checks. See LICENSING.md.
//
// Ed25519 credential + lease verification. Verification
// always operates on the exact payload bytes — never re-serialized.
#pragma once

#include "util/bytes.hpp"

#include <array>
#include <cstdint>
#include <ctime>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace relay::license {

struct TrustedKey {
    std::string kid;
    std::array<std::uint8_t, 32> key;
};

struct Credential {
    std::string license_id;
    std::string customer;      // display only
    std::string edition;       // informational preset name
    std::vector<std::string> entitlements; // the full purchased set
    int seat_cap = 0;
    std::time_t issued_at = 0;
    std::time_t valid_thru = 0;
    std::string raw_envelope;  // as loaded (sent to the activation endpoint)
};

struct Lease {
    std::string license_id;
    std::string lease_id;
    std::vector<std::string> entitlements;             // granted this session
    std::map<std::string, util::Bytes> plugin_keys;    // per-plugin AEAD keys
    std::string nonce;
    std::time_t issued_at = 0;
    std::time_t expires_at = 0;
};

struct VerifyError {
    std::string reason; // stable, log-friendly ("bad-signature", "expired", ...)
    std::string detail;
};

class Verifier {
public:
    explicit Verifier(std::vector<TrustedKey> trusted_keys);

    // Trusted keys from build_info (all-zero placeholder keys are skipped).
    static Verifier from_build_info();

    // Parse + verify a credential envelope. Checks: envelope shape, signature
    // by `kid`, kind == "credential", valid_thru not passed.
    std::variant<Credential, VerifyError> verify_credential(const std::string& envelope_json,
                                                            std::time_t now) const;

    // Parse + verify a lease envelope. Checks: signature, kind == "lease",
    // license_id match, nonce echo, now within [issued_at, expires_at].
    std::variant<Lease, VerifyError> verify_lease(const std::string& envelope_json,
                                                  const std::string& expect_license_id,
                                                  const std::string& expect_nonce,
                                                  std::time_t now) const;

    // A signed denial: kind == "denial". Returns its
    // `reason` ("over_seat_cap" | "revoked" | "expired" | ...), or nullopt if
    // the envelope is not a validly signed denial for this license.
    std::optional<std::string> verify_denial(const std::string& envelope_json,
                                             const std::string& expect_license_id) const;

private:
    // nullopt when the signature does not verify against any trusted key.
    std::optional<std::string> verify_envelope(const std::string& envelope_json,
                                               std::string* payload_out) const;

    std::vector<TrustedKey> keys_;
};

} // namespace relay::license
