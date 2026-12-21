// Shared test helpers: throwaway Ed25519 key pair, envelope signing, an
// in-memory Storage fake. Tests never need the real vendor key.
#pragma once

#include "ids/storage.hpp"
#include "license/verifier.hpp"
#include "util/bytes.hpp"
#include "util/time.hpp"

#include <nlohmann/json.hpp>
#include <sodium.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace relay::test {

// Polls `pred` until it holds or `timeout` passes; for background ticks.
inline bool wait_until(const std::function<bool()>& pred,
                       std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return true;
}

// One MPEG-TS packet that starts a video PES with this PTS (90 kHz).
inline std::shared_ptr<const std::vector<std::uint8_t>> ts_payload(std::int64_t pts) {
    const auto bits = [pts](int shift, int mask) {
        return static_cast<std::uint8_t>((pts >> shift) & mask);
    };
    std::vector<std::uint8_t> p = {
        0x47, 0x41, 0x00, 0x10,                         // PID 0x100, start, payload only
        0x00, 0x00, 0x01, 0xE0, 0x00, 0x00, 0x80, 0x80, // PES header with a PTS
        0x05,
        static_cast<std::uint8_t>(0x21 | (bits(30, 0x07) << 1)),
        bits(22, 0xFF),
        static_cast<std::uint8_t>(0x01 | (bits(15, 0x7F) << 1)),
        bits(7, 0xFF),
        static_cast<std::uint8_t>(0x01 | (bits(0, 0x7F) << 1)),
    };
    p.resize(188, 0xFF);
    return std::make_shared<const std::vector<std::uint8_t>>(std::move(p));
}

struct TestKeyPair {
    std::array<std::uint8_t, crypto_sign_PUBLICKEYBYTES> pub{};
    std::array<std::uint8_t, crypto_sign_SECRETKEYBYTES> sec{};
    std::string kid = "test-v1";

    TestKeyPair() { crypto_sign_keypair(pub.data(), sec.data()); }

    license::TrustedKey trusted() const {
        license::TrustedKey k;
        k.kid = kid;
        std::copy(pub.begin(), pub.end(), k.key.begin());
        return k;
    }

    util::Bytes sign(const util::Bytes& payload) const {
        util::Bytes sig(crypto_sign_BYTES);
        crypto_sign_detached(sig.data(), nullptr, payload.data(), payload.size(), sec.data());
        return sig;
    }

    // Detached-signature envelope over canonical payload bytes.
    std::string envelope(const nlohmann::json& payload) const {
        const std::string bytes = payload.dump();
        const util::Bytes raw(bytes.begin(), bytes.end());
        return nlohmann::json{{"payload", util::base64url_encode(raw)},
                              {"sig", util::base64url_encode(sign(raw))},
                              {"kid", kid}}
            .dump();
    }
};

inline nlohmann::json credential_payload(const std::string& license_id,
                                         const std::vector<std::string>& entitlements,
                                         std::time_t now) {
    return nlohmann::json{
        {"v", 1},
        {"kind", "credential"},
        {"license_id", license_id},
        {"customer", "Acme GmbH"},
        {"edition", "video-production"},
        {"entitlements", entitlements},
        {"seat_cap", 3},
        {"issued_at", util::iso8601_from_time(now - 3600)},
        {"valid_thru", util::iso8601_from_time(now + 86400)},
    };
}

inline nlohmann::json lease_payload(const std::string& license_id, const std::string& nonce,
                                    const std::vector<std::string>& entitlements,
                                    std::time_t now,
                                    const std::map<std::string, util::Bytes>& plugin_keys = {}) {
    nlohmann::json keys = nlohmann::json::object();
    for (const auto& [id, key] : plugin_keys) keys[id] = util::base64url_encode(key);
    return nlohmann::json{
        {"v", 1},
        {"kind", "lease"},
        {"license_id", license_id},
        {"lease_id", "lease-1"},
        {"entitlements", entitlements},
        {"plugin_keys", std::move(keys)},
        {"nonce", nonce},
        {"issued_at", util::iso8601_from_time(now - 10)},
        {"expires_at", util::iso8601_from_time(now + 6 * 3600)},
    };
}

// In-memory Storage fake.
class FakeStorage : public ids::Storage {
public:
    bool fail_writes = false; // simulates a full disk / read-only database

    std::vector<ids::StreamMappingRow> load_mappings() override { return mappings_; }

    bool insert_mapping(const ids::StreamMappingRow& row, std::int64_t* id_out,
                        std::vector<std::int64_t>* key_ids_out = nullptr) override {
        for (const auto& m : mappings_) {
            if (m.ingest_key == row.ingest_key) return false;
            for (const auto& e : m.egress_keys)
                for (const auto& n : row.egress_keys)
                    if (e == n) return false;
        }
        auto copy = row;
        copy.id = next_id_++;
        copy.egress_key_ids.clear();
        for (std::size_t i = 0; i < copy.egress_keys.size(); ++i)
            copy.egress_key_ids.push_back(next_key_id_++);
        if (id_out) *id_out = copy.id;
        if (key_ids_out) *key_ids_out = copy.egress_key_ids;
        mappings_.push_back(std::move(copy));
        return true;
    }

    // Like SQLite: a key that stays keeps its id; ids are never reused.
    bool update_mapping(const ids::StreamMappingRow& row,
                        std::vector<std::int64_t>* key_ids_out = nullptr) override {
        for (auto& m : mappings_) {
            if (m.ingest_key == row.ingest_key) {
                std::vector<std::int64_t> ids;
                for (const auto& key : row.egress_keys) {
                    const auto it = std::find(m.egress_keys.begin(), m.egress_keys.end(), key);
                    ids.push_back(it == m.egress_keys.end()
                                      ? next_key_id_++
                                      : m.egress_key_ids[static_cast<std::size_t>(
                                            it - m.egress_keys.begin())]);
                }
                m.name = row.name;
                m.egress_keys = row.egress_keys;
                m.egress_key_ids = ids;
                if (key_ids_out) *key_ids_out = std::move(ids);
                return true;
            }
        }
        return false;
    }

    bool delete_mapping(const std::string& ingest_key) override {
        const auto before = mappings_.size();
        std::erase_if(mappings_,
                      [&](const ids::StreamMappingRow& m) { return m.ingest_key == ingest_key; });
        return mappings_.size() != before;
    }

    std::vector<ids::ApiKeyRow> load_api_keys() override { return api_keys_; }

    bool insert_api_key(const ids::ApiKeyRow& row, std::int64_t* id_out) override {
        if (fail_writes) return false;
        auto copy = row;
        copy.id = next_id_++;
        if (id_out) *id_out = copy.id;
        api_keys_.push_back(std::move(copy));
        return true;
    }

    bool delete_api_key(std::int64_t id) override {
        const auto before = api_keys_.size();
        std::erase_if(api_keys_, [&](const ids::ApiKeyRow& k) { return k.id == id; });
        return api_keys_.size() != before;
    }

    void touch_api_key(std::int64_t id, const std::string& used_at) override {
        for (auto& k : api_keys_)
            if (k.id == id) k.last_used_at = used_at;
    }

    std::optional<std::string> load_plugin_settings(const std::string& plugin_id) override {
        auto it = plugin_settings.find(plugin_id);
        if (it == plugin_settings.end()) return std::nullopt;
        return it->second;
    }

    bool store_plugin_settings(const std::string& plugin_id,
                               const std::optional<std::string>& document,
                               const std::string& /*updated_at*/) override {
        if (fail_writes) return false;
        if (document)
            plugin_settings[plugin_id] = *document;
        else
            plugin_settings.erase(plugin_id);
        return true;
    }

    std::map<std::string, std::string> plugin_settings; // plugin id -> document

private:
    std::int64_t next_id_ = 1;
    std::int64_t next_key_id_ = 1;
    std::vector<ids::StreamMappingRow> mappings_;
    std::vector<ids::ApiKeyRow> api_keys_;
};

} // namespace relay::test
