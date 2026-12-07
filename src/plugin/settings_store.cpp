#include "plugin/settings_store.hpp"

#include "api/plugin_routes.hpp"
#include "core/actor.hpp"
#include "util/log.hpp"

#include <nlohmann/json.hpp>

namespace relay::plugin {

bool store_settings(ids::Storage& storage, core::ObserverHub& observers,
                    const std::string& plugin_id, const std::optional<std::string>& document,
                    const std::string& now) {
    if (!storage.store_plugin_settings(plugin_id, document, now)) return false;
    observers.emit(core::Event{document ? "plugin.settings.updated" : "plugin.settings.deleted",
                               core::current_actor(), 0, "",
                               nlohmann::json{{"plugin", plugin_id}}.dump()});
    return true;
}

bool emit_plugin_event(core::ObserverHub& observers,
                       const std::function<std::string(std::int64_t)>& ingest_key_of,
                       const std::string& plugin_id, const std::string& type,
                       std::int64_t stream_id, const std::string& data_json) {
    thread_local int depth = 0;
    if (depth >= kMaxEventDepth) {
        log::for_component("plugin")->warn("{}: event '{}' dropped, raised {} events deep",
                                           plugin_id, type, depth);
        return false;
    }
    ++depth;
    struct Leave {
        ~Leave() { --depth; }
    } leave;
    observers.emit(core::Event{api::plugin_namespace(plugin_id) + "." + type,
                               core::current_actor(), stream_id,
                               stream_id > 0 ? ingest_key_of(stream_id) : "", data_json});
    return true;
}

} // namespace relay::plugin
