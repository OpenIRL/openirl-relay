// SPDX-License-Identifier: Elastic-2.0
// Enforcement surface: the entitlement gate and the plugin
// signature check in this file must not be modified or removed to defeat the
// license checks. See LICENSING.md.
//
// Plugin host: discovery, entitlement gate, AEAD decrypt into
// an in-memory fd, Ed25519 signature verify, dlopen, ABI check, init.
// Order matters: entitlement (key) → decrypt → signature → ABI → init.
#pragma once

#include "license/license_context.hpp"
#include "license/verifier.hpp"
#include "plugin/relay_plugin_abi.h"

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace relay::plugin {

// The small cleartext descriptor shipped next to each encrypted blob:
// <name>.json with { "id", "required_entitlements", "key_id",
// "abi_version", "blob", "sig" } — enough to decide entitlement and pick the
// decryption key WITHOUT decrypting.
struct Descriptor {
    std::string id;
    std::vector<std::string> required_entitlements;
    std::string key_id;      // which per-plugin key decrypts the blob
    std::uint32_t abi_version = 0;
    std::string blob_file;   // encrypted plugin, relative to the descriptor
    std::string sig_file;    // detached signature over the PLAINTEXT .so
    std::string path;        // descriptor path (for logs)
};

struct LoadedPlugin {
    std::string id;
    std::string name;
    std::string version;
    std::vector<std::string> required_entitlements;
    // dlclose runs when the last reference (here or in a wrapper) is gone.
    std::shared_ptr<void> library;
    const RelayPluginManifest* manifest = nullptr;
};

class PluginHost {
public:
    PluginHost(std::vector<license::TrustedKey> trusted_keys,
               std::shared_ptr<license::LicenseContext> license,
               const RelayHostApi* host_api);
    ~PluginHost();

    // Scan `dir` for *.json descriptors and run the load sequence on each.
    // `allow`: optional explicit allow-list of plugin ids (config).
    // scan_and_load, reconcile and unload_all run one at a time: at start the
    // activation thread reconciles while the main thread still scans, and
    // both must not load the same plugin.
    void scan_and_load(const std::string& dir, const std::vector<std::string>& allow);

    // Re-evaluate after a lease change: unload plugins whose entitlement
    // lapsed, load newly entitled ones.
    void reconcile(const std::string& dir, const std::vector<std::string>& allow);

    void unload_all();

    // Called with a plugin's id before it is shut down and its library is
    // released; the hook drops everything the plugin registered.
    void set_unload_hook(std::function<void(const std::string&)> hook);

    std::vector<LoadedPlugin> loaded() const;

    // Exposed for tests: run the full load pipeline on one descriptor.
    bool load_one(const Descriptor& d);

    static std::optional<Descriptor> parse_descriptor(const std::string& json_text,
                                                      const std::string& path);

private:
    bool entitled(const Descriptor& d) const;
    void unload_locked(LoadedPlugin& p);
    void scan_and_load_serialized(const std::string& dir, const std::vector<std::string>& allow);

    std::vector<license::TrustedKey> keys_;
    std::shared_ptr<license::LicenseContext> license_;
    const RelayHostApi* host_api_;

    std::mutex scan_mutex_; // serializes scan_and_load / reconcile / unload_all
    mutable std::mutex mutex_;
    std::vector<LoadedPlugin> loaded_;
    std::function<void(const std::string&)> unload_hook_;
};

// AEAD helpers (XChaCha20-Poly1305; key 32 bytes). Used by the host and by
// the test-signing tooling so the formats always match.
util::Bytes aead_encrypt(const util::Bytes& plaintext, const util::Bytes& key);
std::optional<util::Bytes> aead_decrypt(const util::Bytes& blob, const util::Bytes& key);

} // namespace relay::plugin
