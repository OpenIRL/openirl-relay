// Management listener fixture shared by the HTTP test files.
#pragma once

#include "api/admin_controller.hpp"
#include "api/http_server.hpp"
#include "api/plugin_routes.hpp"
#include "core/stream_registry.hpp"
#include "ids/api_key_store.hpp"
#include "ids/id_registry.hpp"
#include "license/license_context.hpp"

#include "test_support.hpp"

#include <httplib.h>

#include <chrono>
#include <memory>
#include <string>

namespace relay::test {

// A management listener as Engine::start wires it: bearer-authed, the real
// AdminController and the plugin namespace mounted before it starts, plugin
// routes added afterwards (plugins load once the listener is up).
struct MgmtListener {
    std::shared_ptr<relay::test::FakeStorage> storage =
        std::make_shared<relay::test::FakeStorage>();
    std::shared_ptr<relay::ids::IdRegistry> ids =
        std::make_shared<relay::ids::IdRegistry>(storage);
    relay::core::StreamRegistry registry{relay::core::StreamRegistry::Options{}, ids};
    relay::ids::ApiKeyStore keys{storage};
    std::string bearer = keys.create("test").plaintext;
    std::shared_ptr<relay::license::LicenseContext> license =
        std::make_shared<relay::license::LicenseContext>();
    relay::core::ObserverHub observers;
    relay::api::AdminController admin{registry,
                                      *ids,
                                      keys,
                                      license,
                                      nullptr,
                                      [] { return relay::core::EndpointsInfo{}; },
                                      std::chrono::steady_clock::now(),
                                      &observers};
    relay::api::PluginRouter plugins{[this](std::int64_t id) -> std::optional<std::string> {
        const auto mapping = ids->get_by_id(id);
        if (!mapping) return std::nullopt;
        return mapping->ingest_key;
    }};
    std::unique_ptr<relay::api::HttpServer> server;

    MgmtListener() {
        ids->create("Camera 1", "live_a", {"play_a"});
        // A legacy path-like key: the reason stream keys may contain '/'.
        ids->create("Camera 2", "publish/live/abc1234", {"play/live/abc1234"});
        relay::api::HttpServer::Options o;
        o.bind = "127.0.0.1";
        o.port = 0;
        o.auth = &keys;
        o.name = "test-mgmt";
        server = std::make_unique<relay::api::HttpServer>(o);
        admin.mount(server->routes());
        plugins.mount(server->routes());
        server->start();
    }

    httplib::Headers headers(bool authed) const {
        httplib::Headers h;
        if (authed) h.emplace("Authorization", "Bearer " + bearer);
        return h;
    }
    httplib::Result get(const std::string& path, bool authed = true) {
        httplib::Client client("127.0.0.1", server->port());
        return client.Get(path, headers(authed));
    }
    httplib::Result post(const std::string& path, bool authed = true) {
        httplib::Client client("127.0.0.1", server->port());
        return client.Post(path, headers(authed), "", "application/json");
    }
    httplib::Result post_json(const std::string& path, const std::string& body,
                              bool authed = true) {
        httplib::Client client("127.0.0.1", server->port());
        return client.Post(path, headers(authed), body, "application/json");
    }
    httplib::Result patch_json(const std::string& path, const std::string& body) {
        httplib::Client client("127.0.0.1", server->port());
        return client.Patch(path, headers(true), body, "application/json");
    }
    httplib::Result del(const std::string& path) {
        httplib::Client client("127.0.0.1", server->port());
        return client.Delete(path, headers(true));
    }
    httplib::Result get_with(const std::string& path, const httplib::Headers& h) {
        httplib::Client client("127.0.0.1", server->port());
        return client.Get(path, h);
    }
};

} // namespace relay::test
