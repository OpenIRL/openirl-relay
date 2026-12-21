// SPDX-License-Identifier: Elastic-2.0
// Enforcement surface. See LICENSING.md.
#include "license/verifier.hpp"

#include "build_info.hpp"
#include "util/time.hpp"

#include <nlohmann/json.hpp>
#include <sodium.h>

namespace relay::license {

using nlohmann::json;

Verifier::Verifier(std::vector<TrustedKey> trusted_keys) : keys_(std::move(trusted_keys)) {}

Verifier Verifier::from_build_info() {
    std::vector<TrustedKey> keys;
    for (const auto& k : build_info::kVendorKeys) {
        bool all_zero = true;
        for (auto b : k.key)
            if (b != 0) all_zero = false;
        if (all_zero) continue; // placeholder — never trust the zero key
        keys.push_back({std::string(k.kid), k.key});
    }
    return Verifier(std::move(keys));
}

std::optional<std::string> Verifier::verify_envelope(const std::string& envelope_json,
                                                     std::string* payload_out) const {
    json env = json::parse(envelope_json, nullptr, /*allow_exceptions=*/false);
    if (env.is_discarded() || !env.is_object()) return std::nullopt;
    if (!env.contains("payload") || !env.contains("sig")) return std::nullopt;
    if (!env["payload"].is_string() || !env["sig"].is_string()) return std::nullopt;
    // Read before the signature is checked: every field is untrusted here.
    std::string kid;
    if (env.contains("kid")) {
        if (!env["kid"].is_string()) return std::nullopt;
        kid = env["kid"].get<std::string>();
    }

    const auto payload = util::base64url_decode(env["payload"].get<std::string>());
    const auto sig = util::base64url_decode(env["sig"].get<std::string>());
    if (!payload || !sig || sig->size() != crypto_sign_BYTES) return std::nullopt;

    for (const auto& key : keys_) {
        if (!kid.empty() && key.kid != kid) continue;
        if (crypto_sign_verify_detached(sig->data(), payload->data(), payload->size(),
                                        key.key.data()) == 0) {
            // Verified: hand out the exact payload bytes.
            payload_out->assign(reinterpret_cast<const char*>(payload->data()),
                                payload->size());
            return key.kid;
        }
    }
    return std::nullopt;
}

namespace {

std::vector<std::string> string_array(const json& j, const char* field) {
    std::vector<std::string> out;
    if (!j.contains(field) || !j[field].is_array()) return out;
    for (const auto& e : j[field])
        if (e.is_string()) out.push_back(e.get<std::string>());
    return out;
}

std::optional<std::time_t> time_field(const json& j, const char* field) {
    if (!j.contains(field) || !j[field].is_string()) return std::nullopt;
    return util::parse_iso8601(j[field].get<std::string>());
}

} // namespace

std::variant<Credential, VerifyError> Verifier::verify_credential(
    const std::string& envelope_json, std::time_t now) const {
    std::string payload;
    if (!verify_envelope(envelope_json, &payload))
        return VerifyError{"bad-signature", "credential signature did not verify"};

    json p = json::parse(payload, nullptr, false);
    if (p.is_discarded() || !p.is_object())
        return VerifyError{"bad-payload", "credential payload is not a JSON object"};
    if (p.value("v", 0) != 1) return VerifyError{"bad-version", "unsupported schema version"};
    if (p.value("kind", "") != "credential")
        return VerifyError{"bad-kind", "expected kind=credential"};

    Credential c;
    c.license_id = p.value("license_id", "");
    c.customer = p.value("customer", "");
    c.edition = p.value("edition", "");
    c.entitlements = string_array(p, "entitlements");
    c.seat_cap = p.value("seat_cap", 0);
    if (c.license_id.empty()) return VerifyError{"bad-payload", "missing license_id"};

    const auto issued = time_field(p, "issued_at");
    const auto thru = time_field(p, "valid_thru");
    if (!issued || !thru) return VerifyError{"bad-payload", "missing/invalid timestamps"};
    c.issued_at = *issued;
    c.valid_thru = *thru;
    if (now > c.valid_thru)
        return VerifyError{"expired", "credential valid_thru has passed"};

    c.raw_envelope = envelope_json;
    return c;
}

std::variant<Lease, VerifyError> Verifier::verify_lease(const std::string& envelope_json,
                                                        const std::string& expect_license_id,
                                                        const std::string& expect_nonce,
                                                        std::time_t now) const {
    std::string payload;
    if (!verify_envelope(envelope_json, &payload))
        return VerifyError{"bad-signature", "lease signature did not verify"};

    json p = json::parse(payload, nullptr, false);
    if (p.is_discarded() || !p.is_object())
        return VerifyError{"bad-payload", "lease payload is not a JSON object"};
    if (p.value("v", 0) != 1) return VerifyError{"bad-version", "unsupported schema version"};
    if (p.value("kind", "") != "lease") return VerifyError{"bad-kind", "expected kind=lease"};

    Lease l;
    l.license_id = p.value("license_id", "");
    l.lease_id = p.value("lease_id", "");
    l.entitlements = string_array(p, "entitlements");
    l.nonce = p.value("nonce", "");

    if (l.license_id != expect_license_id)
        return VerifyError{"license-mismatch", "lease license_id does not match credential"};
    if (l.nonce != expect_nonce)
        return VerifyError{"nonce-mismatch", "lease nonce does not echo the request"};

    const auto issued = time_field(p, "issued_at");
    const auto expires = time_field(p, "expires_at");
    if (!issued || !expires) return VerifyError{"bad-payload", "missing/invalid timestamps"};
    l.issued_at = *issued;
    l.expires_at = *expires;
    if (now < l.issued_at - 300) // small skew allowance
        return VerifyError{"not-yet-valid", "lease issued_at is in the future"};
    if (now >= l.expires_at) return VerifyError{"expired", "lease has expired"};

    if (p.contains("plugin_keys") && p["plugin_keys"].is_object()) {
        for (const auto& [plugin_id, value] : p["plugin_keys"].items()) {
            if (!value.is_string()) continue;
            // Keys are delivered base64 (standard or url-safe).
            auto key = util::base64url_decode(value.get<std::string>());
            if (key) l.plugin_keys.emplace(plugin_id, std::move(*key));
        }
    }
    return l;
}

std::optional<std::string> Verifier::verify_denial(const std::string& envelope_json,
                                                   const std::string& expect_license_id) const {
    std::string payload;
    if (!verify_envelope(envelope_json, &payload)) return std::nullopt;
    json p = json::parse(payload, nullptr, false);
    if (p.is_discarded() || !p.is_object()) return std::nullopt;
    if (p.value("kind", "") != "denial") return std::nullopt;
    if (p.value("license_id", "") != expect_license_id) return std::nullopt;
    return p.value("reason", "denied");
}

} // namespace relay::license
