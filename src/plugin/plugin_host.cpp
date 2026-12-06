// SPDX-License-Identifier: Elastic-2.0
// Enforcement surface. See LICENSING.md.
#include "plugin/plugin_host.hpp"

#include "plugin/host_api.hpp"
#include "util/log.hpp"

#include <nlohmann/json.hpp>
#include <sodium.h>

#include <dlfcn.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/mman.h>
#endif

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace relay::plugin {

using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::optional<util::Bytes> read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string s = ss.str();
    return util::Bytes(s.begin(), s.end());
}

// Detached Ed25519 signature over the exact PLAINTEXT plugin bytes:
// base64url of the 64-byte signature, optional "kid:<id>"
// line for rotation.
struct SigFile {
    util::Bytes signature;
    std::string kid;
};

std::optional<SigFile> parse_sig(const util::Bytes& raw) {
    SigFile out;
    std::istringstream in(std::string(raw.begin(), raw.end()));
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty()) continue;
        if (line.rfind("kid:", 0) == 0) {
            out.kid = line.substr(4);
        } else if (out.signature.empty()) {
            auto sig = util::base64url_decode(line);
            if (!sig || sig->size() != crypto_sign_BYTES) return std::nullopt;
            out.signature = std::move(*sig);
        }
    }
    if (out.signature.empty()) return std::nullopt;
    return out;
}

} // namespace

util::Bytes aead_encrypt(const util::Bytes& plaintext, const util::Bytes& key) {
    if (key.size() != crypto_aead_xchacha20poly1305_ietf_KEYBYTES) return {};
    util::Bytes nonce = util::random_bytes(crypto_aead_xchacha20poly1305_ietf_NPUBBYTES);
    util::Bytes out(nonce);
    out.resize(nonce.size() + plaintext.size() + crypto_aead_xchacha20poly1305_ietf_ABYTES);
    unsigned long long clen = 0;
    crypto_aead_xchacha20poly1305_ietf_encrypt(out.data() + nonce.size(), &clen,
                                               plaintext.data(), plaintext.size(), nullptr, 0,
                                               nullptr, nonce.data(), key.data());
    out.resize(nonce.size() + static_cast<std::size_t>(clen));
    return out;
}

std::optional<util::Bytes> aead_decrypt(const util::Bytes& blob, const util::Bytes& key) {
    constexpr std::size_t kNonce = crypto_aead_xchacha20poly1305_ietf_NPUBBYTES;
    if (key.size() != crypto_aead_xchacha20poly1305_ietf_KEYBYTES) return std::nullopt;
    if (blob.size() < kNonce + crypto_aead_xchacha20poly1305_ietf_ABYTES) return std::nullopt;
    util::Bytes out(blob.size() - kNonce - crypto_aead_xchacha20poly1305_ietf_ABYTES);
    unsigned long long mlen = 0;
    if (crypto_aead_xchacha20poly1305_ietf_decrypt(out.data(), &mlen, nullptr,
                                                   blob.data() + kNonce, blob.size() - kNonce,
                                                   nullptr, 0, blob.data(),
                                                   key.data()) != 0)
        return std::nullopt; // bad key / auth-tag mismatch
    out.resize(static_cast<std::size_t>(mlen));
    return out;
}

PluginHost::PluginHost(std::vector<license::TrustedKey> trusted_keys,
                       std::shared_ptr<license::LicenseContext> license,
                       const RelayHostApi* host_api)
    : keys_(std::move(trusted_keys)), license_(std::move(license)), host_api_(host_api) {}

PluginHost::~PluginHost() { unload_all(); }

std::optional<Descriptor> PluginHost::parse_descriptor(const std::string& json_text,
                                                       const std::string& path) {
    json j = json::parse(json_text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return std::nullopt;
    Descriptor d;
    d.id = j.value("id", "");
    d.key_id = j.value("key_id", d.id); // default: keyed by plugin id
    d.abi_version = j.value("abi_version", 0u);
    d.blob_file = j.value("blob", "");
    d.sig_file = j.value("sig", "");
    d.path = path;
    if (j.contains("required_entitlements") && j["required_entitlements"].is_array())
        for (const auto& e : j["required_entitlements"])
            if (e.is_string()) d.required_entitlements.push_back(e.get<std::string>());
    if (d.id.empty() || d.blob_file.empty() || d.sig_file.empty()) return std::nullopt;
    if (d.required_entitlements.empty()) return std::nullopt; // paid plugins only
    return d;
}

bool PluginHost::entitled(const Descriptor& d) const {
    for (const auto& e : d.required_entitlements)
        if (!license_->has(e)) return false;
    return true;
}

bool PluginHost::load_one(const Descriptor& d) {
    auto logger = log::for_component("plugin");

    // 1. Entitlement gate FIRST — no key, no decrypt.
    if (!entitled(d)) {
        logger->debug("plugin {} requires entitlement(s) not licensed — skipped (never decrypted)",
                      d.id);
        return false;
    }
    const auto plugin_keys = license_->plugin_keys();
    const auto key_it = plugin_keys.find(d.key_id);
    if (key_it == plugin_keys.end()) {
        logger->debug("plugin {}: lease carries no decryption key '{}' — skipped", d.id,
                      d.key_id);
        return false;
    }

    // ABI precheck from the descriptor (cheap reject before any crypto work).
    if (d.abi_version != RELAY_ABI_VERSION) {
        logger->warn("plugin {}: descriptor ABI v{} incompatible with host v{} — skipped",
                     d.id, d.abi_version, RELAY_ABI_VERSION);
        return false;
    }

    const fs::path base = fs::path(d.path).parent_path();
    const auto blob = read_file(base / d.blob_file);
    const auto sig_raw = read_file(base / d.sig_file);
    if (!blob || !sig_raw) {
        logger->warn("plugin {}: blob or signature file missing — skipped", d.id);
        return false;
    }

    // 2. Decrypt with the key from the lease.
    const auto plaintext = aead_decrypt(*blob, key_it->second);
    if (!plaintext) {
        logger->warn("plugin {}: decryption failed (bad key / tampered blob) — skipped", d.id);
        return false;
    }

    // 3. Verify the detached signature over the decrypted .so.
    const auto sig = parse_sig(*sig_raw);
    if (!sig) {
        logger->warn("plugin {}: malformed signature file — skipped", d.id);
        return false;
    }
    bool sig_ok = false;
    for (const auto& key : keys_) {
        if (!sig->kid.empty() && key.kid != sig->kid) continue;
        if (crypto_sign_verify_detached(sig->signature.data(), plaintext->data(),
                                        plaintext->size(), key.key.data()) == 0) {
            sig_ok = true;
            break;
        }
    }
    if (!sig_ok) {
        logger->warn("plugin {}: signature invalid — skipped", d.id);
        return false;
    }

    // 4. dlopen the decrypted library — via memfd so the plaintext .so never
    // touches disk.
    void* handle = nullptr;
#ifdef __linux__
    const int memfd = memfd_create(d.id.c_str(), MFD_CLOEXEC);
    if (memfd < 0) {
        logger->warn("plugin {}: memfd_create failed — skipped", d.id);
        return false;
    }
    std::size_t written = 0;
    while (written < plaintext->size()) {
        const ssize_t n =
            write(memfd, plaintext->data() + written, plaintext->size() - written);
        if (n <= 0) break;
        written += static_cast<std::size_t>(n);
    }
    if (written == plaintext->size()) {
        const std::string fd_path = "/proc/self/fd/" + std::to_string(memfd);
        handle = dlopen(fd_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    }
    close(memfd); // dlopen holds its own reference
#else
    (void)handle;
    logger->warn("plugin {}: in-memory plugin loading requires Linux — skipped", d.id);
    return false;
#endif
    if (!handle) {
        logger->warn("plugin {}: dlopen failed: {}", d.id, dlerror());
        return false;
    }

    // 5. Resolve the single entry symbol, check the ABI + manifest.
    auto entry = reinterpret_cast<relay_plugin_entry_fn>(dlsym(handle, "relay_plugin_entry"));
    if (!entry) {
        logger->warn("plugin {}: missing relay_plugin_entry — skipped", d.id);
        dlclose(handle);
        return false;
    }
    const RelayPluginManifest* manifest = entry(RELAY_ABI_VERSION);
    if (!manifest || manifest->abi_version != RELAY_ABI_VERSION) {
        logger->warn("plugin {}: ABI mismatch (host v{}) — skipped", d.id, RELAY_ABI_VERSION);
        dlclose(handle);
        return false;
    }
    if (!manifest->id || d.id != manifest->id) {
        logger->warn("plugin {}: manifest id '{}' contradicts descriptor — skipped", d.id,
                     manifest->id ? manifest->id : "(null)");
        dlclose(handle);
        return false;
    }
    // Reject a lying descriptor: the manifest's entitlements must match.
    std::vector<std::string> manifest_ents;
    if (manifest->required_entitlements)
        for (const char** e = manifest->required_entitlements; *e; ++e)
            manifest_ents.emplace_back(*e);
    if (manifest_ents != d.required_entitlements) {
        logger->warn("plugin {}: descriptor/manifest entitlement mismatch — skipped", d.id);
        dlclose(handle);
        return false;
    }

    // 6. init — the plugin registers its adapters through the host API. The
    // scope tells the bridge whose init this is (routes mount under that id).
    std::shared_ptr<void> library(handle, [](void* h) { dlclose(h); });
    bool inited = false;
    if (manifest->init) {
        const PluginInitScope scope(manifest->id, library);
        inited = manifest->init(host_api_) == 0;
    }
    if (!inited) {
        logger->warn("plugin {}: init failed — unloaded", d.id);
        // init may have registered something before it failed.
        if (unload_hook_) unload_hook_(manifest->id);
        return false;
    }

    LoadedPlugin p;
    p.id = manifest->id;
    p.name = manifest->name ? manifest->name : "";
    p.version = manifest->version ? manifest->version : "";
    p.required_entitlements = d.required_entitlements;
    p.library = std::move(library);
    p.manifest = manifest;
    logger->debug("plugin {} v{} loaded", p.id, p.version);
    {
        std::lock_guard lock(mutex_);
        loaded_.push_back(std::move(p));
    }
    return true;
}

void PluginHost::scan_and_load(const std::string& dir, const std::vector<std::string>& allow) {
    std::lock_guard serialize(scan_mutex_);
    scan_and_load_serialized(dir, allow);
}

void PluginHost::scan_and_load_serialized(const std::string& dir,
                                          const std::vector<std::string>& allow) {
    auto logger = log::for_component("plugin");
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) {
        logger->debug("plugin dir '{}' not present — nothing to load", dir);
        return;
    }

    std::size_t total = 0;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
        ++total;
        const auto raw = read_file(entry.path());
        if (!raw) continue;
        auto d = parse_descriptor(std::string(raw->begin(), raw->end()), entry.path().string());
        if (!d) {
            logger->warn("invalid plugin descriptor {} — skipped", entry.path().string());
            continue;
        }
        const auto& desc = *d;
        if (!allow.empty() &&
            std::find(allow.begin(), allow.end(), desc.id) == allow.end()) {
            logger->debug("plugin {} not in the allow-list — skipped", desc.id);
            continue;
        }
        {
            std::lock_guard lock(mutex_);
            bool already = false;
            for (const auto& p : loaded_)
                if (p.id == desc.id) already = true;
            if (already) continue;
        }
        load_one(desc);
    }

    std::size_t loaded = 0;
    {
        std::lock_guard lock(mutex_);
        loaded = loaded_.size();
    }
    if (loaded > 0)
        logger->info("plugins: {} of {} loaded from {}", loaded, total, dir);
    else
        logger->debug("plugins: {} of {} loaded from {}", loaded, total, dir);
}

void PluginHost::reconcile(const std::string& dir, const std::vector<std::string>& allow) {
    std::lock_guard serialize(scan_mutex_);
    // Unload plugins whose entitlements lapsed...
    std::vector<LoadedPlugin> lapsed;
    {
        std::lock_guard lock(mutex_);
        for (auto it = loaded_.begin(); it != loaded_.end();) {
            bool ok = true;
            for (const auto& e : it->required_entitlements)
                if (!license_->has(e)) ok = false;
            if (!ok) {
                lapsed.push_back(*it);
                it = loaded_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& p : lapsed) unload_locked(p);
    // ...then pick up newly entitled ones.
    scan_and_load_serialized(dir, allow);
}

void PluginHost::unload_locked(LoadedPlugin& p) {
    log::for_component("plugin")->info("plugin {} unloaded", p.id);
    if (unload_hook_) unload_hook_(p.id);
    if (p.manifest && p.manifest->shutdown) p.manifest->shutdown();
    p.manifest = nullptr;
    p.library.reset();
}

void PluginHost::set_unload_hook(std::function<void(const std::string&)> hook) {
    unload_hook_ = std::move(hook);
}

void PluginHost::unload_all() {
    std::lock_guard serialize(scan_mutex_);
    std::vector<LoadedPlugin> plugins;
    {
        std::lock_guard lock(mutex_);
        plugins.swap(loaded_);
    }
    for (auto& p : plugins) unload_locked(p);
}

std::vector<LoadedPlugin> PluginHost::loaded() const {
    std::lock_guard lock(mutex_);
    return loaded_;
}

} // namespace relay::plugin
