#include "config/config.hpp"

#include <gtest/gtest.h>

using relay::config::load_string;

TEST(Config, DefaultsWhenEmpty) {
    const auto c = load_string("");
    EXPECT_EQ(c.srt.ingest_port, 4000);
    EXPECT_EQ(c.srt.egress_port, 4001);
    EXPECT_EQ(c.srtla.ingest_port, 5000);
    EXPECT_TRUE(c.srtla.enabled);
    EXPECT_EQ(c.api.bind, "127.0.0.1");
    EXPECT_EQ(c.api.port, 8081);
    EXPECT_EQ(c.public_.port, 8080);
    EXPECT_EQ(c.server.ring_capacity_ms, 3000);
    EXPECT_EQ(c.srt.ingest_idle_timeout_s, 10);
    EXPECT_EQ(c.srt.max_players, 500);
    EXPECT_EQ(c.srt.max_players_per_stream, 100);
    EXPECT_EQ(c.srt.max_players_per_key, 20);
    EXPECT_EQ(c.log.level, "info");
}

TEST(Config, ParsesFullExample) {
    const auto c = load_string(R"(
[server]
worker_threads = 4
ring_capacity_ms = 2000
publisher_exit_delay_s = 5
idle_timeout_s = 30

[server.srt]
ingest_port = 4100
egress_port = 4101
latency_min_ms = 100
latency_max_ms = 4000
ingest_idle_timeout_s = 0
max_players = 50
max_players_per_stream = 0
max_players_per_key = 3

[server.srtla]
ingest_port = 5100
enabled = false

[api]
bind = "0.0.0.0"
port = 9080
rate_limit = 60

[public]
port = 9081

[database]
path = "/tmp/relay-test.db"

[plugins]
dir = "/tmp/plugins"
allow = ["openirl.egress.rtmp"]

[log]
level = "debug"
)");
    EXPECT_EQ(c.server.worker_threads, 4);
    EXPECT_EQ(c.srt.ingest_port, 4100);
    EXPECT_EQ(c.srt.latency_min_ms, 100);
    EXPECT_EQ(c.srt.ingest_idle_timeout_s, 0);
    EXPECT_EQ(c.srt.max_players, 50);
    EXPECT_EQ(c.srt.max_players_per_stream, 0);
    EXPECT_EQ(c.srt.max_players_per_key, 3);
    EXPECT_FALSE(c.srtla.enabled);
    EXPECT_EQ(c.api.port, 9080);
    EXPECT_EQ(c.database.path, "/tmp/relay-test.db");
    ASSERT_EQ(c.plugins.allow.size(), 1u);
    EXPECT_EQ(c.plugins.allow[0], "openirl.egress.rtmp");
    EXPECT_EQ(c.log.level, "debug");
}

TEST(Config, OutOfRangeFailsWithClearError) {
    EXPECT_THROW(load_string("[server.srt]\ningest_port = 99999"), std::runtime_error);
    EXPECT_THROW(load_string("[server]\nring_capacity_ms = 1"), std::runtime_error);
    EXPECT_THROW(load_string("[server.srt]\ningest_idle_timeout_s = -1"), std::runtime_error);
    EXPECT_THROW(load_string("[server.srt]\nmax_players_per_key = -1"), std::runtime_error);
    EXPECT_THROW(load_string("[log]\nlevel = \"verbose\""), std::runtime_error);
    EXPECT_THROW(load_string("[server.srt]\ningest_port = 4000\negress_port = 4000"),
                 std::runtime_error);
    EXPECT_THROW(
        load_string("[server.srt]\nlatency_min_ms = 6000\nlatency_max_ms = 1000"),
        std::runtime_error);
}

TEST(Config, UnknownKeysWarnDontCrash) {
    std::vector<std::string> warnings;
    const auto c = load_string("[api]\nport = 8085\nfuture_knob = true\n\n[novel_section]\nx = 1",
                               &warnings);
    EXPECT_EQ(c.api.port, 8085);
    ASSERT_EQ(warnings.size(), 2u);
    EXPECT_NE(warnings[0].find("future_knob"), std::string::npos);
    EXPECT_NE(warnings[1].find("novel_section"), std::string::npos);
}

// Plugin sections are forwarded verbatim: the relay knows no plugin's schema,
// so values are flattened to strings and neither validated nor warned about.
// Without this a plugin's settings never reach it (RelayHostApi::config_get)
// and it silently runs on compiled-in defaults.
TEST(Config, PluginSectionsAreForwardedVerbatim) {
    std::vector<std::string> warnings;
    const auto c = load_string(R"(
[plugins]
dir = "/opt/relay/plugins"

[plugins.ingest_rist]
buffer_min_ms = 1000
buffer_max_ms = 5000
profile = "main"

[plugins.webhooks]
timeout_ms = 5000
)",
                               &warnings);

    EXPECT_EQ(c.plugins.dir, "/opt/relay/plugins"); // the typed keys still work
    EXPECT_EQ(c.plugins.settings.at("plugins.ingest_rist.buffer_min_ms"), "1000");
    EXPECT_EQ(c.plugins.settings.at("plugins.ingest_rist.buffer_max_ms"), "5000");
    EXPECT_EQ(c.plugins.settings.at("plugins.ingest_rist.profile"), "main");
    EXPECT_EQ(c.plugins.settings.at("plugins.webhooks.timeout_ms"), "5000");
    EXPECT_TRUE(warnings.empty()) << "plugin sections must not warn as unknown";
}

TEST(Config, BadTomlFails) {
    EXPECT_THROW(load_string("[server\nbroken"), std::runtime_error);
}

namespace {

bool contains_warning(const std::vector<std::string>& warnings, const std::string& needle) {
    for (const auto& w : warnings)
        if (w.find(needle) != std::string::npos) return true;
    return false;
}

std::string error_of(const std::string& toml) {
    try {
        load_string(toml);
    } catch (const std::runtime_error& e) {
        return e.what();
    }
    return "";
}

} // namespace

TEST(Config, UnknownKeyInServerSrtTableWarns) {
    std::vector<std::string> warnings;
    load_string("[server.srt]\ningest_prot = 4100\n", &warnings);
    EXPECT_TRUE(contains_warning(warnings, "server.srt.ingest_prot"));
}

TEST(Config, UnknownKeyInServerSrtlaTableWarns) {
    std::vector<std::string> warnings;
    load_string("[server.srtla]\nenable = false\n", &warnings);
    EXPECT_TRUE(contains_warning(warnings, "server.srtla.enable"));
}

TEST(Config, KnownNestedKeysDoNotWarn) {
    std::vector<std::string> warnings;
    load_string("[server.srt]\ningest_port = 4100\n[server.srtla]\nenabled = true\n", &warnings);
    EXPECT_TRUE(warnings.empty());
}

TEST(Config, SrtlaPortCollidingWithSrtIngestFails) {
    EXPECT_NE(error_of("[server.srtla]\ningest_port = 4000\n").find("server.srtla"),
              std::string::npos);
}

TEST(Config, SrtlaPortCollidingWithSrtEgressFails) {
    EXPECT_NE(error_of("[server.srtla]\ningest_port = 4001\n").find("server.srtla"),
              std::string::npos);
}

TEST(Config, DisabledSrtlaMayShareAPort) {
    EXPECT_EQ(error_of("[server.srtla]\nenabled = false\ningest_port = 4000\n"), "");
}

TEST(Config, LatencyMinGreaterThanMaxFails) {
    EXPECT_NE(error_of("[server.srt]\nlatency_min_ms = 500\nlatency_max_ms = 100\n")
                  .find("latency_min_ms"),
              std::string::npos);
}

TEST(Config, SameSrtIngestAndEgressPortFails) {
    EXPECT_NE(error_of("[server.srt]\ningest_port = 4000\negress_port = 4000\n"), "");
}

TEST(Config, WrongTypeNamesTheKey) {
    EXPECT_NE(error_of("[server.srt]\ningest_port = \"4000\"\n").find("server.srt.ingest_port"),
              std::string::npos);
    EXPECT_NE(error_of("[server.srtla]\nenabled = 1\n").find("server.srtla.enabled"),
              std::string::npos);
    EXPECT_NE(error_of("[plugins]\nallow = \"x\"\n").find("plugins.allow"), std::string::npos);
}

TEST(Config, UnknownLogLevelFails) {
    EXPECT_NE(error_of("[log]\nlevel = \"verbose\"\n").find("log.level"), std::string::npos);
}

TEST(Config, ApiAndPublicOnSameBindAndPortFails) {
    EXPECT_NE(error_of("[api]\nbind = \"0.0.0.0\"\nport = 9000\n"
                       "[public]\nbind = \"0.0.0.0\"\nport = 9000\n"),
              "");
}

TEST(Config, ShippedConfigLoadsWithoutWarnings) {
    std::vector<std::string> warnings;
    relay::config::load_file(RELAY_SHIPPED_CONFIG, &warnings);
    EXPECT_TRUE(warnings.empty()) << warnings.front();
}
