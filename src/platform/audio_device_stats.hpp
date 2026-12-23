// SPDX-License-Identifier: GPL-3.0-or-later
// Device-queue accounting for an output device fed by buffer submission (audout on Switch). The AudioPacer counts an
// underrun when its ring cannot cover a request; it cannot see the device's own queue running dry because the feeder
// polled late (a preempted or blocked feeder thread). That gap is silence at the speaker while every pacer counter
// stays clean. This monitor counts it from what the feeder already knows at each poll:
//   - dry polls: polls that found no buffer left in the device (after the first submission): the queue ran empty.
//   - dry_ms: a lower bound of the time the queue was empty: the part of the interval since the previous poll that the
//     buffers queued then could not cover.
//   - the longest interval between two polls, and the fewest buffers found queued.
//   - frames submitted, and (when the device reports it) frames it played against the wall time since the first
//     report: shortfall = wall - played, the output time that was not sound (includes the two clocks' drift).
// Measurement only: it changes nothing in what is submitted. One feeder thread calls poll()/played(); stats() may be
// read from another thread (atomics). Header-only.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

namespace ngb::platform {

class DeviceQueueMonitor {
public:
    struct Stats {
        uint64_t polls = 0, dry_polls = 0, submitted_frames = 0, played_frames = 0;
        int64_t max_poll_gap_ns = 0, dry_ns = 0, wall_ns = 0;
        unsigned min_held = 0;
        bool played_valid = false;
    };
    // buffer_frames: frames per device buffer; rate: frames per second.
    explicit DeviceQueueMonitor(unsigned buffer_frames, unsigned rate = 48000) : buffer_frames_(buffer_frames), rate_(rate) {
        min_held_.store(UINT32_MAX, std::memory_order_relaxed);
    }

    // One feeder poll at now_ns: `held` buffers were still queued in the device before the refill, `submitted` buffers
    // were appended by this poll.
    void poll(int64_t now_ns, unsigned held, unsigned submitted) {
        polls_.fetch_add(1, std::memory_order_relaxed);
        if (primed_) {
            const int64_t gap = now_ns - last_ns_;
            if (gap > max_gap_.load(std::memory_order_relaxed)) max_gap_.store(gap, std::memory_order_relaxed);
            if (held < min_held_.load(std::memory_order_relaxed)) min_held_.store(held, std::memory_order_relaxed);
            if (held == 0) {
                dry_polls_.fetch_add(1, std::memory_order_relaxed);
                // The buffers queued after the previous poll cover at most queued_ * buffer time.
                const int64_t covered = int64_t(queued_) * int64_t(buffer_frames_) * 1000000000ll / int64_t(rate_);
                if (gap > covered) dry_ns_.fetch_add(gap - covered, std::memory_order_relaxed);
            }
        }
        queued_ = held + submitted;
        if (submitted) {
            submitted_.fetch_add(uint64_t(submitted) * buffer_frames_, std::memory_order_relaxed);
            primed_ = true;
        }
        last_ns_ = now_ns;
    }

    // The device's own played-frame counter (cumulative), read at now_ns.
    void played(int64_t now_ns, uint64_t frames) {
        if (!played_seen_) {
            played_seen_ = true;
            played0_ = frames;
            played_t0_ = now_ns;
        }
        played_.store(frames - played0_, std::memory_order_relaxed);
        wall_ns_.store(now_ns - played_t0_, std::memory_order_relaxed);
        played_valid_.store(true, std::memory_order_relaxed);
    }

    Stats stats() const {
        Stats s;
        s.polls = polls_.load(std::memory_order_relaxed);
        s.dry_polls = dry_polls_.load(std::memory_order_relaxed);
        s.submitted_frames = submitted_.load(std::memory_order_relaxed);
        s.played_frames = played_.load(std::memory_order_relaxed);
        s.max_poll_gap_ns = max_gap_.load(std::memory_order_relaxed);
        s.dry_ns = dry_ns_.load(std::memory_order_relaxed);
        s.wall_ns = wall_ns_.load(std::memory_order_relaxed);
        const uint32_t m = min_held_.load(std::memory_order_relaxed);
        s.min_held = m == UINT32_MAX ? 0 : m;
        s.played_valid = played_valid_.load(std::memory_order_relaxed);
        return s;
    }

    // "AUDIO_DEV polls=.. dry_polls=.. dry_ms=.. min_held=.. max_poll_gap_ms=.. submitted_ms=.. played_ms=.. wall_ms=..
    // shortfall_ms=..": played_ms / wall_ms / shortfall_ms are -1 while the device has not reported a played count.
    static std::string format(const Stats& s, unsigned rate = 48000) {
        const double fms = 1000.0 / double(rate);
        const double played = s.played_valid ? double(s.played_frames) * fms : -1.0;
        const double wall = s.played_valid ? double(s.wall_ns) / 1e6 : -1.0;
        char b[320];
        std::snprintf(b, sizeof b,
                      "AUDIO_DEV polls=%llu dry_polls=%llu dry_ms=%.1f min_held=%u max_poll_gap_ms=%.1f submitted_ms=%.1f "
                      "played_ms=%.1f wall_ms=%.1f shortfall_ms=%.1f",
                      static_cast<unsigned long long>(s.polls), static_cast<unsigned long long>(s.dry_polls),
                      double(s.dry_ns) / 1e6, s.min_held, double(s.max_poll_gap_ns) / 1e6, double(s.submitted_frames) * fms,
                      played, wall, s.played_valid ? wall - played : -1.0);
        return b;
    }

private:
    const unsigned buffer_frames_, rate_;
    // Feeder thread only.
    bool primed_ = false, played_seen_ = false;
    int64_t last_ns_ = 0, played_t0_ = 0;
    uint64_t played0_ = 0;
    unsigned queued_ = 0;
    std::atomic<uint64_t> polls_{0}, dry_polls_{0}, submitted_{0}, played_{0};
    std::atomic<int64_t> max_gap_{0}, dry_ns_{0}, wall_ns_{0};
    std::atomic<uint32_t> min_held_{0};
    std::atomic<bool> played_valid_{false};
};

}  // namespace ngb::platform
