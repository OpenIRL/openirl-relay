#include "api/plugin_routes.hpp"

#include "api/http_server.hpp"
#include "ids/id_registry.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>

namespace relay::api {

namespace {

constexpr const char* kNamespace = "/api/v1/plugins/";
constexpr const char* kStreamIdParam = "stream_id";
constexpr const char* kIngestKeyParam = "ingest_key";

bool is_alnum(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; }

bool is_literal_char(char c) {
    return is_alnum(c) || c == '.' || c == '_' || c == '~' || c == '-';
}

bool is_param_name(const std::string& s) {
    if (s.empty() || !(std::isalpha(static_cast<unsigned char>(s[0])) || s[0] == '_'))
        return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return is_alnum(c) || c == '_'; });
}

// One path segment: what a manifest id ("openirl.feature.kick") shortens to.
bool is_namespace(const std::string& s) {
    if (s.empty() || s == "." || s == "..") return false;
    return std::all_of(s.begin(), s.end(),
                       [](char c) { return is_alnum(c) || c == '.' || c == '_' || c == '-'; });
}

std::string strip_prefix(const std::string& s, const std::string& prefix) {
    return s.rfind(prefix, 0) == 0 ? s.substr(prefix.size()) : s;
}

bool is_method(const std::string& m) {
    return m == "GET" || m == "POST" || m == "PUT" || m == "PATCH" || m == "DELETE";
}

} // namespace

std::optional<CompiledPluginRoute> compile_plugin_route(const std::string& pattern,
                                                        std::string* error) {
    const auto fail = [&](std::string why) -> std::optional<CompiledPluginRoute> {
        if (error) *error = std::move(why);
        return std::nullopt;
    };

    if (pattern.rfind("/api/", 0) == 0)
        return fail("absolute paths are not allowed: the host mounts plugin routes under "
                    "/api/v1/plugins/<plugin name>, pass only the path below it");
    if (pattern.size() < 2 || pattern.front() != '/')
        return fail("the pattern must start with '/' and name at least one segment");

    CompiledPluginRoute out;
    std::size_t pos = 1;
    for (;;) {
        const auto slash = pattern.find('/', pos);
        const bool last = slash == std::string::npos;
        const std::string segment = pattern.substr(pos, last ? std::string::npos : slash - pos);
        if (segment.empty()) return fail("empty path segment");

        out.regex += '/';
        if (segment.front() == ':') {
            const bool greedy = segment.back() == '+';
            const std::string name = segment.substr(1, segment.size() - (greedy ? 2 : 1));
            if (!is_param_name(name)) return fail("invalid parameter '" + segment + "'");
            if (name == kIngestKeyParam)
                return fail("'" + segment + "': address a stream by its id with :" +
                            kStreamIdParam + "; the host passes the plugin its ingest_key");
            if (name == kStreamIdParam) {
                if (greedy) return fail("':stream_id' is one segment, not ':stream_id+'");
                out.stream = true;
            }
            if (std::find(out.params.begin(), out.params.end(), name) != out.params.end())
                return fail("duplicate parameter '" + name + "'");
            if (greedy && !last)
                return fail("'" + segment +
                            "' captures the rest of the path and must be the last segment");
            out.regex += greedy ? "(.+)" : "([^/]+)";
            out.params.push_back(name);
        } else {
            if (segment == "." || segment == "..")
                return fail("'.' and '..' segments are not allowed");
            for (const char c : segment) {
                if (!is_literal_char(c))
                    return fail("invalid character in segment '" + segment +
                                "' (literals are [A-Za-z0-9._~-], parameters :name or :name+)");
                if (c == '.') out.regex += '\\'; // the only literal char a regex reads
                out.regex += c;
            }
        }
        if (last) break;
        pos = slash + 1;
    }
    return out;
}

std::string plugin_namespace(const std::string& plugin_id) {
    return strip_prefix(strip_prefix(plugin_id, "openirl."), "feature.");
}

std::string plugin_route_path(const std::string& plugin_id, const std::string& pattern) {
    return kNamespace + plugin_namespace(plugin_id) + pattern;
}

void PluginRouter::mount(httplib::Server& server) {
    // The whole namespace, one route per method: capture 1 is the plugin
    // name, capture 2 the path below it (what the plugin's patterns describe).
    static constexpr const char* kPattern = R"(/api/v1/plugins/([^/]+)(/.*)?)";
    const httplib::Server::Handler handler = [this](const httplib::Request& req,
                                                    httplib::Response& res) {
        dispatch(req, res);
    };
    server.Get(kPattern, handler);
    server.Post(kPattern, handler);
    server.Put(kPattern, handler);
    server.Patch(kPattern, handler);
    server.Delete(kPattern, handler);
}

bool PluginRouter::add(const std::string& plugin_id, const std::string& method,
                       const std::string& pattern, core::ApiRouteHandler handler,
                       std::string* error) {
    const std::string name = plugin_namespace(plugin_id);
    if (!is_namespace(name)) {
        if (error) *error = "invalid plugin id '" + plugin_id + "'";
        return false;
    }
    if (!is_method(method)) {
        if (error) *error = "unsupported method '" + method + "'";
        return false;
    }
    const auto compiled = compile_plugin_route(pattern, error);
    if (!compiled) return false;

    auto route = std::make_shared<Route>();
    route->plugin_id = plugin_id;
    route->name = name;
    route->method = method;
    route->pattern = pattern;
    route->regex = std::regex(compiled->regex);
    route->params = compiled->params;
    route->stream = compiled->stream;
    route->handler = std::move(handler);

    std::lock_guard lock(mutex_);
    // Two ids may shorten to the same name; the first plugin keeps it.
    for (const auto& existing : routes_) {
        if (existing->name == name && existing->plugin_id != plugin_id) {
            if (error)
                *error = "namespace '" + name + "' already belongs to plugin '" +
                         existing->plugin_id + "'";
            return false;
        }
    }
    for (auto& existing : routes_) {
        if (existing->plugin_id == plugin_id && existing->method == method &&
            existing->pattern == pattern) {
            existing = std::move(route); // reloaded plugin: never call the stale handler
            return true;
        }
    }
    routes_.push_back(std::move(route));
    return true;
}

void PluginRouter::dispatch(const httplib::Request& req, httplib::Response& res) {
    const std::string name = req.matches[1];
    const std::string below = req.matches[2]; // "" or "/…"

    std::vector<std::shared_ptr<const Route>> routes;
    {
        std::lock_guard lock(mutex_);
        routes = routes_;
    }
    for (const auto& route : routes) {
        if (route->name != name || route->method != req.method) continue;
        std::smatch match;
        if (!std::regex_match(below, match, route->regex)) continue;

        core::ApiRequest areq;
        areq.method = req.method;
        areq.path = req.path;
        const auto query = req.target.find('?');
        if (query != std::string::npos) areq.query = req.target.substr(query + 1);
        areq.body = req.body;
        nlohmann::json params = nlohmann::json::object();
        for (std::size_t i = 0; i < route->params.size(); ++i)
            params[route->params[i]] = match[i + 1].str();
        if (route->stream) {
            // The plugin only ever sees streams that exist, with their key.
            const auto id = ids::parse_stream_id(params[kStreamIdParam].get<std::string>());
            const auto key = id && streams_ ? streams_(*id) : std::nullopt;
            if (!key) {
                res.status = 404;
                res.set_content(error_body("not_found", "unknown stream"), "application/json");
                return;
            }
            params[kIngestKeyParam] = *key;
        }
        areq.params_json = params.dump();

        const core::ApiResponse aresp = route->handler(areq);
        res.status = aresp.status;
        res.set_content(aresp.body, aresp.content_type);
        return;
    }
    res.status = 404;
    res.set_content(error_body("not_found", "no such plugin route"), "application/json");
}

void PluginRouter::remove_plugin(const std::string& plugin_id) {
    std::lock_guard lock(mutex_);
    std::erase_if(routes_, [&](const auto& r) { return r->plugin_id == plugin_id; });
}

} // namespace relay::api
