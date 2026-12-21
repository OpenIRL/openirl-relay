// Typed server configuration, loaded from TOML.
// Static config only — dynamic state (plugin settings included) lives in SQLite.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace relay::config {

struct ServerConfig {
    int worker_threads = 2;          // reserved sizing knob (see engine/engine.hpp)
    int ring_capacity_ms = 3000;     // per-stream buffer depth
    int publisher_exit_delay_s = 10; // keep Stream alive after publisher drop
    int idle_timeout_s = 15;         // no producer + no consumers -> teardown
};

struct SrtConfig {
    int ingest_port = 4000;
    int egress_port = 4001;
    int backlog = 100;
    int latency_min_ms = 200; // publisher listener floor only (0 = off)
    int latency_max_ms = 5000; // max for publishers AND players (0 = off)
    int ingest_idle_timeout_s = 10; // SRT + SRTLA publisher without media -> drop (0 = off)
    // SRT players: at most this many in total, per stream and per player key (0 = off).
    int max_players = 500;
    int max_players_per_stream = 100;
    int max_players_per_key = 20;
};

struct SrtlaConfig {
    int ingest_port = 5000;
    bool enabled = true;
};

struct ApiConfig { // management listener — never expose
    std::string bind = "127.0.0.1";
    int port = 8081;
    int rate_limit = 30; // req/min
};

struct PublicConfig { // safe to expose
    std::string bind = "0.0.0.0";
    int port = 8080;
    int rate_limit = 300; // req/min
};

struct DatabaseConfig {
    std::string path = "/var/lib/relay/relay.db";
};

struct LicenseConfig {
    // Credential path; env RELAY_LICENSE_FILE / RELAY_LICENSE take priority.
    // The activation endpoint comes from the signed credential
    // and is deliberately not configurable.
    std::string credential;
};

struct PluginsConfig {
    std::string dir = "/usr/lib/relay/plugins";
    std::vector<std::string> allow; // optional explicit allow-list of plugin ids
    // Everything under [plugins.<name>], flattened to "plugins.<name>.<key>"
    // and kept as strings — the relay does not know any plugin's schema, it
    // only forwards. Reaches plugins verbatim through RelayHostApi::config_get.
    // NOTE: this view is shared by every loaded plugin, so a secret placed here
    // (cms_worker.worker_token) is readable by all of them. Runtime settings,
    // secrets included, belong in the plugin's own settings document
    // (RelayHostApi::settings_open), which no other plugin can reach.
    std::map<std::string, std::string> settings;
};

struct LogConfig {
    std::string level = "info";
    std::string file = "/dev/stdout";
};

struct Config {
    ServerConfig server;
    SrtConfig srt;
    SrtlaConfig srtla;
    ApiConfig api;
    PublicConfig public_;
    DatabaseConfig database;
    LicenseConfig license;
    PluginsConfig plugins;
    LogConfig log;
};

// Load + validate. Unknown keys warn (forward-compat, collected in
// `warnings`); bad values throw std::runtime_error with a clear message.
Config load_file(const std::string& path, std::vector<std::string>* warnings = nullptr);
Config load_string(const std::string& toml_text, std::vector<std::string>* warnings = nullptr);

} // namespace relay::config
