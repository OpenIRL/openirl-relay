// streamid normalization shared by every adapter.
#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace relay::core {

enum class StreamIdMode {
    kUnspecified, // bare key, no mode hint
    kPublish,     // m=publish
    kRequest,     // m=request
};

struct NormalizedStreamId {
    std::string key;
    StreamIdMode mode = StreamIdMode::kUnspecified;
};

// Normalize a raw streamid to the canonical key:
//  - trim surrounding whitespace, reject empty
//  - parse the SRT access-control convention "#!::r=<key>,m=<mode>,..."
//    (resource `r` -> key, `m` -> mode hint); a bare string is the key verbatim
//  - allowed characters: [A-Za-z0-9._\-/]; anything else -> reject (fail closed)
//  - length bound: <= 512 bytes after normalization
// nullopt = reject the connection.
std::optional<NormalizedStreamId> normalize_streamid(std::string_view raw);

// True if `key` satisfies the canonical-key rules (used to validate keys
// supplied through the management API).
bool is_valid_key(std::string_view key);

} // namespace relay::core
