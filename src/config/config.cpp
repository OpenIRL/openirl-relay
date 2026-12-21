#include "config/config.hpp"

#include <toml++/toml.hpp>

#include <set>
#include <sstream>
#include <stdexcept>

namespace relay::config {
namespace {

[[noreturn]] void fail(const std::string& key, const std::string& why) {
    throw std::runtime_error("config: [" + key + "] " + why);
}

class Reader {
public:
    Reader(const toml::table& root, std::vector<std::string>* warnings)
        : root_(root), warnings_(warnings) {}

    const toml::table* table(const std::string& name) {
        known_tables_.insert(name);
        if (const auto* node = root_.get(name)) {
            const auto* t = node->as_table();
            if (!t) fail(name, "must be a table");
            return t;
        }
        return nullptr;
    }

    int integer(const toml::table* t, const std::string& section, const std::string& key,
                int def, int min, int max) {
        note_key(section, key);
        if (!t) return def;
        const auto* node = t->get(key);
        if (!node) return def;
        const auto v = node->value_exact<std::int64_t>();
        if (!v) fail(section + "." + key, "must be an integer");
        if (*v < min || *v > max) {
            std::ostringstream os;
            os << "out of range (" << min << ".." << max << "), got " << *v;
            fail(section + "." + key, os.str());
        }
        return static_cast<int>(*v);
    }

    std::string str(const toml::table* t, const std::string& section, const std::string& key,
                    const std::string& def) {
        note_key(section, key);
        if (!t) return def;
        const auto* node = t->get(key);
        if (!node) return def;
        const auto v = node->value<std::string>();
        if (!v) fail(section + "." + key, "must be a string");
        return *v;
    }

    bool boolean(const toml::table* t, const std::string& section, const std::string& key,
                 bool def) {
        note_key(section, key);
        if (!t) return def;
        const auto* node = t->get(key);
        if (!node) return def;
        const auto v = node->value_exact<bool>();
        if (!v) fail(section + "." + key, "must be a boolean");
        return *v;
    }

    std::vector<std::string> str_array(const toml::table* t, const std::string& section,
                                       const std::string& key) {
        note_key(section, key);
        std::vector<std::string> out;
        if (!t) return out;
        const auto* node = t->get(key);
        if (!node) return out;
        const auto* arr = node->as_array();
        if (!arr) fail(section + "." + key, "must be an array of strings");
        for (const auto& e : *arr) {
            const auto v = e.value<std::string>();
            if (!v) fail(section + "." + key, "must be an array of strings");
            out.push_back(*v);
        }
        return out;
    }

    // Flatten every [plugins.<name>] sub-table to "plugins.<name>.<key>". The
    // relay knows no plugin's schema, so values are forwarded as strings and
    // never validated here — a plugin owns its own defaults and range checks.
    // Sub-tables are already exempt from report_unknown(), so an unknown
    // plugin section stays silent rather than warning about a valid config.
    std::map<std::string, std::string> plugin_settings(const toml::table* plugins) {
        std::map<std::string, std::string> out;
        if (!plugins) return out;
        for (const auto& [name, node] : *plugins) {
            const auto* section = node.as_table();
            if (!section) continue; // plugins.dir / plugins.allow, handled above
            for (const auto& [key, value] : *section) {
                const std::string full =
                    "plugins." + std::string(name.str()) + "." + std::string(key.str());
                if (const auto s = value.value<std::string>())
                    out[full] = *s;
                else if (const auto i = value.value<std::int64_t>())
                    out[full] = std::to_string(*i);
                else if (const auto b = value.value<bool>())
                    out[full] = *b ? "true" : "false";
                else if (const auto d = value.value<double>())
                    out[full] = std::to_string(*d);
                else
                    fail(full, "must be a string, integer, boolean or float");
            }
        }
        return out;
    }

    // Warn on unknown top-level tables and unknown keys in known tables
    // (forward-compat: warn, don't crash).
    void report_unknown() {
        if (!warnings_) return;
        for (const auto& [k, v] : root_) {
            const std::string name(k.str());
            if (!known_tables_.count(name)) {
                warnings_->push_back("unknown config section [" + name + "] ignored");
                continue;
            }
            if (const auto* t = v.as_table()) report_unknown_keys(name, *t);
        }
    }

    // Plugin sub-tables are exempt: the relay knows no plugin's schema.
    void report_unknown_keys(const std::string& section, const toml::table& t) {
        for (const auto& [k, v] : t) {
            const std::string key = section + "." + std::string(k.str());
            if (const auto* nested = v.as_table()) {
                if (section != "plugins") report_unknown_keys(key, *nested);
                continue;
            }
            if (!known_keys_.count(key))
                warnings_->push_back("unknown config key " + key + " ignored");
        }
    }

    void note_key(const std::string& section, const std::string& key) {
        // section may be dotted ("server.srt"); index by its leaf table path
        known_keys_.insert(section + "." + key);
    }

private:
    const toml::table& root_;
    std::vector<std::string>* warnings_;
    std::set<std::string> known_tables_;
    std::set<std::string> known_keys_;
};

Config from_table(const toml::table& root, std::vector<std::string>* warnings) {
    Config c;
    Reader r(root, warnings);

    const auto* server = r.table("server");
    c.server.worker_threads = r.integer(server, "server", "worker_threads", c.server.worker_threads, 0, 256);
    c.server.ring_capacity_ms = r.integer(server, "server", "ring_capacity_ms", c.server.ring_capacity_ms, 100, 60000);
    c.server.publisher_exit_delay_s = r.integer(server, "server", "publisher_exit_delay_s", c.server.publisher_exit_delay_s, 0, 3600);
    c.server.idle_timeout_s = r.integer(server, "server", "idle_timeout_s", c.server.idle_timeout_s, 0, 86400);

    const toml::table* srt = nullptr;
    const toml::table* srtla = nullptr;
    if (server) {
        r.note_key("server", "srt");
        r.note_key("server", "srtla");
        if (const auto* node = server->get("srt")) {
            srt = node->as_table();
            if (!srt) fail("server.srt", "must be a table");
        }
        if (const auto* node = server->get("srtla")) {
            srtla = node->as_table();
            if (!srtla) fail("server.srtla", "must be a table");
        }
    }
    c.srt.ingest_port = r.integer(srt, "server.srt", "ingest_port", c.srt.ingest_port, 1, 65535);
    c.srt.egress_port = r.integer(srt, "server.srt", "egress_port", c.srt.egress_port, 1, 65535);
    c.srt.backlog = r.integer(srt, "server.srt", "backlog", c.srt.backlog, 1, 10000);
    c.srt.latency_min_ms = r.integer(srt, "server.srt", "latency_min_ms", c.srt.latency_min_ms, 0, 60000);
    c.srt.latency_max_ms = r.integer(srt, "server.srt", "latency_max_ms", c.srt.latency_max_ms, 0, 60000);
    c.srt.ingest_idle_timeout_s = r.integer(srt, "server.srt", "ingest_idle_timeout_s", c.srt.ingest_idle_timeout_s, 0, 3600);
    c.srt.max_players = r.integer(srt, "server.srt", "max_players", c.srt.max_players, 0, 100000);
    c.srt.max_players_per_stream = r.integer(srt, "server.srt", "max_players_per_stream", c.srt.max_players_per_stream, 0, 100000);
    c.srt.max_players_per_key = r.integer(srt, "server.srt", "max_players_per_key", c.srt.max_players_per_key, 0, 100000);
    if (c.srt.latency_max_ms != 0 && c.srt.latency_min_ms > c.srt.latency_max_ms)
        fail("server.srt", "latency_min_ms must be <= latency_max_ms");
    if (c.srt.ingest_port == c.srt.egress_port)
        fail("server.srt", "ingest_port and egress_port must differ");

    c.srtla.ingest_port = r.integer(srtla, "server.srtla", "ingest_port", c.srtla.ingest_port, 1, 65535);
    c.srtla.enabled = r.boolean(srtla, "server.srtla", "enabled", c.srtla.enabled);
    if (c.srtla.enabled &&
        (c.srtla.ingest_port == c.srt.ingest_port || c.srtla.ingest_port == c.srt.egress_port))
        fail("server.srtla", "ingest_port must differ from the srt ingest and egress ports");

    const auto* api = r.table("api");
    c.api.bind = r.str(api, "api", "bind", c.api.bind);
    c.api.port = r.integer(api, "api", "port", c.api.port, 1, 65535);
    c.api.rate_limit = r.integer(api, "api", "rate_limit", c.api.rate_limit, 0, 1000000);

    const auto* pub = r.table("public");
    c.public_.bind = r.str(pub, "public", "bind", c.public_.bind);
    c.public_.port = r.integer(pub, "public", "port", c.public_.port, 1, 65535);
    c.public_.rate_limit = r.integer(pub, "public", "rate_limit", c.public_.rate_limit, 0, 1000000);

    if (c.api.port == c.public_.port && c.api.bind == c.public_.bind)
        fail("public", "management and public listener must not share bind+port");

    const auto* db = r.table("database");
    c.database.path = r.str(db, "database", "path", c.database.path);

    const auto* lic = r.table("license");
    c.license.credential = r.str(lic, "license", "credential", c.license.credential);

    const auto* plugins = r.table("plugins");
    c.plugins.dir = r.str(plugins, "plugins", "dir", c.plugins.dir);
    c.plugins.allow = r.str_array(plugins, "plugins", "allow");
    c.plugins.settings = r.plugin_settings(plugins);

    const auto* log = r.table("log");
    c.log.level = r.str(log, "log", "level", c.log.level);
    c.log.file = r.str(log, "log", "file", c.log.file);
    static const std::set<std::string> kLevels{"fatal", "error", "warn", "info", "debug", "trace"};
    if (!kLevels.count(c.log.level)) fail("log.level", "must be one of fatal|error|warn|info|debug|trace");

    r.report_unknown();
    return c;
}

} // namespace

Config load_string(const std::string& toml_text, std::vector<std::string>* warnings) {
    toml::table root;
    try {
        root = toml::parse(toml_text);
    } catch (const toml::parse_error& e) {
        throw std::runtime_error(std::string("config: TOML parse error: ") + e.what());
    }
    return from_table(root, warnings);
}

Config load_file(const std::string& path, std::vector<std::string>* warnings) {
    toml::table root;
    try {
        root = toml::parse_file(path);
    } catch (const toml::parse_error& e) {
        throw std::runtime_error(std::string("config: TOML parse error: ") + e.what());
    }
    return from_table(root, warnings);
}

} // namespace relay::config
