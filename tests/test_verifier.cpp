#include "license/verifier.hpp"

#include "test_support.hpp"

#include <gtest/gtest.h>

using namespace relay;
using nlohmann::json;

namespace {

const std::vector<std::string> kEntitlements{"openirl.egress.rtmp", "openirl.ingest.rist"};

} // namespace

TEST(Verifier, AcceptsValidCredential) {
    test::TestKeyPair keys;
    license::Verifier verifier({keys.trusted()});
    const std::time_t now = std::time(nullptr);

    const auto env = keys.envelope(test::credential_payload("lic-1", kEntitlements, now));
    const auto result = verifier.verify_credential(env, now);
    const auto* c = std::get_if<license::Credential>(&result);
    ASSERT_NE(c, nullptr) << std::get<license::VerifyError>(result).detail;
    EXPECT_EQ(c->license_id, "lic-1");
    EXPECT_EQ(c->edition, "video-production");
    EXPECT_EQ(c->seat_cap, 3);
    EXPECT_EQ(c->entitlements, kEntitlements);
}

TEST(Verifier, RejectsBadSignature) {
    test::TestKeyPair keys;
    license::Verifier verifier({keys.trusted()});
    const std::time_t now = std::time(nullptr);

    std::string env = keys.envelope(test::credential_payload("lic-1", kEntitlements, now));
    // Corrupt one byte of the base64url payload.
    const auto pos = env.find("payload");
    env[pos + 12] = env[pos + 12] == 'A' ? 'B' : 'A';
    const auto result = verifier.verify_credential(env, now);
    const auto* err = std::get_if<license::VerifyError>(&result);
    ASSERT_NE(err, nullptr);
    EXPECT_EQ(err->reason, "bad-signature");
}

TEST(Verifier, RejectsWrongKey) {
    test::TestKeyPair signer, other;
    license::Verifier verifier({other.trusted()}); // trusts a different key
    const std::time_t now = std::time(nullptr);
    const auto env = signer.envelope(test::credential_payload("lic-1", kEntitlements, now));
    EXPECT_TRUE(std::holds_alternative<license::VerifyError>(
        verifier.verify_credential(env, now)));
}

TEST(Verifier, RejectsExpiredCredential) {
    test::TestKeyPair keys;
    license::Verifier verifier({keys.trusted()});
    const std::time_t now = std::time(nullptr);

    auto payload = test::credential_payload("lic-1", kEntitlements, now);
    payload["valid_thru"] = util::iso8601_from_time(now - 60);
    const auto result = verifier.verify_credential(keys.envelope(payload), now);
    const auto* err = std::get_if<license::VerifyError>(&result);
    ASSERT_NE(err, nullptr);
    EXPECT_EQ(err->reason, "expired");
}

TEST(Verifier, RejectsWrongKind) {
    test::TestKeyPair keys;
    license::Verifier verifier({keys.trusted()});
    const std::time_t now = std::time(nullptr);
    auto payload = test::credential_payload("lic-1", kEntitlements, now);
    payload["kind"] = "lease";
    EXPECT_TRUE(std::holds_alternative<license::VerifyError>(
        verifier.verify_credential(keys.envelope(payload), now)));
}

TEST(Verifier, AcceptsValidLeaseWithPluginKeys) {
    test::TestKeyPair keys;
    license::Verifier verifier({keys.trusted()});
    const std::time_t now = std::time(nullptr);
    const util::Bytes plugin_key = util::random_bytes(32);

    const auto env = keys.envelope(test::lease_payload(
        "lic-1", "nonce-xyz", kEntitlements, now, {{"openirl.egress.rtmp", plugin_key}}));
    const auto result = verifier.verify_lease(env, "lic-1", "nonce-xyz", now);
    const auto* l = std::get_if<license::Lease>(&result);
    ASSERT_NE(l, nullptr) << std::get<license::VerifyError>(result).detail;
    EXPECT_EQ(l->entitlements, kEntitlements);
    ASSERT_EQ(l->plugin_keys.count("openirl.egress.rtmp"), 1u);
    EXPECT_EQ(l->plugin_keys.at("openirl.egress.rtmp"), plugin_key);
}

TEST(Verifier, RejectsLeaseNonceMismatch) {
    test::TestKeyPair keys;
    license::Verifier verifier({keys.trusted()});
    const std::time_t now = std::time(nullptr);
    const auto env =
        keys.envelope(test::lease_payload("lic-1", "nonce-a", kEntitlements, now));
    const auto result = verifier.verify_lease(env, "lic-1", "nonce-b", now);
    const auto* err = std::get_if<license::VerifyError>(&result);
    ASSERT_NE(err, nullptr);
    EXPECT_EQ(err->reason, "nonce-mismatch");
}

TEST(Verifier, RejectsLeaseForOtherLicense) {
    test::TestKeyPair keys;
    license::Verifier verifier({keys.trusted()});
    const std::time_t now = std::time(nullptr);
    const auto env = keys.envelope(test::lease_payload("lic-2", "n", kEntitlements, now));
    EXPECT_TRUE(std::holds_alternative<license::VerifyError>(
        verifier.verify_lease(env, "lic-1", "n", now)));
}

TEST(Verifier, RejectsExpiredLease) {
    test::TestKeyPair keys;
    license::Verifier verifier({keys.trusted()});
    const std::time_t now = std::time(nullptr);
    auto payload = test::lease_payload("lic-1", "n", kEntitlements, now);
    payload["expires_at"] = util::iso8601_from_time(now - 1);
    const auto result = verifier.verify_lease(keys.envelope(payload), "lic-1", "n", now);
    const auto* err = std::get_if<license::VerifyError>(&result);
    ASSERT_NE(err, nullptr);
    EXPECT_EQ(err->reason, "expired");
}

TEST(Verifier, ParsesSignedDenial) {
    test::TestKeyPair keys;
    license::Verifier verifier({keys.trusted()});
    const auto env = keys.envelope(json{
        {"v", 1}, {"kind", "denial"}, {"license_id", "lic-1"}, {"reason", "over_seat_cap"}});
    const auto denial = verifier.verify_denial(env, "lic-1");
    ASSERT_TRUE(denial.has_value());
    EXPECT_EQ(*denial, "over_seat_cap");
    // A denial for another license (or unsigned) is ignored.
    EXPECT_FALSE(verifier.verify_denial(env, "lic-2").has_value());
}

TEST(Verifier, NoTrustedKeysNeverVerifies) {
    test::TestKeyPair keys;
    license::Verifier verifier(std::vector<license::TrustedKey>{});
    const std::time_t now = std::time(nullptr);
    const auto env = keys.envelope(test::credential_payload("lic-1", kEntitlements, now));
    EXPECT_TRUE(std::holds_alternative<license::VerifyError>(
        verifier.verify_credential(env, now)));
}

TEST(Verifier, NonStringKidIsRejectedWithoutThrowing) {
    test::TestKeyPair keys;
    license::Verifier verifier({keys.trusted()});
    const std::time_t now = std::time(nullptr);
    json env = json::parse(keys.envelope(test::credential_payload("lic-1", kEntitlements, now)));
    env["kid"] = 1;
    std::variant<license::Credential, license::VerifyError> result = license::VerifyError{};
    EXPECT_NO_THROW(result = verifier.verify_credential(env.dump(), now));
    EXPECT_NE(std::get_if<license::VerifyError>(&result), nullptr);
    EXPECT_NO_THROW(verifier.verify_denial(R"({"payload":"x","sig":"y","kid":1})", "lic-1"));
}
