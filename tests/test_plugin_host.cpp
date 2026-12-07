// Plugin-host pipeline: sign + encrypt the fixture plugin with a
// throwaway key pair, assert it loads; corrupt a byte → rejected; withhold
// the entitlement → gated out before decryption.
#include "core/stream_registry.hpp"
#include "ids/id_registry.hpp"
#include "plugin/host_api.hpp"
#include "plugin/plugin_host.hpp"

#include "test_support.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace relay;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr const char* kPluginId = "openirl.test.fixture";
constexpr const char* kEntitlement = "openirl.feature.test";

util::Bytes read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    EXPECT_TRUE(in.good()) << "missing " << p;
    return util::Bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_file(const fs::path& p, const util::Bytes& data) {
    std::ofstream out(p, std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()),
              static_cast<std::streamsize>(data.size()));
}

void write_file(const fs::path& p, const std::string& text) {
    std::ofstream out(p, std::ios::binary);
    out << text;
}

struct Fixture {
    test::TestKeyPair keys;
    std::shared_ptr<license::LicenseContext> license =
        std::make_shared<license::LicenseContext>();
    util::Bytes plugin_key = util::random_bytes(32);
    fs::path dir;

    Fixture() {
        dir = fs::temp_directory_path() /
              ("relay-plugin-test-" + util::to_hex(util::random_bytes(8)));
        fs::create_directories(dir);
    }
    ~Fixture() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // Build blob + sig + descriptor from the fixture .so, optionally with a
    // corrupted plaintext.
    plugin::Descriptor stage(bool corrupt_plaintext = false) {
        util::Bytes so = read_file(TEST_FIXTURE_PLUGIN_PATH);

        // Signature covers the ORIGINAL plaintext bytes;
        // corruption happens afterwards, like a real tamper.
        const util::Bytes sig = keys.sign(so);
        if (corrupt_plaintext) so[so.size() / 2] ^= 0xff;
        write_file(dir / "fixture.sig",
                   util::base64url_encode(sig) + "\nkid:" + keys.kid + "\n");
        write_file(dir / "fixture.so.enc", plugin::aead_encrypt(so, plugin_key));
        const json desc{{"id", kPluginId},
                        {"required_entitlements", {kEntitlement}},
                        {"key_id", kPluginId},
                        {"abi_version", 1},
                        {"blob", "fixture.so.enc"},
                        {"sig", "fixture.sig"}};
        write_file(dir / "fixture.json", desc.dump());

        auto parsed = plugin::PluginHost::parse_descriptor(desc.dump(),
                                                           (dir / "fixture.json").string());
        EXPECT_TRUE(parsed.has_value());
        return *parsed;
    }

    void grant_entitlement() {
        license::Lease lease;
        lease.license_id = "lic-1";
        lease.lease_id = "lease-1";
        lease.entitlements = {kEntitlement};
        lease.plugin_keys = {{kPluginId, plugin_key}};
        lease.issued_at = std::time(nullptr);
        lease.expires_at = std::time(nullptr) + 3600;
        license->apply_lease(lease, std::time(nullptr) + 1800);
    }

    std::unique_ptr<plugin::PluginHost> host() {
        return std::make_unique<plugin::PluginHost>(
            std::vector<license::TrustedKey>{keys.trusted()}, license, nullptr);
    }
};

} // namespace

// Plugins load from an in-memory fd, which only Linux provides.
class LinuxOnly : public ::testing::Test {
protected:
    void SetUp() override {
#ifndef __linux__
        GTEST_SKIP() << "in-memory plugin loading requires Linux";
#endif
    }
};
using PluginHost = LinuxOnly;
using PluginHostLifecycle = LinuxOnly;


TEST_F(PluginHost, LoadsSignedEncryptedEntitledPlugin) {
    Fixture f;
    f.grant_entitlement();
    auto host = f.host();
    ASSERT_TRUE(host->load_one(f.stage()));
    const auto loaded = host->loaded();
    ASSERT_EQ(loaded.size(), 1u);
    EXPECT_EQ(loaded[0].id, kPluginId);
    EXPECT_EQ(loaded[0].version, "1.0.0");
    host->unload_all();
    EXPECT_TRUE(host->loaded().empty());
}

TEST_F(PluginHost, TamperedPluginIsRejected) {
    Fixture f;
    f.grant_entitlement();
    auto host = f.host();
    // Corrupted plaintext: AEAD still decrypts (we re-encrypted the corrupted
    // bytes) but the signature no longer matches.
    EXPECT_FALSE(host->load_one(f.stage(/*corrupt_plaintext=*/true)));
    EXPECT_TRUE(host->loaded().empty());
}

TEST_F(PluginHost, WrongSignerIsRejected) {
    Fixture f;
    f.grant_entitlement();
    test::TestKeyPair other;
    plugin::PluginHost host({other.trusted()}, f.license, nullptr); // trusts another key
    EXPECT_FALSE(host.load_one(f.stage()));
}

TEST_F(PluginHost, MissingEntitlementGatesBeforeDecrypt) {
    Fixture f; // no grant_entitlement()
    auto host = f.host();
    EXPECT_FALSE(host->load_one(f.stage()));
    EXPECT_TRUE(host->loaded().empty());
}

TEST_F(PluginHost, MissingPluginKeyGates) {
    Fixture f;
    // Entitlement granted but the lease carries no decryption key.
    license::Lease lease;
    lease.entitlements = {kEntitlement};
    lease.issued_at = std::time(nullptr);
    lease.expires_at = std::time(nullptr) + 3600;
    f.license->apply_lease(lease, std::time(nullptr) + 1800);
    auto host = f.host();
    EXPECT_FALSE(host->load_one(f.stage()));
}

TEST_F(PluginHost, WrongAeadKeyIsRejected) {
    Fixture f;
    f.grant_entitlement();
    const auto descriptor = f.stage();
    // Re-stage the blob under a different key than the lease delivers.
    const util::Bytes so = read_file(TEST_FIXTURE_PLUGIN_PATH);
    write_file(f.dir / "fixture.so.enc", plugin::aead_encrypt(so, util::random_bytes(32)));
    auto host = f.host();
    EXPECT_FALSE(host->load_one(descriptor));
}

TEST_F(PluginHost, ReconcileUnloadsOnLapse) {
    Fixture f;
    f.grant_entitlement();
    auto host = f.host();
    ASSERT_TRUE(host->load_one(f.stage()));
    f.license->drop_lease("expired");
    host->reconcile(f.dir.string(), {});
    EXPECT_TRUE(host->loaded().empty());
}

// At start the activation thread reconciles as soon as the lease arrives while
// the main thread still runs its first scan. Every plugin must still load
// once: a second copy would start its listeners twice ("address in use").
TEST_F(PluginHost, ConcurrentScansLoadEachPluginOnce) {
    Fixture f;
    f.grant_entitlement();
    f.stage();
    auto host = f.host();
    std::atomic<int> ready{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i)
        threads.emplace_back([&, i] {
            ++ready;
            while (ready < 8) std::this_thread::yield();
            if (i % 2) host->reconcile(f.dir.string(), {});
            else host->scan_and_load(f.dir.string(), {});
        });
    for (auto& t : threads) t.join();
    EXPECT_EQ(host->loaded().size(), 1u);
    host->unload_all();
}

// A plugin's registrations outlive the call that made them; unloading must
// hand them back before the library goes away.
struct LiveHost {
    Fixture f;
    core::StreamRegistry registry{core::StreamRegistry::Options{},
                                  std::make_shared<ids::IdRegistry>(
                                      std::make_shared<test::FakeStorage>())};
    std::vector<std::shared_ptr<core::StreamObserver>> observers;
    std::unique_ptr<plugin::HostApiBridge> bridge;
    std::unique_ptr<plugin::PluginHost> host;

    LiveHost() {
        plugin::HostApiBridge::Callbacks cb;
        cb.on_register_observer = [this](std::shared_ptr<core::StreamObserver> o) {
            observers.push_back(std::move(o));
        };
        bridge = std::make_unique<plugin::HostApiBridge>(
            registry, std::map<std::string, std::string>{}, std::move(cb));
        host = std::make_unique<plugin::PluginHost>(
            std::vector<license::TrustedKey>{f.keys.trusted()}, f.license, bridge->api());
        f.grant_entitlement();
    }
};

TEST_F(PluginHostLifecycle, UnloadHookRunsWhileRegistrationsAreStillUsable) {
    LiveHost h;
    std::vector<std::string> unloaded;
    h.host->set_unload_hook([&](const std::string& id) {
        unloaded.push_back(id);
        for (auto& o : h.observers) o->on_event({"stream.online", "", 1, "live_a", "{}"});
        h.observers.clear();
    });
    ASSERT_TRUE(h.host->load_one(h.f.stage()));
    ASSERT_EQ(h.observers.size(), 1u);

    h.host->unload_all();

    EXPECT_EQ(unloaded, std::vector<std::string>{kPluginId});
    EXPECT_TRUE(h.observers.empty());
}

TEST_F(PluginHostLifecycle, RegistrationHeldPastUnloadKeepsLibraryMapped) {
    LiveHost h;
    ASSERT_TRUE(h.host->load_one(h.f.stage()));
    ASSERT_EQ(h.observers.size(), 1u);

    h.host->unload_all();

    // The library closes once the last registration referencing it is gone.
    h.observers.front()->on_event({"stream.online", "", 1, "live_a", "{}"});
    h.observers.clear();
    SUCCEED();
}

TEST_F(PluginHostLifecycle, ReconcileOnLapseRunsUnloadHook) {
    LiveHost h;
    int hooks = 0;
    h.host->set_unload_hook([&](const std::string&) {
        ++hooks;
        h.observers.clear();
    });
    ASSERT_TRUE(h.host->load_one(h.f.stage()));

    h.f.license->drop_lease("expired");
    h.host->reconcile(h.f.dir.string(), {});

    EXPECT_EQ(hooks, 1);
    EXPECT_TRUE(h.host->loaded().empty());
}


TEST(PluginHostAead, RoundTripAndTamperDetection) {
    const util::Bytes key = util::random_bytes(32);
    const util::Bytes msg{1, 2, 3, 4, 5};
    auto blob = plugin::aead_encrypt(msg, key);
    ASSERT_FALSE(blob.empty());
    const auto plain = plugin::aead_decrypt(blob, key);
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(*plain, msg);

    blob[blob.size() - 1] ^= 0x01; // flip an auth-tag bit
    EXPECT_FALSE(plugin::aead_decrypt(blob, key).has_value());
    EXPECT_FALSE(plugin::aead_decrypt(plugin::aead_encrypt(msg, key), util::random_bytes(32))
                     .has_value());
}

TEST(PluginHostDescriptor, RejectsIncompleteDescriptors) {
    EXPECT_FALSE(plugin::PluginHost::parse_descriptor("not json", "x").has_value());
    EXPECT_FALSE(plugin::PluginHost::parse_descriptor(R"({"id":"a"})", "x").has_value());
    // Entitlement-free plugins do not exist (all plugins are gated).
    EXPECT_FALSE(plugin::PluginHost::parse_descriptor(
                     R"({"id":"a","blob":"b","sig":"s","abi_version":1,
                         "required_entitlements":[]})",
                     "x")
                     .has_value());
}
