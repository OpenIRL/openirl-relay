#include "core/streamid.hpp"

namespace relay::core {
namespace {

constexpr std::size_t kMaxKeyLen = 512;

bool allowed_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '.' || c == '_' || c == '-' || c == '/';
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' ||
                          s.front() == '\n'))
        s.remove_prefix(1);
    while (!s.empty() &&
           (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

} // namespace

bool is_valid_key(std::string_view key) {
    if (key.empty() || key.size() > kMaxKeyLen) return false;
    for (char c : key)
        if (!allowed_char(c)) return false;
    return true;
}

std::optional<NormalizedStreamId> normalize_streamid(std::string_view raw) {
    std::string_view s = trim(raw);
    if (s.empty()) return std::nullopt;

    NormalizedStreamId out;

    constexpr std::string_view kAccessControlPrefix = "#!::";
    if (s.substr(0, kAccessControlPrefix.size()) == kAccessControlPrefix) {
        s.remove_prefix(kAccessControlPrefix.size());
        // key1=value1,key2=value2,...
        std::string_view resource;
        while (!s.empty()) {
            const std::size_t comma = s.find(',');
            const std::string_view item = s.substr(0, comma);
            const std::size_t eq = item.find('=');
            if (eq == std::string_view::npos || eq == 0) return std::nullopt;
            const std::string_view k = item.substr(0, eq);
            const std::string_view v = item.substr(eq + 1);
            if (k == "r") {
                resource = v;
            } else if (k == "m") {
                if (v == "publish") out.mode = StreamIdMode::kPublish;
                else if (v == "request") out.mode = StreamIdMode::kRequest;
                else return std::nullopt; // unknown mode: fail closed
            }
            // other access-control keys (u=, h=, s=, t=, ...) are ignored
            if (comma == std::string_view::npos) break;
            s.remove_prefix(comma + 1);
        }
        if (resource.empty()) return std::nullopt;
        out.key = std::string(trim(resource));
    } else {
        out.key = std::string(s);
    }

    if (!is_valid_key(out.key)) return std::nullopt;
    return out;
}

} // namespace relay::core
