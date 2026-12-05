/* Trivial test plugin: exercised by the plugin-host tests. Depends only on
 * the shared ABI header, like a real plugin package. */
#include "relay_plugin_abi.h"

static int g_inited = 0;

static int g_self;
static int g_started;

static void* obs_create(void) { return &g_self; }
static void obs_destroy(void* self) { (void)self; }
static void obs_started(void* self, const char* key) {
    (void)self;
    (void)key;
    ++g_started;
}

static const RelayObserverVtable k_observer = {
    obs_create, obs_destroy, obs_started, 0, 0, 0,
};

static int fixture_init(const RelayHostApi* host) {
    if (host && host->log) host->log(RELAY_LOG_INFO, "fixture", "fixture plugin init");
    if (host && host->register_observer && host->register_observer(&k_observer) != 0)
        return -1;
    g_inited = 1;
    return 0;
}

static void fixture_shutdown(void) { g_inited = 0; }

static const char* k_entitlements[] = {"openirl.feature.test", 0};

static const RelayPluginManifest k_manifest = {
    RELAY_ABI_VERSION,
    "openirl.test.fixture",
    "Test Fixture Plugin",
    "1.0.0",
    k_entitlements,
    fixture_init,
    fixture_shutdown,
};

const RelayPluginManifest* relay_plugin_entry(uint32_t host_abi_version) {
    if (host_abi_version != RELAY_ABI_VERSION) return 0;
    return &k_manifest;
}
