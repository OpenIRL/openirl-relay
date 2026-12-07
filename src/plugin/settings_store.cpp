#include "plugin/settings_store.hpp"

#include "core/actor.hpp"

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

} // namespace relay::plugin
