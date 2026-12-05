// Monotonic + wall clock helpers.
#pragma once

#include <chrono>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>

namespace relay::util {

using MonoClock = std::chrono::steady_clock;
using MonoTime  = MonoClock::time_point;

inline MonoTime mono_now() { return MonoClock::now(); }

inline std::int64_t mono_ms(MonoTime t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
}

// Wall clock as ISO-8601 UTC ("2026-07-06T10:00:00Z").
inline std::string iso8601_now() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

inline std::string iso8601_from_time(std::time_t t) {
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

// Parse ISO-8601 UTC ("2026-01-01T00:00:00Z"). Only the Z (UTC) form is
// accepted — the license artifacts are always minted in UTC.
inline std::optional<std::time_t> parse_iso8601(const std::string& s) {
    std::tm tm{};
    const char* end = ::strptime(s.c_str(), "%Y-%m-%dT%H:%M:%SZ", &tm);
    if (end == nullptr || *end != '\0') return std::nullopt;
    const std::time_t t = ::timegm(&tm);
    if (t == static_cast<std::time_t>(-1)) return std::nullopt;
    // timegm normalizes (Feb 30 -> Mar 2); a date that moved did not exist.
    if (iso8601_from_time(t) != s) return std::nullopt;
    return t;
}

} // namespace relay::util
