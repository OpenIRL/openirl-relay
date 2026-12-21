// Activation flow against a mock endpoint: seat grant vs.
// over-cap denial, entitlement application, graceful degrade.
#include "license/activation.hpp"

#include "build_info.hpp"
#include "test_support.hpp"

#include <gtest/gtest.h>

#include <atomic>

using namespace relay;
using nlohmann::json;

namespace {

const std::vector<std::string> kEntitlements{"openirl.egress.rtmp"};

// Fake activation endpoint: inspects the request and mints a lease or a
// signed denial with the test key.
class FakeEndpoint : public license::ActivationTransport {
public:
    explicit FakeEndpoint(test::TestKeyPair* keys) : keys_(keys) {}

    enum class Mode { kGrant, kDenyOverCap, kUnreachable, kGarbage, kNumericKid, kSignedWrongTypes };
    Mode mode = Mode::kGrant;
    std::atomic<int> requests{0};
    util::Bytes plugin_key = util::random_bytes(32);

    std::optional<Response> post(const std::string& url, const std::string& body) override {
        ++requests;
        last_url = url;
        if (mode == Mode::kUnreachable) return std::nullopt;
        if (mode == Mode::kGarbage) return Response{500, "oops"};
        if (mode == Mode::kNumericKid) return Response{200, R"({"payload":"x","sig":"y","kid":1})"};

        const json req = json::parse(body);
        const std::string nonce = req.value("fresh_nonce", "");
        const std::string license_id = req.value("license_id", "");
        if (mode == Mode::kSignedWrongTypes) {
            return Response{200, keys_->envelope(json{{"v", 1},
                                                      {"kind", "lease"},
                                                      {"license_id", 7},
                                                      {"nonce", nonce}})};
        }
        if (mode == Mode::kDenyOverCap) {
            return Response{403, keys_->envelope(json{{"v", 1},
                                                      {"kind", "denial"},
                                                      {"license_id", license_id},
                                                      {"reason", "over_seat_cap"}})};
        }
        return Response{200, keys_->envelope(test::lease_payload(
                                 license_id, nonce, kEntitlements, std::time(nullptr),
                                 {{"openirl.egress.rtmp", plugin_key}}))};
    }

    std::string last_url;

private:
    test::TestKeyPair* keys_;
};

struct Fixture {
    test::TestKeyPair keys;
    std::shared_ptr<license::LicenseContext> context =
        std::make_shared<license::LicenseContext>();
    FakeEndpoint* endpoint = nullptr; // owned by the manager
    int change_events = 0;

    std::unique_ptr<license::ActivationManager> make_manager() {
        auto transport = std::make_unique<FakeEndpoint>(&keys);
        endpoint = transport.get();
        return std::make_unique<license::ActivationManager>(
            license::Verifier({keys.trusted()}), context, std::move(transport),
            [this] { ++change_events; });
    }

    std::string credential() {
        return keys.envelope(
            test::credential_payload("lic-1", kEntitlements, std::time(nullptr)));
    }
};

} // namespace

TEST(Activation, FreeBaseWithoutCredentialNeverCallsOut) {
    Fixture f;
    auto mgr = f.make_manager();
    mgr->start("", "");
    mgr->stop();
    EXPECT_EQ(f.endpoint->requests.load(), 0);
    EXPECT_FALSE(f.context->activation_status().credential_present);
    // Base entitlements still present.
    EXPECT_TRUE(f.context->has("openirl.ingest.srt"));
    EXPECT_TRUE(f.context->has("openirl.ingest.srtla"));
    EXPECT_TRUE(f.context->has("openirl.egress.srt"));
    EXPECT_FALSE(f.context->has("openirl.egress.rtmp"));
}

TEST(Activation, GrantAppliesLeaseEntitlementsAndPluginKeys) {
    Fixture f;
    auto mgr = f.make_manager();
    mgr->start(f.credential(), "file");
    mgr->stop();

    EXPECT_GE(f.endpoint->requests.load(), 1);
    // The URL comes from the baked-in build_info endpoint (no runtime override).
    EXPECT_EQ(f.endpoint->last_url, std::string(build_info::kActivationUrl));

    const auto status = f.context->activation_status();
    EXPECT_TRUE(status.credential_present);
    EXPECT_TRUE(status.activated);
    EXPECT_TRUE(f.context->has("openirl.egress.rtmp"));
    EXPECT_TRUE(f.context->has("openirl.ingest.srt")); // base survives
    EXPECT_EQ(f.context->plugin_keys().at("openirl.egress.rtmp"), f.endpoint->plugin_key);
    EXPECT_GE(f.change_events, 1);
    EXPECT_EQ(f.context->edition(), "video-production");
}

TEST(Activation, OverCapDenialDropsToBase) {
    Fixture f;
    auto mgr = f.make_manager();
    f.context->drop_lease(""); // start clean
    {
        auto transport = std::make_unique<FakeEndpoint>(&f.keys);
        transport->mode = FakeEndpoint::Mode::kDenyOverCap;
        auto* raw = transport.get();
        license::ActivationManager mgr2(license::Verifier({f.keys.trusted()}), f.context,
                                        std::move(transport), [] {});
        mgr2.start(f.credential(), "file");
        mgr2.stop();
        EXPECT_GE(raw->requests.load(), 1);
    }
    const auto status = f.context->activation_status();
    EXPECT_TRUE(status.credential_present);
    EXPECT_FALSE(status.activated);
    EXPECT_EQ(status.last_error, "over_seat_cap");
    EXPECT_FALSE(f.context->has("openirl.egress.rtmp"));
    EXPECT_TRUE(f.context->has("openirl.ingest.srt")); // free base keeps running
}

TEST(Activation, UnreachableEndpointRunsFreeBase) {
    Fixture f;
    auto transport = std::make_unique<FakeEndpoint>(&f.keys);
    transport->mode = FakeEndpoint::Mode::kUnreachable;
    license::ActivationManager mgr(license::Verifier({f.keys.trusted()}), f.context,
                                   std::move(transport), [] {});
    mgr.start(f.credential(), "file");
    mgr.stop();
    EXPECT_FALSE(f.context->activation_status().activated);
    EXPECT_TRUE(f.context->has("openirl.ingest.srt"));
    EXPECT_FALSE(f.context->has("openirl.egress.rtmp"));
}

TEST(Activation, MalformedCredentialNeverCrashes) {
    Fixture f;
    auto mgr = f.make_manager();
    mgr->start("this is not json", "file");
    mgr->stop();
    EXPECT_EQ(f.endpoint->requests.load(), 0); // never contacted
    EXPECT_FALSE(f.context->activation_status().activated);
    EXPECT_TRUE(f.context->has("openirl.ingest.srt"));
}

// A response the verifier does not expect counts as a failed attempt; the
// relay keeps running the free base.
TEST(Activation, UnexpectedResponsesNeverCrash) {
    for (const auto mode : {FakeEndpoint::Mode::kNumericKid, FakeEndpoint::Mode::kSignedWrongTypes}) {
        Fixture f;
        auto mgr = f.make_manager();
        f.endpoint->mode = mode;
        mgr->start(f.credential(), "file");
        ASSERT_TRUE(test::wait_until([&] { return f.endpoint->requests.load() >= 1; }));
        mgr->stop();
        EXPECT_FALSE(f.context->activation_status().activated);
        EXPECT_TRUE(f.context->has("openirl.ingest.srt"));
    }
}

// The engine opens admission once the first attempt is done: the hook fires
// exactly once, whatever the outcome.
TEST(Activation, FirstAttemptHookFiresOnceForEveryOutcome) {
    {
        Fixture f;
        auto mgr = f.make_manager();
        int calls = 0;
        mgr->set_first_attempt_hook([&] { ++calls; });
        mgr->start("", "none");
        EXPECT_EQ(calls, 1);
    }
    {
        Fixture f;
        auto mgr = f.make_manager();
        int calls = 0;
        mgr->set_first_attempt_hook([&] { ++calls; });
        mgr->start("this is not json", "file");
        EXPECT_EQ(calls, 1);
    }
    for (const auto mode : {FakeEndpoint::Mode::kGrant, FakeEndpoint::Mode::kUnreachable}) {
        Fixture f;
        auto mgr = f.make_manager();
        f.endpoint->mode = mode;
        std::atomic<int> calls{0};
        std::atomic<bool> activated_first{false};
        mgr->set_first_attempt_hook([&] {
            activated_first = f.context->activation_status().activated;
            ++calls;
        });
        mgr->start(f.credential(), "file");
        ASSERT_TRUE(test::wait_until([&] { return calls.load() == 1; }));
        mgr->stop();
        EXPECT_EQ(calls.load(), 1);
        // A granted lease (and its entitlement change) is in place before the hook.
        EXPECT_EQ(activated_first.load(), mode == FakeEndpoint::Mode::kGrant);
    }
}
