// SQLite persistence against a real temporary database file.
#include "ids/api_key_store.hpp"
#include "ids/id_registry.hpp"
#include "ids/sqlite_storage.hpp"
#include "util/bytes.hpp"

#include <gtest/gtest.h>
#include <sqlite3.h>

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

TEST(SqliteStorage, InsertReportsTheIdAndLoadReturnsIt) {
    TempDb db;
    ids::SqliteStorage storage(db.path);
    std::int64_t first = 0;
    std::int64_t second = 0;
    ASSERT_TRUE(storage.insert_mapping(row("live_a", {"play_a"}), &first));
    ASSERT_TRUE(storage.insert_mapping(row("live_b", {"play_b"}), &second));
    EXPECT_GT(second, first);

    const auto rows = storage.load_mappings();
    ASSERT_EQ(rows.size(), 2u);
    EXPECT_EQ(rows[0].id, first);
    EXPECT_EQ(rows[1].id, second);
}

// A stream id addresses the stream in the management API and in console
// links: a deleted stream's id must never point at a newer stream.
TEST(SqliteStorage, IdsAreNeverReusedAfterDeletingTheNewestStream) {
    TempDb db;
    std::int64_t deleted = 0;
    {
        ids::SqliteStorage storage(db.path);
        ASSERT_TRUE(storage.insert_mapping(row("live_a", {"play_a"}), nullptr));
        ASSERT_TRUE(storage.insert_mapping(row("live_b", {"play_b"}), &deleted));
        ASSERT_TRUE(storage.delete_mapping("live_b"));
    }
    ids::SqliteStorage reopened(db.path);
    std::int64_t next = 0;
    ASSERT_TRUE(reopened.insert_mapping(row("live_c", {"play_c"}), &next));
    EXPECT_GT(next, deleted);
}

// Databases from before stream ids were exposed used a plain INTEGER PRIMARY
// KEY, which SQLite reuses. Opening one upgrades the table in place and keeps
// every id and egress key.
TEST(SqliteStorage, UpgradesAnOldDatabaseAndKeepsIdsAndEgressKeys) {
    TempDb db;
    {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(db.path.c_str(), &raw), SQLITE_OK);
        const char* old_schema = R"sql(
CREATE TABLE stream_mappings (
  id          INTEGER PRIMARY KEY,
  ingest_key  TEXT NOT NULL UNIQUE,
  name        TEXT,
  created_at  TEXT NOT NULL
);
CREATE TABLE egress_keys (
  id          INTEGER PRIMARY KEY,
  mapping_id  INTEGER NOT NULL REFERENCES stream_mappings(id) ON DELETE CASCADE,
  egress_key  TEXT NOT NULL UNIQUE,
  created_at  TEXT NOT NULL
);
INSERT INTO stream_mappings VALUES (3, 'live_a', 'Cam A', '2026-01-01T00:00:00Z');
INSERT INTO stream_mappings VALUES (7, 'live_b', 'Cam B', '2026-01-01T00:00:00Z');
INSERT INTO egress_keys VALUES (1, 3, 'play_a', '2026-01-01T00:00:00Z');
INSERT INTO egress_keys VALUES (2, 7, 'play_b', '2026-01-01T00:00:00Z');
)sql";
        ASSERT_EQ(sqlite3_exec(raw, old_schema, nullptr, nullptr, nullptr), SQLITE_OK);
        sqlite3_close(raw);
    }
    {
        ids::SqliteStorage storage(db.path);
        const auto rows = storage.load_mappings();
        ASSERT_EQ(rows.size(), 2u);
        EXPECT_EQ(rows[0].id, 3);
        EXPECT_EQ(rows[0].egress_keys, std::vector<std::string>{"play_a"});
        EXPECT_EQ(rows[0].egress_key_ids, std::vector<std::int64_t>{1});
        EXPECT_EQ(rows[1].id, 7);
        EXPECT_EQ(rows[1].egress_keys, std::vector<std::string>{"play_b"});
        EXPECT_EQ(rows[1].egress_key_ids, std::vector<std::int64_t>{2});

        // The foreign key still holds: deleting a stream frees its egress key.
        // Neither the stream's id nor its key's comes back.
        ASSERT_TRUE(storage.delete_mapping("live_b"));
        std::int64_t next = 0;
        std::vector<std::int64_t> key_ids;
        ASSERT_TRUE(storage.insert_mapping(row("live_c", {"play_b"}), &next, &key_ids));
        EXPECT_GT(next, 7);
        ASSERT_EQ(key_ids.size(), 1u);
        EXPECT_GT(key_ids[0], 2);
    }
    ids::SqliteStorage reopened(db.path); // upgrading twice is a no-op
    EXPECT_EQ(reopened.load_mappings().size(), 2u);
}

TEST(SqliteStorage, UpdateKeepsTheIdsOfPlayerKeysThatStay) {
    TempDb db;
    {
        ids::SqliteStorage storage(db.path);
        std::vector<std::int64_t> ids;
        ASSERT_TRUE(storage.insert_mapping(row("live_a", {"play_a", "play_b"}), nullptr, &ids));
        ASSERT_EQ(ids.size(), 2u);
        const auto a = ids[0], b = ids[1];
        EXPECT_LT(a, b);

        ASSERT_TRUE(storage.update_mapping(row("live_a", {"play_c", "play_b"}), &ids));
        ASSERT_EQ(ids.size(), 2u);
        EXPECT_GT(ids[0], b); // play_c is new
        EXPECT_EQ(ids[1], b); // play_b stays
        const auto c = ids[0];

        // Dropping the newest key does not free its id.
        ASSERT_TRUE(storage.update_mapping(row("live_a", {"play_b"}), &ids));
        ASSERT_TRUE(storage.update_mapping(row("live_a", {"play_b", "play_d"}), &ids));
        EXPECT_EQ(ids[0], b);
        EXPECT_GT(ids[1], c);
    }
    ids::SqliteStorage reopened(db.path);
    const auto rows = reopened.load_mappings();
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].egress_keys, (std::vector<std::string>{"play_b", "play_d"}));
    ASSERT_EQ(rows[0].egress_key_ids.size(), 2u);
    EXPECT_LT(rows[0].egress_key_ids[0], rows[0].egress_key_ids[1]);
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
