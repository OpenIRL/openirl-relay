// What the host announces on a plugin's behalf: a change to its settings, and
// the events a plugin raises itself (RelayHostApi::emit_event).
#pragma once

#include "core/observer.hpp"
#include "ids/storage.hpp"

#include <cstdint>
#include <functional>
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

// How deep events raised while handling an event may nest; deeper ones are
// dropped, so plugins answering each other cannot loop forever.
inline constexpr int kMaxEventDepth = 4;

// Emits a plugin's own event as "<plugin namespace>.<type>" (the namespace its
// routes live under: openirl.feature.access_control -> access_control), with
// the actor of the request being served and the stream's ingest key for
// observers that match stats samples ("" when the stream is gone). `type` and
// `data_json` are validated by the bridge. False when dropped for depth.
bool emit_plugin_event(core::ObserverHub& observers,
                       const std::function<std::string(std::int64_t)>& ingest_key_of,
                       const std::string& plugin_id, const std::string& type,
                       std::int64_t stream_id, const std::string& data_json);

} // namespace relay::plugin
