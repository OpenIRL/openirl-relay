// Management-API key hashing/verification. Plaintext keys are
// shown once at creation; only SHA-256 hashes are stored.
#pragma once

#include "ids/storage.hpp"

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace relay::ids {

class ApiKeyStore {
public:
    explicit ApiKeyStore(std::shared_ptr<Storage> storage);

    // On first start with an empty store: generate one admin key, return its
    // plaintext exactly once (caller logs it); otherwise nullopt.
    std::optional<std::string> ensure_bootstrap_key();

    struct Created {
        std::int64_t id = 0;
        std::string name;
        std::string created_at;
        std::string plaintext; // shown once, never stored
    };
    Created create(const std::string& name);

    bool remove(std::int64_t id);
    std::vector<ApiKeyRow> list() const;

    // The key a bearer token belongs to.
    struct Identity {
        std::int64_t id = 0;
        std::string name;
    };
    // Constant-time verification of a bearer token; touches last_used_at.
    // nullopt when no enabled key matches.
    std::optional<Identity> verify(const std::string& plaintext_key);

    static std::string hash_key(const std::string& plaintext);

private:
    std::shared_ptr<Storage> storage_;

    mutable std::mutex mutex_;
    std::vector<ApiKeyRow> keys_;
};

} // namespace relay::ids
