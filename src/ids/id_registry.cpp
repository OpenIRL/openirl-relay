#include "ids/id_registry.hpp"

#include "core/streamid.hpp"
#include "util/bytes.hpp"
#include "util/time.hpp"

#include <algorithm>
#include <mutex>
#include <set>

namespace relay::ids {

std::optional<std::int64_t> parse_stream_id(const std::string& text) {
    if (text.empty() || text.size() > 18 || text[0] == '0') return std::nullopt;
    std::int64_t id = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return std::nullopt;
        id = id * 10 + (c - '0');
    }
    return id;
}

std::string generate_ingest_key() { return "live_" + util::uuid4_hex32(); }
std::string generate_egress_key() { return "play_" + util::uuid4_hex32(); }

namespace {

bool has_duplicates(const std::vector<std::string>& keys) {
    return std::set<std::string>(keys.begin(), keys.end()).size() != keys.size();
}

} // namespace

IdRegistry::IdRegistry(std::shared_ptr<Storage> storage) : storage_(std::move(storage)) {
    for (auto& row : storage_->load_mappings()) {
        Mapping m{row.id, row.ingest_key, row.name, row.created_at, row.egress_keys,
                  row.egress_key_ids};
        for (const auto& ek : m.egress_keys) egress_to_ingest_[ek] = m.ingest_key;
        id_to_ingest_[m.id] = m.ingest_key;
        by_ingest_.emplace(m.ingest_key, std::move(m));
    }
}

core::IngestAuth IdRegistry::authorize_ingest(const std::string& key) {
    std::shared_lock lock(mutex_);
    auto it = by_ingest_.find(key);
    if (it == by_ingest_.end()) return {false, core::DenyReason::kNotFound, {}};
    return {true, core::DenyReason::kNotFound, key, it->second.id};
}

core::EgressAuth IdRegistry::authorize_egress(const std::string& key) {
    std::shared_lock lock(mutex_);
    auto it = egress_to_ingest_.find(key);
    if (it == egress_to_ingest_.end()) return {false, core::DenyReason::kNotFound, {}};
    const auto stream = by_ingest_.find(it->second);
    if (stream == by_ingest_.end()) return {true, core::DenyReason::kNotFound, it->second, 0, 0};
    const Mapping& m = stream->second;
    const auto at = std::find(m.egress_keys.begin(), m.egress_keys.end(), key);
    const auto index = static_cast<std::size_t>(at - m.egress_keys.begin());
    return {true, core::DenyReason::kNotFound, it->second, m.id,
            index < m.egress_key_ids.size() ? m.egress_key_ids[index] : 0};
}

std::optional<std::string> IdRegistry::player_key(std::int64_t stream_id,
                                                  std::int64_t player_key_id) const {
    std::shared_lock lock(mutex_);
    const auto id = id_to_ingest_.find(stream_id);
    if (id == id_to_ingest_.end() || player_key_id <= 0) return std::nullopt;
    const Mapping& m = by_ingest_.at(id->second);
    for (std::size_t i = 0; i < m.egress_key_ids.size() && i < m.egress_keys.size(); ++i)
        if (m.egress_key_ids[i] == player_key_id) return m.egress_keys[i];
    return std::nullopt;
}

IdRegistry::CreateResult IdRegistry::create(const std::string& name, std::string ingest_key,
                                            std::vector<std::string> egress_keys) {
    CreateResult result;

    if (ingest_key.empty()) ingest_key = generate_ingest_key();
    if (egress_keys.empty()) egress_keys.push_back(generate_egress_key());
    for (auto& ek : egress_keys)
        if (ek.empty()) ek = generate_egress_key();

    if (!core::is_valid_key(ingest_key)) {
        result.error = CreateResult::Error::kMalformed;
        return result;
    }
    for (const auto& ek : egress_keys) {
        if (!core::is_valid_key(ek) || ek == ingest_key) {
            result.error = CreateResult::Error::kMalformed;
            return result;
        }
    }

    if (has_duplicates(egress_keys)) {
        result.error = CreateResult::Error::kConflict;
        return result;
    }

    std::unique_lock lock(mutex_);
    if (by_ingest_.count(ingest_key) || egress_to_ingest_.count(ingest_key)) {
        result.error = CreateResult::Error::kConflict;
        return result;
    }
    for (const auto& ek : egress_keys) {
        if (egress_to_ingest_.count(ek) || by_ingest_.count(ek)) {
            result.error = CreateResult::Error::kConflict;
            return result;
        }
    }

    Mapping m{0, ingest_key, name, util::iso8601_now(), egress_keys, {}};
    StreamMappingRow row{0, m.ingest_key, m.name, m.created_at, m.egress_keys, {}};
    if (!storage_->insert_mapping(row, &m.id, &m.egress_key_ids)) {
        result.error = CreateResult::Error::kConflict;
        return result;
    }
    for (const auto& ek : m.egress_keys) egress_to_ingest_[ek] = m.ingest_key;
    id_to_ingest_[m.id] = m.ingest_key;
    by_ingest_.emplace(m.ingest_key, m);
    result.mapping = std::move(m);
    return result;
}

IdRegistry::CreateResult IdRegistry::update(const std::string& ingest_key,
                                            const UpdateSpec& spec) {
    CreateResult result;
    std::unique_lock lock(mutex_);

    auto it = by_ingest_.find(ingest_key);
    if (it == by_ingest_.end()) {
        result.error = CreateResult::Error::kConflict; // caller maps to 404
        return result;
    }
    Mapping updated = it->second;
    if (spec.name) updated.name = *spec.name;
    if (spec.egress_keys) {
        std::vector<std::string> keys = *spec.egress_keys;
        for (auto& ek : keys)
            if (ek.empty()) ek = generate_egress_key();
        if (has_duplicates(keys)) {
            result.error = CreateResult::Error::kConflict;
            return result;
        }
        for (const auto& ek : keys) {
            if (!core::is_valid_key(ek) || ek == ingest_key) {
                result.error = CreateResult::Error::kMalformed;
                return result;
            }
            auto owner = egress_to_ingest_.find(ek);
            if ((owner != egress_to_ingest_.end() && owner->second != ingest_key) ||
                by_ingest_.count(ek)) {
                result.error = CreateResult::Error::kConflict;
                return result;
            }
        }
        updated.egress_keys = std::move(keys);
    }

    StreamMappingRow row{updated.id, updated.ingest_key, updated.name, updated.created_at,
                         updated.egress_keys, {}};
    std::vector<std::int64_t> key_ids;
    if (!storage_->update_mapping(row, &key_ids) || key_ids.size() != updated.egress_keys.size()) {
        result.error = CreateResult::Error::kConflict;
        return result;
    }
    // In the order the keys were added, as a reload reads them.
    std::vector<std::size_t> order(key_ids.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return key_ids[a] < key_ids[b]; });
    std::vector<std::string> keys;
    updated.egress_key_ids.clear();
    for (std::size_t i : order) {
        keys.push_back(updated.egress_keys[i]);
        updated.egress_key_ids.push_back(key_ids[i]);
    }
    updated.egress_keys = std::move(keys);
    for (const auto& ek : it->second.egress_keys) egress_to_ingest_.erase(ek);
    for (const auto& ek : updated.egress_keys) egress_to_ingest_[ek] = ingest_key;
    it->second = updated;
    result.mapping = std::move(updated);
    return result;
}

bool IdRegistry::remove(const std::string& ingest_key) {
    std::unique_lock lock(mutex_);
    auto it = by_ingest_.find(ingest_key);
    if (it == by_ingest_.end()) return false;
    if (!storage_->delete_mapping(ingest_key)) return false;
    for (const auto& ek : it->second.egress_keys) egress_to_ingest_.erase(ek);
    id_to_ingest_.erase(it->second.id);
    by_ingest_.erase(it);
    return true;
}

std::optional<Mapping> IdRegistry::get(const std::string& ingest_key) const {
    std::shared_lock lock(mutex_);
    auto it = by_ingest_.find(ingest_key);
    if (it == by_ingest_.end()) return std::nullopt;
    return it->second;
}

std::optional<Mapping> IdRegistry::get_by_id(std::int64_t id) const {
    std::shared_lock lock(mutex_);
    auto key = id_to_ingest_.find(id);
    if (key == id_to_ingest_.end()) return std::nullopt;
    auto it = by_ingest_.find(key->second);
    if (it == by_ingest_.end()) return std::nullopt;
    return it->second;
}

std::vector<Mapping> IdRegistry::list() const {
    std::shared_lock lock(mutex_);
    std::vector<Mapping> out;
    out.reserve(by_ingest_.size());
    for (const auto& [k, m] : by_ingest_) out.push_back(m);
    return out;
}

} // namespace relay::ids
