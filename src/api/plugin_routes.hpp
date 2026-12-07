// Plugin-provided management routes and their namespace.
//
// The HOST mounts every plugin route at
//
//     /api/v1/plugins/<plugin name><pattern>
//
// <plugin name> is the manifest id without its "openirl." prefix and, for a
// feature plugin, without "feature." as well (plugin_namespace below):
//     openirl.feature.kick   ->  kick
//     openirl.ingest.rtmp    ->  ingest.rtmp
// The plugin supplies only the pattern below its name, so it cannot reach
// outside its own namespace, and no built-in route lives under
// /api/v1/plugins/. The two route sets are disjoint by construction: nothing
// depends on the order in which routes were registered, and neither side can
// shadow the other.
//
// Why a namespace: the built-in /api/v1/streams/<id> routes capture greedily,
// so nothing can be routed below them, and a plugin route next to a built-in
// one could shadow it or be shadowed. (Before streams had ids, the key was in
// these paths, and a key may contain '/'.)
//
// Pattern syntax (relative, starts with '/'):
//   literal     [A-Za-z0-9._~-]+
//   :name       exactly one path segment
//   :name+      the rest of the path, '/' included; last segment only
//   :stream_id  a stream, by its id ("/streams/:stream_id/…")
// A stream is addressed by its id, never by its key: keys are credentials and
// stay out of paths and logs. The host resolves :stream_id and hands the
// plugin both "stream_id" and "ingest_key"; an unknown id answers 404 without
// calling the plugin. A pattern cannot capture "ingest_key" itself.
#pragma once

#include "core/observer.hpp"

#include <httplib.h>

#include <memory>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <vector>

namespace relay::api {

struct CompiledPluginRoute {
    std::string regex;               // matches the path below the plugin id
    std::vector<std::string> params; // capture names, in capture order
    bool stream = false;             // has :stream_id, which the host resolves
};

// The ingest key of the stream with this id, or nullopt for an unknown id.
using StreamResolver = std::function<std::optional<std::string>(std::int64_t)>;

// Validates a plugin-relative pattern and turns it into a regex. Returns
// nullopt and fills *error (when given) for anything outside the syntax above,
// in particular an absolute "/api/..." path.
std::optional<CompiledPluginRoute> compile_plugin_route(const std::string& pattern,
                                                        std::string* error = nullptr);

// The path segment a plugin's routes live under: the manifest id without
// "openirl." and, for feature plugins, without "feature.". Every other id is
// kept as it is, so protocol plugins stay apart from features and from each
// other (openirl.ingest.rtmp vs openirl.egress.rtmp).
std::string plugin_namespace(const std::string& plugin_id);

// The public path a plugin route is served at (for logs and docs).
std::string plugin_route_path(const std::string& plugin_id, const std::string& pattern);

// Serves the /api/v1/plugins/ namespace. Mounted once, before the listener
// starts, as ordinary built-in routes; plugins then add and replace their
// routes at any time (load, SIGHUP reload) without touching the HTTP server's
// own route table, which is not safe to modify while it is serving.
class PluginRouter {
public:
    // Without a resolver every :stream_id is unknown (404).
    explicit PluginRouter(StreamResolver streams = {}) : streams_(std::move(streams)) {}

    void mount(httplib::Server& server);

    // Adds a route for `plugin_id`; registering the same method + pattern again
    // (a reloaded plugin) replaces the handler. False and *error when the id,
    // method or pattern is rejected, or when another plugin already owns the
    // namespace the id shortens to. Thread-safe.
    bool add(const std::string& plugin_id, const std::string& method,
             const std::string& pattern, core::ApiRouteHandler handler,
             std::string* error = nullptr);

    // Drops every route of `plugin_id` (plugin unloaded). Thread-safe.
    void remove_plugin(const std::string& plugin_id);

private:
    struct Route {
        std::string plugin_id;
        std::string name; // plugin_namespace(plugin_id): the path segment
        std::string method;
        std::string pattern;
        std::regex regex;
        std::vector<std::string> params;
        bool stream = false;
        core::ApiRouteHandler handler;
    };

    void dispatch(const httplib::Request& req, httplib::Response& res);

    StreamResolver streams_;
    std::mutex mutex_;
    std::vector<std::shared_ptr<const Route>> routes_;
};

} // namespace relay::api
