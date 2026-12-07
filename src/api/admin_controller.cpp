#include "api/admin_controller.hpp"

#include "core/actor.hpp"

#include "api/http_server.hpp"
#include "build_info.hpp"
#include "util/time.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>

namespace relay::api {

using nlohmann::json;

namespace {

json mapping_json(const ids::Mapping& m, core::StreamRegistry& registry) {
    auto stream = registry.find_live(m.ingest_key);
    const bool live = stream && stream->has_producer();
    json player_keys = json::array();
    for (std::size_t i = 0; i < m.egress_keys.size(); ++i)
        player_keys.push_back({{"id", i < m.egress_key_ids.size() ? m.egress_key_ids[i] : 0},
                               {"key", m.egress_keys[i]}});
    return json{
        {"id", m.id},
        {"ingest_key", m.ingest_key},
        {"name", m.name},
        {"egress_keys", m.egress_keys},
        {"player_keys", player_keys},
        {"live", live},
        {"players", stream ? stream->consumer_count() : 0},
        {"created_at", m.created_at},
    };
}

std::optional<std::string> opt_iso(const std::optional<std::time_t>& t) {
    if (!t) return std::nullopt;
    return util::iso8601_from_time(*t);
}

void set_json(httplib::Response& res, int status, const json& body) {
    res.status = status;
    res.set_content(body.dump(), "application/json");
}

void set_error(httplib::Response& res, int status, const std::string& code,
               const std::string& message) {
    res.status = status;
    res.set_content(error_body(code, message), "application/json");
}

// What an update changed, for the stream.updated event: the name from and to,
// the egress keys only by how many came and went (they are credentials).
json stream_changes(const ids::Mapping& before, const ids::Mapping& after) {
    json changes = json::object();
    if (before.name != after.name) changes["name"] = {{"from", before.name}, {"to", after.name}};
    const auto count_missing = [](const std::vector<std::string>& from,
                                  const std::vector<std::string>& in) {
        return std::count_if(from.begin(), from.end(), [&](const std::string& k) {
            return std::find(in.begin(), in.end(), k) == in.end();
        });
    };
    const auto added = count_missing(after.egress_keys, before.egress_keys);
    const auto removed = count_missing(before.egress_keys, after.egress_keys);
    if (added || removed) changes["egress_keys"] = {{"added", added}, {"removed", removed}};
    return changes;
}

} // namespace

AdminController::AdminController(core::StreamRegistry& registry, ids::IdRegistry& ids,
                                 ids::ApiKeyStore& keys,
                                 std::shared_ptr<license::LicenseContext> license,
                                 plugin::PluginHost* plugins,
                                 core::EndpointsProvider endpoints,
                                 std::chrono::steady_clock::time_point started,
                                 core::ObserverHub* observers)
    : registry_(registry), ids_(ids), keys_(keys), license_(std::move(license)),
      plugins_(plugins), endpoints_(std::move(endpoints)), started_(started),
      observers_(observers) {}

void AdminController::emit(const std::string& type, std::int64_t stream_id,
                           const std::string& ingest_key, const json& data) const {
    if (observers_)
        observers_->emit(
            core::Event{type, core::current_actor(), stream_id, ingest_key, data.dump()});
}

std::optional<ids::Mapping> AdminController::find_stream(const std::string& id) const {
    const auto parsed = ids::parse_stream_id(id);
    if (!parsed) return std::nullopt;
    return ids_.get_by_id(*parsed);
}

bool AdminController::writes_disabled(httplib::Response& res) const {
    if (registry_.authorizer()->owns_mappings_externally()) {
        set_error(res, 409, "remote_authorizer_active",
                  "stream mappings are owned by the external control plane; local CRUD is read-only");
        return true;
    }
    return false;
}

void AdminController::mount(httplib::Server& server) {
    // Liveness probe — internal listener only; exempt from bearer auth so
    // container healthchecks need no token.
    server.Get("/health", [this](const httplib::Request&, httplib::Response& res) {
        const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::steady_clock::now() - started_)
                                .count();
        set_json(res, 200,
                 json{{"status", "ok"},
                      {"version", std::string(build_info::kVersion)},
                      {"uptime", uptime}});
    });

    // --- system & license ----------------------------------------------------
    server.Get("/api/v1/system", [this](const httplib::Request&, httplib::Response& res) {
        const auto live = registry_.live_snapshot();
        int live_streams = 0, players = 0;
        for (const auto& s : live) {
            if (s.has_producer) ++live_streams;
            players += s.consumers;
        }
        json plugins = json::array();
        if (plugins_) {
            for (const auto& p : plugins_->loaded())
                plugins.push_back({{"id", p.id}, {"name", p.name}, {"version", p.version}});
        }
        // Advertised endpoint (host + per-adapter port and URL template) so the
        // UI builds connection URLs without knowing any protocol.
        json endpoint{{"host", ""}, {"protocols", json::array()}};
        if (endpoints_) {
            const auto info = endpoints_();
            endpoint["host"] = info.host;
            for (const auto& p : info.protocols) {
                endpoint["protocols"].push_back(
                    {{"protocol", p.protocol},
                     {"direction", p.direction},
                     {"port", p.port},
                     {"url_template", p.url_template},
                     {"description", p.description.empty() ? json(nullptr)
                                                            : json(p.description)}});
            }
        }
        const auto status = license_->activation_status();
        set_json(res, 200,
                 json{{"product", std::string(build_info::kProductName)},
                      {"version", std::string(build_info::kVersion)},
                      {"edition", license_->edition()},
                      {"licensed", status.activated},
                      {"entitlements", license_->entitlements()},
                      {"endpoint", std::move(endpoint)},
                      {"usage",
                       {{"ingest_streams", static_cast<int>(ids_.list().size())},
                        {"live_streams", live_streams},
                        {"players", players}}},
                      {"plugins", std::move(plugins)}});
    });

    server.Get("/api/v1/license", [this](const httplib::Request&, httplib::Response& res) {
        const auto credential = license_->credential();
        const auto status = license_->activation_status();
        if (!credential) {
            set_json(res, 200, json{{"present", false}, {"activated", false}});
            return;
        }
        json activation{
            {"url", std::string(build_info::kActivationUrl)},
            {"last_success", opt_iso(status.last_success).value_or("")},
            {"lease_expires_at", opt_iso(status.lease_expires_at).value_or("")},
            {"next_renewal_at", opt_iso(status.next_renewal_at).value_or("")},
            {"last_error", status.last_error.empty() ? json(nullptr) : json(status.last_error)},
        };
        set_json(res, 200,
                 json{{"present", true},
                      {"activated", status.activated},
                      {"customer", credential->customer},
                      {"license_id", credential->license_id},
                      {"edition", credential->edition},
                      {"entitlements", license_->entitlements()},
                      {"seat_cap", credential->seat_cap},
                      {"valid_thru", util::iso8601_from_time(credential->valid_thru)},
                      {"activation", std::move(activation)},
                      {"source", license_->credential_source()}});
    });

    // --- streams (ingest→egress mappings) ------------------------------------
    server.Get("/api/v1/streams", [this](const httplib::Request&, httplib::Response& res) {
        json out = json::array();
        for (const auto& m : ids_.list()) out.push_back(mapping_json(m, registry_));
        set_json(res, 200, out);
    });

    server.Post("/api/v1/streams", [this](const httplib::Request& req, httplib::Response& res) {
        if (writes_disabled(res)) return;
        json body = json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object()) {
            set_error(res, 400, "bad_request", "body must be a JSON object");
            return;
        }
        for (const char* field : {"name", "ingest_key"}) {
            if (body.contains(field) && !body[field].is_string()) {
                set_error(res, 400, "bad_request", std::string(field) + " must be a string");
                return;
            }
        }
        std::vector<std::string> egress;
        if (body.contains("egress_keys")) {
            if (!body["egress_keys"].is_array()) {
                set_error(res, 422, "malformed_key", "egress_keys must be an array");
                return;
            }
            for (const auto& e : body["egress_keys"])
                egress.push_back(e.is_string() ? e.get<std::string>() : "");
        }
        auto result = ids_.create(body.value("name", ""), body.value("ingest_key", ""),
                                  std::move(egress));
        using Error = ids::IdRegistry::CreateResult::Error;
        if (result.error == Error::kMalformed) {
            set_error(res, 422, "malformed_key",
                      "keys must match [A-Za-z0-9._/-], max 512 chars");
            return;
        }
        if (result.error == Error::kConflict) {
            set_error(res, 409, "conflict", "a provided key already exists");
            return;
        }
        emit("stream.created", result.mapping.id, result.mapping.ingest_key,
             {{"name", result.mapping.name}});
        set_json(res, 201, mapping_json(result.mapping, registry_));
    });

    // Streams are addressed by id. The capture is greedy so that every path
    // below /api/v1/streams/ (an old key-style path included) answers with
    // the same not_found error.
    server.Get(R"(/api/v1/streams/(.+))",
               [this](const httplib::Request& req, httplib::Response& res) {
                   const auto m = find_stream(req.matches[1]);
                   if (!m) {
                       set_error(res, 404, "not_found", "unknown stream");
                       return;
                   }
                   set_json(res, 200, mapping_json(*m, registry_));
               });

    server.Patch(R"(/api/v1/streams/(.+))",
                 [this](const httplib::Request& req, httplib::Response& res) {
                     if (writes_disabled(res)) return;
                     json body = json::parse(req.body, nullptr, false);
                     if (body.is_discarded() || !body.is_object()) {
                         set_error(res, 400, "bad_request", "body must be a JSON object");
                         return;
                     }
                     ids::IdRegistry::UpdateSpec spec;
                     if (body.contains("name")) {
                         if (!body["name"].is_string()) {
                             set_error(res, 400, "bad_request", "name must be a string");
                             return;
                         }
                         spec.name = body["name"].get<std::string>();
                     }
                     if (body.contains("egress_keys")) {
                         if (!body["egress_keys"].is_array()) {
                             set_error(res, 422, "malformed_key", "egress_keys must be an array");
                             return;
                         }
                         std::vector<std::string> keys;
                         for (const auto& e : body["egress_keys"])
                             keys.push_back(e.is_string() ? e.get<std::string>() : "");
                         spec.egress_keys = std::move(keys);
                     }
                     const auto before = find_stream(req.matches[1]);
                     if (!before) {
                         set_error(res, 404, "not_found", "unknown stream");
                         return;
                     }
                     const std::string ingest_key = before->ingest_key;
                     auto result = ids_.update(ingest_key, spec);
                     using Error = ids::IdRegistry::CreateResult::Error;
                     if (result.error == Error::kMalformed) {
                         set_error(res, 422, "malformed_key",
                                   "keys must match [A-Za-z0-9._/-], max 512 chars");
                         return;
                     }
                     if (result.error == Error::kConflict) {
                         set_error(res, 409, "conflict", "a provided key already exists");
                         return;
                     }
                     // Keys dropped by the replacement set are revoked at once:
                     // a player connected on one is disconnected now, not on
                     // its next reconnect.
                     const auto& kept = result.mapping.egress_keys;
                     for (const auto& ek : before->egress_keys) {
                         if (std::find(kept.begin(), kept.end(), ek) == kept.end())
                             registry_.revoke_egress(ek);
                     }
                     emit("stream.updated", result.mapping.id, ingest_key,
                          {{"name", result.mapping.name},
                           {"changes", stream_changes(*before, result.mapping)}});
                     set_json(res, 200, mapping_json(result.mapping, registry_));
                 });

    server.Delete(R"(/api/v1/streams/(.+))",
                  [this](const httplib::Request& req, httplib::Response& res) {
                      if (writes_disabled(res)) return;
                      const auto mapping = find_stream(req.matches[1]);
                      if (!mapping || !ids_.remove(mapping->ingest_key)) {
                          set_error(res, 404, "not_found", "unknown stream");
                          return;
                      }
                      const std::string& ingest_key = mapping->ingest_key;
                      // The keys are gone; the live session goes with them.
                      for (const auto& ek : mapping->egress_keys) registry_.revoke_egress(ek);
                      registry_.kick_stream(ingest_key);
                      // Plugins drop what they keep for the id (access rules).
                      emit("stream.deleted", mapping->id, ingest_key, {{"name", mapping->name}});
                      res.status = 204;
                  });

    // --- management API keys --------------------------------------------------
    server.Get("/api/v1/keys", [this](const httplib::Request&, httplib::Response& res) {
        json out = json::array();
        for (const auto& k : keys_.list()) {
            out.push_back({{"id", k.id},
                           {"name", k.name},
                           {"created_at", k.created_at},
                           {"last_used_at",
                            k.last_used_at ? json(*k.last_used_at) : json(nullptr)},
                           {"disabled", k.disabled}});
        }
        set_json(res, 200, out);
    });

    server.Post("/api/v1/keys", [this](const httplib::Request& req, httplib::Response& res) {
        json body = json::parse(req.body, nullptr, false);
        if (body.is_discarded() || !body.is_object() || !body.contains("name") ||
            !body["name"].is_string()) {
            set_error(res, 400, "bad_request", "body must be {\"name\": \"...\"}");
            return;
        }
        ids::ApiKeyStore::Created created;
        try {
            created = keys_.create(body["name"].get<std::string>());
        } catch (const std::runtime_error&) {
            set_error(res, 500, "storage_error", "the key could not be stored");
            return;
        }
        emit("apikey.created", 0, "", {{"id", created.id}, {"name", created.name}});
        set_json(res, 201,
                 json{{"id", created.id},
                      {"name", created.name},
                      {"created_at", created.created_at},
                      {"key", created.plaintext}}); // plaintext shown once
    });

    server.Delete(R"(/api/v1/keys/(\d+))",
                  [this](const httplib::Request& req, httplib::Response& res) {
                      std::int64_t id = 0;
                      const std::string digits = req.matches[1];
                      const auto [end, ec] =
                          std::from_chars(digits.data(), digits.data() + digits.size(), id);
                      if (ec != std::errc{} || end != digits.data() + digits.size() ||
                          !keys_.remove(id)) {
                          set_error(res, 404, "not_found", "unknown key id");
                          return;
                      }
                      emit("apikey.deleted", 0, "", {{"id", id}});
                      res.status = 204;
                  });
}

} // namespace relay::api
