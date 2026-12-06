// SQLite persistence against a real temporary database file.
#include "ids/api_key_store.hpp"
#include "ids/id_registry.hpp"
#include "ids/sqlite_storage.hpp"
#include "util/bytes.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

using namespace relay;
namespace fs = std::filesystem;

namespace {

struct TempDb {
    fs::path dir = fs::temp_directory_path() /
                   ("relay-sqlite-test-" + util::to_hex(util::random_bytes(8)));
    std::string path;

    TempDb() {
        fs::create_directories(dir);
        path = (dir / "relay.db").string();
    }
    ~TempDb() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

ids::StreamMappingRow row(const std::string& ingest, std::vector<std::string> egress) {
    ids::StreamMappingRow r;
    r.ingest_key = ingest;
    r.name = "cam";
    r.created_at = "2026-01-01T00:00:00Z";
    r.egress_keys = std::move(egress);
    return r;
}

} // namespace

TEST(SqliteStorage, MappingsSurviveReopen) {
    TempDb db;
    {
        ids::SqliteStorage storage(db.path);
        ASSERT_TRUE(storage.insert_mapping(row("live_a", {"play_a", "play_b"}), nullptr));
    }
    ids::SqliteStorage reopened(db.path);
    const auto rows = reopened.load_mappings();
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].ingest_key, "live_a");
    EXPECT_EQ(rows[0].egress_keys, (std::vector<std::string>{"play_a", "play_b"}));
}

TEST(SqliteStorage, ReopeningAnExistingDatabaseIsIdempotent) {
    TempDb db;
    { ids::SqliteStorage first(db.path); }
    { ids::SqliteStorage second(db.path); }
    ids::SqliteStorage third(db.path);
    EXPECT_TRUE(third.load_mappings().empty());
}

TEST(SqliteStorage, EgressKeyOwnedElsewhereRollsBackTheWholeInsert) {
    TempDb db;
    ids::SqliteStorage storage(db.path);
    ASSERT_TRUE(storage.insert_mapping(row("live_a", {"play_a"}), nullptr));

    EXPECT_FALSE(storage.insert_mapping(row("live_b", {"play_new", "play_a"}), nullptr));

    const auto rows = storage.load_mappings();
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].ingest_key, "live_a");
}

TEST(SqliteStorage, UpdateReplacesEgressKeys) {
    TempDb db;
    ids::SqliteStorage storage(db.path);
    ASSERT_TRUE(storage.insert_mapping(row("live_a", {"play_a"}), nullptr));

    auto updated = row("live_a", {"play_b", "play_c"});
    updated.name = "renamed";
    ASSERT_TRUE(storage.update_mapping(updated));

    const auto rows = storage.load_mappings();
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].name, "renamed");
    EXPECT_EQ(rows[0].egress_keys, (std::vector<std::string>{"play_b", "play_c"}));
}

TEST(SqliteStorage, DeleteRemovesTheMappingAndFreesItsEgressKeys) {
    TempDb db;
    ids::SqliteStorage storage(db.path);
    ASSERT_TRUE(storage.insert_mapping(row("live_a", {"play_a"}), nullptr));

    ASSERT_TRUE(storage.delete_mapping("live_a"));
    EXPECT_FALSE(storage.delete_mapping("live_a"));

    EXPECT_TRUE(storage.load_mappings().empty());
    EXPECT_TRUE(storage.insert_mapping(row("live_b", {"play_a"}), nullptr));
}

TEST(SqliteStorage, ApiKeysPersistWithLastUse) {
    TempDb db;
    std::int64_t id = 0;
    {
        ids::SqliteStorage storage(db.path);
        ids::ApiKeyRow k;
        k.name = "ci";
        k.key_hash = "hash";
        k.created_at = "2026-01-01T00:00:00Z";
        ASSERT_TRUE(storage.insert_api_key(k, &id));
        storage.touch_api_key(id, "2026-01-02T00:00:00Z");
    }
    ids::SqliteStorage reopened(db.path);
    const auto keys = reopened.load_api_keys();
    ASSERT_EQ(keys.size(), 1u);
    EXPECT_EQ(keys[0].id, id);
    ASSERT_TRUE(keys[0].last_used_at.has_value());
    EXPECT_EQ(*keys[0].last_used_at, "2026-01-02T00:00:00Z");
}

TEST(SqliteStorage, RegistryAndKeyStoreRoundTripThroughSqlite) {
    TempDb db;
    std::string plaintext;
    {
        auto storage = std::make_shared<ids::SqliteStorage>(db.path);
        ids::IdRegistry registry(storage);
        ASSERT_EQ(registry.create("Cam", "live_a", {"play_a"}).error,
                  ids::IdRegistry::CreateResult::Error::kNone);
        ids::ApiKeyStore keys(storage);
        plaintext = keys.create("ci").plaintext;
    }
    auto storage = std::make_shared<ids::SqliteStorage>(db.path);
    ids::IdRegistry registry(storage);
    EXPECT_TRUE(registry.authorize_egress("play_a").allowed);
    ids::ApiKeyStore keys(storage);
    EXPECT_TRUE(keys.verify(plaintext));
}

TEST(SqliteStorage, UnopenablePathThrows) {
    EXPECT_THROW(ids::SqliteStorage("/nonexistent-dir/relay.db"), std::exception);
}

TEST(SqliteStorage, PluginSettingsAreKeptPerPluginAndSurviveReopen) {
    TempDb db;
    {
        ids::SqliteStorage s(db.path);
        EXPECT_FALSE(s.load_plugin_settings("openirl.feature.webhooks"));
        ASSERT_TRUE(s.store_plugin_settings("openirl.feature.webhooks", R"({"url":"a"})",
                                            "2026-12-06T00:00:00Z"));
        ASSERT_TRUE(s.store_plugin_settings("openirl.feature.webhooks", R"({"url":"b"})",
                                            "2026-12-06T00:00:01Z"));
        ASSERT_TRUE(s.store_plugin_settings("openirl.feature.access_control",
                                            R"({"mode":"deny"})", "2026-12-06T00:00:02Z"));
    }
    ids::SqliteStorage s(db.path);
    EXPECT_EQ(s.load_plugin_settings("openirl.feature.webhooks"), R"({"url":"b"})");
    EXPECT_EQ(s.load_plugin_settings("openirl.feature.access_control"), R"({"mode":"deny"})");

    ASSERT_TRUE(s.store_plugin_settings("openirl.feature.webhooks", std::nullopt, "x"));
    EXPECT_FALSE(s.load_plugin_settings("openirl.feature.webhooks"));
    EXPECT_EQ(s.load_plugin_settings("openirl.feature.access_control"), R"({"mode":"deny"})");
}
