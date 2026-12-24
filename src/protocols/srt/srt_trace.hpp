// The debug log of one SRT connection. It writes only when something happens:
// data or video stops and comes back, packets are lost or dropped, timestamps
// jump, a bonded link joins, falls silent or leaves; one line per incident,
// however long it lasts, and one summary when the connection ends. Off unless
// the log level is debug. Names connections by socket and stream id, never by
// key or address.
#pragma once

#include "core/stats.hpp"
#include "media/mpegts.hpp"
#include "util/time.hpp"

#include <spdlog/spdlog.h>
#include <srt/srt.h>

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace relay::protocols::srt {

// How often the counters are looked at.
inline constexpr auto kTraceCheck = std::chrono::seconds(1);
// Silence this long counts as a gap.
inline constexpr auto kTraceGap = std::chrono::milliseconds(1000);
// A track missing this long counts as stopped.
inline constexpr auto kTraceTrackGone = std::chrono::seconds(2);
// A player this far behind the publisher counts as late.
inline constexpr auto kTraceBehind = std::chrono::milliseconds(500);
// Gaps this early belong to the start (the latency buffer filling).
inline constexpr auto kTraceSettle = std::chrono::seconds(5);

// Something that goes wrong for a while: told once, when it is over.
class Incident {
public:
    // This check's count; true when an incident just ended (nothing this time).
    bool add(std::uint64_t count, util::MonoTime now);
    // Ends an open incident; true when there was one.
    bool close(util::MonoTime now) { return add(0, now); }
    std::uint64_t count() const { return count_; }
    std::int64_t seconds() const;
    bool open() const { return open_; }

private:
    bool open_ = false;
    std::uint64_t count_ = 0;
    util::MonoTime start_{};
    util::MonoTime last_{};
};

// What a publisher sent in.
class IngestTrace {
public:
    IngestTrace(std::shared_ptr<spdlog::logger> logger, std::string who, util::MonoTime now);

    void message(std::span<const std::uint8_t> data, util::MonoTime now);
    // The bonded links as the stats saw them.
    void links(const core::PublisherStats& stats, util::MonoTime now);
    bool due(util::MonoTime now) const { return now - checked_ >= kTraceCheck; }
    // `perf`: the SRT totals now, or null when the socket gave none.
    void check(util::MonoTime now, const SRT_TRACEBSTATS* perf);
    // The connection ended: what is still open, and the summary.
    void finish(util::MonoTime now, const SRT_TRACEBSTATS* perf);

private:
    struct Track {
        const char* name;
        std::optional<util::MonoTime> last; // when a frame came last
        bool gone = false;
    };
    struct Link {
        bool heard = false; // carried data once: a new link starts at 0 kbps
        bool silent = false;
        util::MonoTime since{};
    };
    void track(Track& t, std::uint64_t frames, util::MonoTime now);
    // Tell the incidents that ended (all of them when the connection did).
    void settle(std::uint64_t cc, std::uint64_t jumps, std::uint64_t dropped,
                util::MonoTime now);

    std::shared_ptr<spdlog::logger> logger_;
    std::string who_;
    media::TsProbe probe_;
    util::MonoTime started_;
    util::MonoTime checked_;
    util::MonoTime last_message_;
    std::uint64_t bytes_ = 0;
    Track video_{"video", std::nullopt, false};
    Track audio_{"audio", std::nullopt, false};
    media::TsSample last_sample_; // for the timestamps in the lines
    media::TsSample total_;
    SRT_TRACEBSTATS before_{};
    bool have_before_ = false;
    Incident dropped_, cc_, jumps_;
    std::uint64_t gaps_ = 0;
    std::map<std::string, Link> links_;
};

// What a player was sent.
class EgressTrace {
public:
    EgressTrace(std::shared_ptr<spdlog::logger> logger, std::string who, util::MonoTime now);

    // A unit went out; `arrival` is when it came in from the publisher.
    void sent(std::size_t bytes, util::MonoTime arrival, util::MonoTime now);
    bool due(util::MonoTime now) const { return now - checked_ >= kTraceCheck; }
    void check(util::MonoTime now, const SRT_TRACEBSTATS* perf);
    void finish(util::MonoTime now, std::uint64_t lag_events, const SRT_TRACEBSTATS* perf);

private:
    void settle(bool late, std::uint64_t dropped, util::MonoTime now);

    std::shared_ptr<spdlog::logger> logger_;
    std::string who_;
    util::MonoTime started_;
    util::MonoTime checked_;
    util::MonoTime last_sent_;
    std::uint64_t bytes_ = 0;
    std::uint64_t gaps_ = 0;
    std::chrono::milliseconds behind_now_{0}; // most behind since the last check
    std::chrono::milliseconds behind_max_{0}; // most behind in this incident
    SRT_TRACEBSTATS before_{};
    bool have_before_ = false;
    Incident dropped_, late_;
};

} // namespace relay::protocols::srt
