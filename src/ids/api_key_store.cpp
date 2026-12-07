#include "ids/api_key_store.hpp"

#include <stdexcept>

#include "util/bytes.hpp"
#include "util/time.hpp"

#include <sodium.h>

namespace relay::ids {

ApiKeyStore::ApiKeyStore(std::shared_ptr<Storage> storage) : storage_(std::move(storage)) {
    keys_ = storage_->load_api_keys();
}

std::string ApiKeyStore::hash_key(const std::string& plaintext) {
    unsigned char digest[crypto_hash_sha256_BYTES];
    crypto_hash_sha256(digest, reinterpret_cast<const unsigned char*>(plaintext.data()),
                       plaintext.size());
    return util::to_hex(std::span<const std::uint8_t>(digest, sizeof(digest)));
}

std::optional<std::string> ApiKeyStore::ensure_bootstrap_key() {
    {
        std::lock_guard lock(mutex_);
        if (!keys_.empty()) return std::nullopt;
    }
    Created c = create("bootstrap");
    return c.plaintext;
}

ApiKeyStore::Created ApiKeyStore::create(const std::string& name) {
    Created c;
    c.plaintext = "rk_" + util::to_hex(util::random_bytes(32));
    c.name = name;
    c.created_at = util::iso8601_now();

    ApiKeyRow row;
    row.name = name;
    row.key_hash = hash_key(c.plaintext);
    row.created_at = c.created_at;

    std::lock_guard lock(mutex_);
    if (!storage_->insert_api_key(row, &row.id))
        throw std::runtime_error("api key '" + name + "' could not be stored");
    c.id = row.id;
    keys_.push_back(row);
    return c;
}

bool ApiKeyStore::remove(std::int64_t id) {
    std::lock_guard lock(mutex_);
    if (!storage_->delete_api_key(id)) return false;
    std::erase_if(keys_, [&](const ApiKeyRow& k) { return k.id == id; });
    return true;
}

std::vector<ApiKeyRow> ApiKeyStore::list() const {
    std::lock_guard lock(mutex_);
    return keys_;
}

std::optional<ApiKeyStore::Identity> ApiKeyStore::verify(const std::string& plaintext_key) {
    const std::string hash = hash_key(plaintext_key);
    std::lock_guard lock(mutex_);
    for (auto& k : keys_) {
        if (k.disabled) continue;
        // Hashes are fixed-length hex; sodium_memcmp keeps the comparison
        // constant-time.
        if (k.key_hash.size() == hash.size() &&
            sodium_memcmp(k.key_hash.data(), hash.data(), hash.size()) == 0) {
            const std::string now = util::iso8601_now();
            k.last_used_at = now;
            storage_->touch_api_key(k.id, now);
            return Identity{k.id, k.name};
        }
    }
    return std::nullopt;
}

} // namespace relay::ids
