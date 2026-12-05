// SPDX-License-Identifier: Elastic-2.0
// Enforcement surface. See LICENSING.md.
#include "license/license_context.hpp"

namespace relay::license {

const std::set<std::string>& base_entitlements() {
    static const std::set<std::string> kBase{
        "openirl.ingest.srt",
        "openirl.ingest.srtla",
        "openirl.egress.srt",
    };
    return kBase;
}

LicenseContext::LicenseContext() {
    effective_ = base_entitlements();
}

bool LicenseContext::has(std::string_view entitlement) const {
    std::lock_guard lock(mutex_);
    return effective_.count(std::string(entitlement)) > 0;
}

std::string LicenseContext::edition() const {
    std::lock_guard lock(mutex_);
    return credential_ ? credential_->edition : "unlicensed";
}

std::vector<std::string> LicenseContext::entitlements() const {
    std::lock_guard lock(mutex_);
    return {effective_.begin(), effective_.end()};
}

std::map<std::string, util::Bytes> LicenseContext::plugin_keys() const {
    std::lock_guard lock(mutex_);
    return lease_ ? lease_->plugin_keys : std::map<std::string, util::Bytes>{};
}

std::optional<Credential> LicenseContext::credential() const {
    std::lock_guard lock(mutex_);
    return credential_;
}

std::string LicenseContext::credential_source() const {
    std::lock_guard lock(mutex_);
    return source_;
}

ActivationStatus LicenseContext::activation_status() const {
    std::lock_guard lock(mutex_);
    return status_;
}

void LicenseContext::set_credential(const Credential& c, const std::string& source) {
    std::lock_guard lock(mutex_);
    credential_ = c;
    source_ = source;
    status_.credential_present = true;
}

void LicenseContext::clear_credential() {
    std::lock_guard lock(mutex_);
    credential_.reset();
    source_.clear();
    lease_.reset();
    effective_ = base_entitlements();
    status_ = ActivationStatus{};
}

void LicenseContext::apply_lease(const Lease& lease, std::time_t next_renewal_at) {
    std::lock_guard lock(mutex_);
    lease_ = lease;
    // Effective = base set ∪ lease entitlements (the free protocols never
    // depend on a lease).
    effective_ = base_entitlements();
    effective_.insert(lease.entitlements.begin(), lease.entitlements.end());
    status_.activated = true;
    status_.last_error.clear();
    status_.last_success = std::time(nullptr);
    status_.lease_expires_at = lease.expires_at;
    status_.next_renewal_at = next_renewal_at;
}

void LicenseContext::drop_lease(const std::string& error) {
    std::lock_guard lock(mutex_);
    lease_.reset();
    effective_ = base_entitlements();
    status_.activated = false;
    status_.last_error = error;
    status_.lease_expires_at.reset();
    status_.next_renewal_at.reset();
}

} // namespace relay::license
