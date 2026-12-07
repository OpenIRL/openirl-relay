#include "ids/api_key_store.hpp"

#include "test_support.hpp"

#include <gtest/gtest.h>

using namespace relay;

TEST(ApiKeys, BootstrapOnlyOnEmptyStore) {
    auto storage = std::make_shared<test::FakeStorage>();
    ids::ApiKeyStore store(storage);

    const auto bootstrap = store.ensure_bootstrap_key();
    ASSERT_TRUE(bootstrap.has_value());
    EXPECT_TRUE(store.verify(*bootstrap));

    // Second start: keys exist, no new bootstrap.
    ids::ApiKeyStore again(storage);
    EXPECT_FALSE(again.ensure_bootstrap_key().has_value());
}

TEST(ApiKeys, CreateVerifyRemove) {
    ids::ApiKeyStore store(std::make_shared<test::FakeStorage>());
    const auto created = store.create("remix-ui");
    EXPECT_EQ(created.name, "remix-ui");
    EXPECT_EQ(created.plaintext.rfind("rk_", 0), 0u);

    const auto who = store.verify(created.plaintext);
    ASSERT_TRUE(who);
    EXPECT_EQ(who->id, created.id);
    EXPECT_EQ(who->name, "remix-ui");
    EXPECT_FALSE(store.verify("rk_wrong"));
    EXPECT_FALSE(store.verify(""));

    ASSERT_TRUE(store.remove(created.id));
    EXPECT_FALSE(store.verify(created.plaintext));
}

TEST(ApiKeys, OnlyHashesAreStored) {
    auto storage = std::make_shared<test::FakeStorage>();
    ids::ApiKeyStore store(storage);
    const auto created = store.create("ui");
    const auto rows = storage->load_api_keys();
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].key_hash, ids::ApiKeyStore::hash_key(created.plaintext));
    EXPECT_EQ(rows[0].key_hash.find(created.plaintext), std::string::npos);
}

TEST(ApiKeys, VerifyTouchesLastUsed) {
    auto storage = std::make_shared<test::FakeStorage>();
    ids::ApiKeyStore store(storage);
    const auto created = store.create("ui");
    EXPECT_TRUE(store.verify(created.plaintext));
    const auto rows = store.list();
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_TRUE(rows[0].last_used_at.has_value());
}

TEST(ApiKeys, KeyThatFailsToPersistIsRejectedAndNeverValid) {
    auto storage = std::make_shared<relay::test::FakeStorage>();
    relay::ids::ApiKeyStore store(storage);
    storage->fail_writes = true;

    EXPECT_THROW(store.create("lost"), std::runtime_error);
    EXPECT_TRUE(store.list().empty());
}
