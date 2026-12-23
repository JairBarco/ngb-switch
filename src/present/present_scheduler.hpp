// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch present: one presentation scheduler (RC12-SPEC 6.1). Pure decision logic: no libnx, no Vulkan, no clock of
// its own. The console loop calls on_vsync() once per display vsync and does what the decision says; the host tests and
// scripts drive it with synthetic or recorded flip times. Not wired into the console loop yet (no behaviour change).
//
// What it owns, in one place:
// - The display's vsync count is the only presentation clock. A present happens on a vsync or not at all; nothing here
//   sleeps or adds a host wait on top of the vsync wake.
// - Which game frame is shown: always the newest finished one. Older finished frames that were never shown are counted
//   as dropped, a present with nothing new as a repeat. Repeats are never progress (unique / repeat accounting).
// - The cadence: one new frame per vsync at 60, one per two vsyncs while the game itself runs at 30 (CadenceFollow, with
//   its dwell and bounce back-off).
// - The slot phase at the 30 cadence. With a fixed "every second vsync" grid, a game frame that lands just after its
//   slot waits two vsyncs, and with timing noise around the slot the display alternates 1 / 3 vsyncs (or 2 / 4) at a
//   steady 30 flips a second. Here a slot with no new frame is given up at the next vsync that has one, and the grid
//   moves to that vsync (a re-phase): one frame is on screen for three vsyncs, and from then on frames arrive about one
//   vsync before their slot, so the same noise no longer crosses it. Re-phases are rate-limited (rephase_min_slots).
// - How long the previous frame may still be waited for after the vsync wake (the grace, as present::GraceWindow): only
//   reported as a number the caller may wait, bounded, and only when the cadence was being kept.
// - The lead it wants: the time between a frame becoming ready and its slot, smoothed, for the guest vblank anchor
//   (present::PhaseLock) to steer by. One clock steers the other; the two are never waited for in series.
#pragma once
#include <cstdint>

#include "cadence_follow.hpp"

namespace ngb::present {

struct PresentSchedulerConfig {
    std::int64_t period_ns = 16'666'667;
    int profile_interval = 1;          // 1: a 60 fps target (the follower may ask for 2); 2: a 30 fps profile
    bool follow = true;                // follow the game's cadence under a 60 target
    bool rephase = true;               // move the 30 grid to the game's flips
    int rephase_min_slots = 8;         // at least this many slots between two re-phases
    std::int64_t grace_ns = 0;         // 0: never wait after the wake
    int grace_arm_streak = 2;          // slots in a row with a new frame before the grace is offered
    CadenceFollowConfig cadence;
};

struct PresentDecision {
    enum class Act : std::uint8_t {
        Skip,      // not a slot: do not present on this vsync (the display holds the frame)
        Present,   // present; `fresh` says whether a new game frame goes in
        Wait,      // a slot with no new frame while the cadence was kept: the caller may wait up to grace_ns for one,
                   // then calls after_grace()
    };
    Act act = Act::Skip;
    bool fresh = false;
    std::int64_t grace_ns = 0;
    int interval = 1;        // the cadence in force (vsyncs per new frame)
    bool rephased = false;   // this present moved the 30 grid
};

struct PresentSchedulerStats {
    std::uint64_t vsyncs = 0, presents = 0, unique = 0, repeats = 0, dropped = 0;
    std::uint64_t held[6] = {};   // new frames by the vsyncs the frame before them stayed on screen: [1]..[4], [5] = 5 or more
    std::uint64_t rephases = 0, grace_offers = 0, grace_hits = 0, cadence_changes = 0;
    std::uint64_t repeat_run = 0, repeat_run_max = 0;   // presents (or slots) in a row without a new frame
};

class PresentScheduler {
public:
    explicit PresentScheduler(PresentSchedulerConfig c = PresentSchedulerConfig()) : cfg_(c), follow_(c.cadence) {
        follow_.set_enabled(c.follow && c.profile_interval == 1);
        interval_ = c.profile_interval == 2 ? 2 : 1;
    }
    const PresentSchedulerConfig& config() const { return cfg_; }
    const PresentSchedulerStats& stats() const { return st_; }
    int interval() const { return interval_; }
    // The menu opened, the guest parked, the profile or the backend changed: the profile's cadence, clean streaks.
    void reset() {
        follow_.reset();
        interval_ = cfg_.profile_interval == 2 ? 2 : 1;
        since_slot_ = interval_;
        streak_ = 0;
        slots_since_rephase_ = cfg_.rephase_min_slots;
    }
    // One display vsync at t_ns. frames_done: game frames finished so far (monotonic); newest_ready_ns: when the newest
    // of them became ready (for the lead; 0 = unknown).
    PresentDecision on_vsync(std::int64_t t_ns, std::uint64_t frames_done, std::int64_t newest_ready_ns = 0) {
        ++st_.vsyncs;
        ++since_shown_;
        ++since_slot_;
        const std::uint64_t d_new = frames_done > seen_ ? frames_done - seen_ : 0;
        seen_ = frames_done;
        if (follow_.update(static_cast<double>(t_ns) / 1e6, d_new)) {
            ++st_.cadence_changes;
            interval_ = follow_.interval();
            since_slot_ = interval_;   // the next vsync is a slot at the new cadence
            streak_ = 0;
        }
        PresentDecision d;
        d.interval = interval_;
        const bool have = frames_done > shown_;
        const bool slot = since_slot_ >= interval_;
        if (!slot) {
            // Between two slots of the 30 grid. A slot that went by empty is given up here when a frame is ready now.
            if (cfg_.rephase && missed_slot_ && have && slots_since_rephase_ >= cfg_.rephase_min_slots) {
                d.rephased = true;
                ++st_.rephases;
                slots_since_rephase_ = 0;
                return present(d, t_ns, frames_done, newest_ready_ns);
            }
            return d;   // Skip
        }
        if (have) return present(d, t_ns, frames_done, newest_ready_ns);
        if (cfg_.grace_ns > 0 && streak_ >= cfg_.grace_arm_streak && !waiting_) {
            waiting_ = true;
            ++st_.grace_offers;
            d.act = PresentDecision::Act::Wait;
            d.grace_ns = cfg_.grace_ns;
            --since_slot_;   // still the same slot when after_grace() answers
            --since_shown_;
            --st_.vsyncs;
            return d;
        }
        return present(d, t_ns, frames_done, newest_ready_ns);
    }
    // The answer to a Wait: the frames finished now (after waiting at most grace_ns from the wake at t_ns).
    PresentDecision after_grace(std::int64_t t_ns, std::uint64_t frames_done, std::int64_t newest_ready_ns = 0) {
        waiting_ = false;
        ++st_.vsyncs;
        ++since_shown_;
        ++since_slot_;
        PresentDecision d;
        d.interval = interval_;
        if (frames_done > shown_) ++st_.grace_hits;
        else streak_ = 0;   // an empty wait: not offered again until the cadence is back
        return present(d, t_ns, frames_done, newest_ready_ns);
    }
    // Smoothed time between a frame becoming ready and the vsync that showed it, ns (0 until measured). The guest vblank
    // anchor steers this towards its target (PhaseLock); the scheduler itself never waits for it.
    std::int64_t lead_ns() const { return static_cast<std::int64_t>(lead_); }

private:
    PresentDecision present(PresentDecision d, std::int64_t t_ns, std::uint64_t frames_done, std::int64_t ready_ns) {
        d.act = PresentDecision::Act::Present;
        d.fresh = frames_done > shown_;
        ++st_.presents;
        if (d.fresh) {
            ++st_.unique;
            st_.dropped += frames_done - shown_ - 1;
            shown_ = frames_done;
            ++st_.held[since_shown_ < 1 ? 1 : since_shown_ > 5 ? 5 : since_shown_];
            since_shown_ = 0;
            st_.repeat_run = 0;
            ++streak_;
            missed_slot_ = false;
            if (ready_ns > 0 && t_ns >= ready_ns) lead_ += 0.1 * (static_cast<double>(t_ns - ready_ns) - lead_);
        } else {
            ++st_.repeats;
            if (++st_.repeat_run > st_.repeat_run_max) st_.repeat_run_max = st_.repeat_run;
            streak_ = 0;
            missed_slot_ = interval_ == 2;   // an empty slot of the 30 grid: the next vsync with a frame may take it
        }
        since_slot_ = 0;
        ++slots_since_rephase_;
        return d;
    }

    PresentSchedulerConfig cfg_;
    CadenceFollow follow_;
    PresentSchedulerStats st_;
    int interval_ = 1, since_slot_ = 1, since_shown_ = 0, streak_ = 0, slots_since_rephase_ = 1 << 20;
    std::uint64_t seen_ = 0, shown_ = 0;
    bool missed_slot_ = false, waiting_ = false;
    double lead_ = 0;
};

}  // namespace ngb::present
