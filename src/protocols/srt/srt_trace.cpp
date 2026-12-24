#include "protocols/srt/srt_trace.hpp"

#include <algorithm>
#include <string>

namespace relay::protocols::srt {
namespace {

using std::chrono::duration_cast;
using std::chrono::milliseconds;

std::string at(const std::optional<std::int64_t>& ts) {
    return ts ? fmt::format("{:.3f} s", static_cast<double>(*ts) / 90000.0) : "-";
}

std::int64_t secs(util::MonoClock::duration d) {
    return std::chrono::duration_cast<std::chrono::seconds>(d).count();
}

double mib(std::uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); }

} // namespace

// ---- Incident ---------------------------------------------------------------

bool Incident::add(std::uint64_t count, util::MonoTime now) {
    if (count > 0) {
        if (!open_) open_ = true, count_ = 0, start_ = now;
        count_ += count;
        last_ = now;
        return false;
    }
    if (!open_) return false;
    open_ = false;
    return true;
}

// Counted per check: one that saw something stands for a whole check.
std::int64_t Incident::seconds() const { return secs(last_ - start_ + kTraceCheck); }

// ---- IngestTrace ------------------------------------------------------------

IngestTrace::IngestTrace(std::shared_ptr<spdlog::logger> logger, std::string who,
                         util::MonoTime now)
    : logger_(std::move(logger)), who_(std::move(who)), started_(now), checked_(now),
      last_message_(now) {}

void IngestTrace::message(std::span<const std::uint8_t> data, util::MonoTime now) {
    // The first seconds fill the latency buffer: no gaps in them.
    if (now - started_ >= kTraceSettle && now - last_message_ >= kTraceGap) {
        ++gaps_;
        logger_->debug("publisher {}: no data for {} ms", who_,
                       duration_cast<milliseconds>(now - last_message_).count());
    }
    probe_.feed(data);
    bytes_ += data.size();
    last_message_ = now;
}

void IngestTrace::links(const core::PublisherStats& stats, util::MonoTime now) {
    std::map<std::string, Link> seen;
    for (const auto& p : stats.peers) {
        auto it = links_.find(p.connection_id);
        Link link = it != links_.end() ? it->second : Link{};
        if (it == links_.end())
            logger_->debug("publisher {}: link {} joined ({} links)", who_, p.connection_id,
                           stats.peers.size());
        const bool silent = p.throughput_kbps.value_or(0) == 0;
        if (silent && link.heard && !link.silent) link.silent = true, link.since = now;
        if (!silent && link.silent && now - link.since >= kTraceTrackGone)
            logger_->debug("publisher {}: link {} back after {} s silent", who_,
                           p.connection_id, secs(now - link.since));
        if (!silent) link.heard = true, link.silent = false;
        seen.emplace(p.connection_id, link);
    }
    for (const auto& [id, link] : links_)
        if (!seen.contains(id)) {
            if (link.silent)
                logger_->debug("publisher {}: link {} left after {} s silent ({} links)", who_,
                               id, secs(now - link.since), seen.size());
            else
                logger_->debug("publisher {}: link {} left ({} links)", who_, id, seen.size());
        }
    links_ = std::move(seen);
}

void IngestTrace::track(Track& t, std::uint64_t frames, util::MonoTime now) {
    if (frames > 0) {
        if (t.gone && t.last)
            logger_->debug("publisher {}: {} back after {} s", who_, t.name,
                           secs(now - *t.last));
        t.gone = false;
        t.last = now;
        return;
    }
    // Only while data still comes: a track missing in a stream that flows.
    // A connection gone quiet says so itself ("no data").
    if (t.last && !t.gone && now - *t.last >= kTraceTrackGone &&
        now - last_message_ < kTraceGap) {
        t.gone = true;
        logger_->debug("publisher {}: {} stopped, data still coming (video at {}, audio at {})",
                       who_, t.name, at(last_sample_.video_ts), at(last_sample_.audio_ts));
    }
}

void IngestTrace::settle(std::uint64_t cc, std::uint64_t jumps, std::uint64_t dropped,
                         util::MonoTime now) {
    // An incident goes on while each check sees more; it is told once one
    // sees none.
    if (cc > 0 ? cc_.add(cc, now) : cc_.close(now))
        logger_->debug("publisher {}: {} continuity errors over {} s (TS packets lost)", who_,
                       cc_.count(), cc_.seconds());
    if (jumps > 0 ? jumps_.add(jumps, now) : jumps_.close(now))
        logger_->debug("publisher {}: {} timestamp jumps over {} s, now video at {}, audio at {}",
                       who_, jumps_.count(), jumps_.seconds(), at(last_sample_.video_ts),
                       at(last_sample_.audio_ts));
    if (dropped > 0 ? dropped_.add(dropped, now) : dropped_.close(now))
        logger_->debug("publisher {}: srt dropped {} packets over {} s (too late to recover)",
                       who_, dropped_.count(), dropped_.seconds());
}

void IngestTrace::check(util::MonoTime now, const SRT_TRACEBSTATS* perf) {
    checked_ = now;
    const auto s = probe_.take();
    last_sample_ = s;
    total_.packets += s.packets;
    total_.video_frames += s.video_frames;
    total_.audio_frames += s.audio_frames;
    total_.keyframes += s.keyframes;
    total_.cc_errors += s.cc_errors;
    total_.ts_jumps += s.ts_jumps;

    track(video_, s.video_frames, now);
    track(audio_, s.audio_frames, now);

    std::uint64_t dropped = 0;
    if (perf) {
        if (have_before_)
            dropped = static_cast<std::uint64_t>(
                std::max(0, perf->pktRcvDropTotal - before_.pktRcvDropTotal));
        before_ = *perf;
        have_before_ = true;
    }
    settle(s.cc_errors, s.ts_jumps, dropped, now);
}

void IngestTrace::finish(util::MonoTime now, const SRT_TRACEBSTATS* perf) {
    check(now, perf);
    settle(0, 0, 0, now);
    logger_->debug("publisher {} ended after {} s, last data {} ms before: {:.1f} MiB, "
                   "video {} frames ({} key), audio {} frames, {} gaps, {} continuity errors, "
                   "{} timestamp jumps, srt dropped {}",
                   who_, secs(now - started_),
                   duration_cast<milliseconds>(now - last_message_).count(), mib(bytes_),
                   total_.video_frames,
                   total_.keyframes, total_.audio_frames, gaps_, total_.cc_errors,
                   total_.ts_jumps, have_before_ ? before_.pktRcvDropTotal : 0);
}

// ---- EgressTrace ------------------------------------------------------------

EgressTrace::EgressTrace(std::shared_ptr<spdlog::logger> logger, std::string who,
                         util::MonoTime now)
    : logger_(std::move(logger)), who_(std::move(who)), started_(now), checked_(now),
      last_sent_(now) {}

void EgressTrace::sent(std::size_t bytes, util::MonoTime arrival, util::MonoTime now) {
    if (bytes_ > 0 && now - last_sent_ >= kTraceGap) {
        ++gaps_;
        logger_->debug("player {}: nothing to send for {} ms", who_,
                       duration_cast<milliseconds>(now - last_sent_).count());
    }
    bytes_ += bytes;
    behind_now_ = std::max(behind_now_, duration_cast<milliseconds>(now - arrival));
    last_sent_ = now;
}

void EgressTrace::settle(bool late, std::uint64_t dropped, util::MonoTime now) {
    if (late ? late_.add(1, now) : late_.close(now))
        logger_->debug("player {}: up to {} ms behind the publisher for {} s", who_,
                       behind_max_.count(), late_.seconds());
    if (dropped > 0 ? dropped_.add(dropped, now) : dropped_.close(now))
        logger_->debug("player {}: srt dropped {} packets over {} s (too late to send)", who_,
                       dropped_.count(), dropped_.seconds());
}

void EgressTrace::check(util::MonoTime now, const SRT_TRACEBSTATS* perf) {
    checked_ = now;
    const bool late = behind_now_ >= kTraceBehind;
    if (late) behind_max_ = late_.open() ? std::max(behind_max_, behind_now_) : behind_now_;
    behind_now_ = milliseconds{0};

    std::uint64_t dropped = 0;
    if (perf) {
        if (have_before_)
            dropped = static_cast<std::uint64_t>(
                std::max(0, perf->pktSndDropTotal - before_.pktSndDropTotal));
        before_ = *perf;
        have_before_ = true;
    }
    settle(late, dropped, now);
}

void EgressTrace::finish(util::MonoTime now, std::uint64_t lag_events,
                         const SRT_TRACEBSTATS* perf) {
    check(now, perf);
    settle(false, 0, now);
    logger_->debug("player {} ended after {} s, last sent {} ms before: {:.1f} MiB, {} gaps, "
                   "{} lag events, srt dropped {}",
                   who_, secs(now - started_),
                   duration_cast<milliseconds>(now - last_sent_).count(), mib(bytes_), gaps_,
                   lag_events,
                   have_before_ ? before_.pktSndDropTotal : 0);
}

} // namespace relay::protocols::srt
