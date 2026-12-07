// Stores a plugin's settings document and tells every observer about it.
#pragma once

#include "core/observer.hpp"
#include "ids/storage.hpp"

#include <optional>
#include <string>

namespace relay::plugin {

// Stores `document` as the settings of `plugin_id`, or deletes them when it is
// nullopt, then emits plugin.settings.updated / plugin.settings.deleted. The
// event names the plugin only: any plugin may learn that another plugin's
// settings changed, never what they now say. A failed write emits nothing.
bool store_settings(ids::Storage& storage, core::ObserverHub& observers,
                    const std::string& plugin_id, const std::optional<std::string>& document,
                    const std::string& now);

} // namespace relay::plugin
