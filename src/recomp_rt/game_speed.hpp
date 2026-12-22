// SPDX-License-Identifier: GPL-3.0-or-later
// Game speed (ADR 0040): keep the title's simulation on real time when the console cannot draw 60 frames a second.
//
// Why. The guest's clock is simulated (Scheduler: time advances with guest work and idle jumps) and the real-time anchor
// only holds a guest that is AHEAD of 60 Hz back (ADR 0031). The title steps its logic in fixed 1/60 s ticks, a fixed
// number per frame (TIMING_AND_THREADS.md section 1, "Frame clock"), so a frame that takes 32 ms of wall time instead of
// 16.7 is a frame of slow motion: rc4 on the console ran the first mission at about 31 frames, one tick each, per wall
// second, 0.52 of real speed. Skipping vblanks would not help: the title does not count elapsed vblanks, it runs its
// tick count.
//
// What. The title's own "2 ticks a frame, presentation interval two" mode (its own full-speed 30 fps, used in a few
// scenes) is driven by game variables (behaviour notes: TIMING_AND_THREADS.md section 1): the tick count the next frame
// runs, the count the current frame runs, and the presentation interval it asks for (4 = ONE_OR_IMMEDIATE,
// 5 = TWO_OR_IMMEDIATE, 7 = no request). Their addresses are title data: they come from the local annotation set
// (data.json names game_ticks_next_frame, game_ticks_this_frame, game_present_request, looked up with
// ngb_rt_data_va by rt_boot); the repository holds none, and without them the controller stays off.
// Once a vblank this controller (guest thread, dispatch context, between frames) measures how long the game's frames
// take on the wall clock and sets the tick count from a time debt (wall periods minus ticks run, carried over, bounded),
// so game time follows real time: N periods of wall time are N ticks. When frames need more than a period it also asks
// for interval two, so a frame that fits 33.3 ms is shown on an exact 30 Hz cadence (and "or immediate" when it is
// late). A request of the title's own (a 2-tick scene) is kept: the controller never runs fewer ticks than it asked.
//
// Modes: Off (the harness and every replay: nothing is read or written), Measure (counts only), Auto (60 when the game
// keeps up, else as many ticks as the wall clock needs, up to max_ticks), Lock30 (always interval two, ticks from the
// wall clock: the "30 (full speed)" frame-rate option). Pure: guest memory and the clock come in through callbacks, so the
// host tests drive it with a synthetic frame loop (tests/recomp_rt/test_game_speed.cpp).
#pragma once
#include <cstdint>

namespace ngb::rt {

enum class GameSpeedMode : uint8_t { Off, Measure, Auto, Lock30 };

struct GameSpeedConfig {
    GameSpeedMode mode = GameSpeedMode::Off;
    // Guest addresses from the local annotation set (0 = unknown: rt_boot keeps the controller off).
    uint32_t ticks_addr = 0;            // game_ticks_next_frame: ticks the next frame runs (title default 1)
    uint32_t ran_addr = 0;              // game_ticks_this_frame: ticks the current frame runs
    uint32_t present_addr = 0;          // game_present_request: interval asked for: 4 one, 5 two, 7 none
    bool addresses_known() const { return ticks_addr && ran_addr && present_addr; }
    uint32_t max_ticks = 4;             // catch-up cap: below 15 frames a second the game slows down instead (no spiral)
    int64_t period_ns = 16'666'667;
    int up_frames = 2;                  // consecutive frames over 1.15 periods before interval two (two ticks or more)
    int down_frames = 45;               // consecutive frames under 0.85 of a period before back to interval one
    // On by default since rc7 (supervisor: stability over reaching 60 quickly; NGB_GAME_SPEED_BACKOFF=0 is the A/B back,
    // the rc6 behaviour): back off the step down to interval one
    // when it does not hold. A GPU-bound scene whose GPU work hides behind interval two (the guest runs ahead, frames
    // measure under 0.85 of a period) drops to interval one, where the GPU cost shows (frames over 1.15 periods), and is
    // back at interval two two frames later: on the host `--load gpu:19:23` model that was a burst of about ten
    // 1-vsync frames every 55, a cadence switch every 1.8 s. With the backoff a return to interval two within
    // backoff_window frames of leaving it doubles the frames needed for the next step down (up to backoff_max_frames, 12 s at 30: the longest a scene that really got light waits to return to 60);
    // backoff_reset_frames at interval one restore down_frames.
    bool down_backoff = true;
    // rc10 (default on; NGB_GAME_SPEED_STEADY=0 is the A/B back to the debt's alternation): a steady tick count instead of the debt's 2/3 alternation. The title draws
    // some layers once per tick, so a count that changes from frame to frame changes the picture (one-frame brightness
    // bumps on the loading screen). The count follows the smoothed periods per frame and changes only after
    // steady_hold frames in a row want another one; game time may drift from the wall clock by the rounding.
    bool steady = true;
    int steady_hold = 30;
    int backoff_window = 120, backoff_max_frames = 360, backoff_reset_frames = 600;
    // rc10.1 (default on; NGB_GAME_SPEED_LIGHT=0 is the A/B back): light scenes (menus, pauses) back to 60 quickly. A frame at
    // interval two that needs at most light_pct % of a period has so much headroom that interval one holds, so light_frames
    // such frames in a row step down even while the backoff asks for more (rc10 console: 4,039 frames at the 360-frame
    // threshold, 12 s at 30 after each heavy stretch). The band between light_pct and 115 % is the hysteresis: a scene that
    // measures there stays where it is. If a light step down does not hold (back at interval two within backoff_window
    // frames: GPU work hidden by interval two), the light path rests for light_cooldown frames at interval two, doubling up
    // to light_cooldown_max, and the rest goes back to light_cooldown when the backoff resets (the scene changed).
    // With `steady`, a cadence change by the hysteresis also sets the tick count at once (1 at 60, 2 at 30): no fast
    // forward for the steady_hold frames the count used to take to follow.
    bool light_down = true;
    int light_pct = 60;
    int light_frames = 20;
    int light_cooldown = 300, light_cooldown_max = 1800;
};

struct GameSpeedStats {
    uint64_t frames = 0;        // guest flips seen
    uint64_t ticks = 0;         // logic ticks those frames ran (ran_addr at each flip)
    uint64_t writes = 0;        // tick-count writes
    uint64_t title_requests = 0;  // times the title changed the tick count itself
    uint32_t ticks_now = 1;     // tick count in effect
    uint32_t last_ran = 0;      // ticks the last frame ran (as the title recorded them)
    uint32_t title_req = 1;     // the title's own request (its last write of the count)
    double debt = 0;            // wall periods minus ticks run (Auto/Lock30)
    uint64_t frames_by_ticks[5] = {};  // frames that ran 1, 2, 3, 4, >4 ticks
    uint64_t backoffs = 0;      // step-down backoffs (down_backoff only)
    uint32_t down_need = 0;     // step-down threshold in effect (down_backoff only)
    uint64_t frames_at_need[4] = {};  // controlled frames with the threshold at 45, 90, 180, >= 360 (down_backoff only)
    uint64_t light_downs = 0;   // step downs to interval one by the light path (light_down only)
    uint64_t light_bounces = 0; // light step downs that did not hold (back at interval two within backoff_window frames)
};

class GameSpeed {
public:
    using Read32 = uint32_t (*)(void* user, uint32_t va);
    using Write32 = void (*)(void* user, uint32_t va, uint32_t v);

    explicit GameSpeed(const GameSpeedConfig& c = GameSpeedConfig()) : c_(c), down_need_(c.down_frames), light_cool_(c.light_cooldown) {}
    const GameSpeedConfig& config() const { return c_; }
    // Mode change (the frame-rate option; applied at the next vblank by the caller). Leaving Auto/Lock30 gives the
    // title its own tick count and interval back.
    void set_mode(GameSpeedMode m, Write32 wr, void* user) {
        if (m == c_.mode) return;
        const bool controlling = c_.mode == GameSpeedMode::Auto || c_.mode == GameSpeedMode::Lock30;
        const bool will = m == GameSpeedMode::Auto || m == GameSpeedMode::Lock30;
        if (controlling && !will && have_ && s_.ticks_now != title_req_) {
            wr(user, c_.ticks_addr, title_req_);
            if (present_two_ && title_req_ < 2) wr(user, c_.present_addr, 4);
            present_two_ = false;
            written_ = title_req_;
            s_.ticks_now = title_req_;
            ++s_.writes;
        }
        c_.mode = m;
        fit_ = over_ = late_ = 0;
        two_ = false;
        down_need_ = c_.down_frames;
        since_down_ = -1;
        light_run_ = light_rest_ = 0;
        light_cool_ = c_.light_cooldown;
        last_down_light_ = false;
        debt_ = 0;
        ema_ = 1.0;
    }
    const GameSpeedStats& stats() const { return s_; }

    // Once per guest vblank, before the title's next frame starts. flips: the guest's cumulative flip count; wall_ns:
    // the wall clock (monotonic); waited_ns: the cumulative time the real-time anchor slept the guest because it was
    // ahead (VblankClock::waited_ns): a frame's cost is its flip-to-flip wall time minus that slack, so a frame held to
    // two vblanks by interval two still shows how much of them it used. Returns the tick count in effect.
    uint32_t on_vblank(uint64_t flips, int64_t wall_ns, int64_t waited_ns, Read32 rd, Write32 wr, void* user) {
        if (c_.mode == GameSpeedMode::Off) return 1;
        if (!have_) {
            have_ = true;
            last_flips_ = flips;
            last_flip_wall_ = wall_ns;
            last_waited_ = waited_ns;
            written_ = rd(user, c_.ticks_addr);
            title_req_ = written_ ? written_ : 1;
            s_.ticks_now = title_req_;
            return s_.ticks_now;
        }
        if (flips > last_flips_) {
            const uint64_t df = flips - last_flips_;
            uint32_t ran = rd(user, c_.ran_addr);
            if (ran == 0 || ran > 64) ran = s_.ticks_now;   // not a tick count (title not in its frame loop yet)
            s_.frames += df;
            s_.ticks += df * ran;
            s_.frames_by_ticks[ran >= 5 ? 4 : ran - 1] += df;
            s_.last_ran = ran;
            // Wall and busy time per frame since the previous flip (several flips in one vblank share them).
            const int64_t span = wall_ns - last_flip_wall_;
            int64_t busy = span - (waited_ns - last_waited_);
            if (busy < 0) busy = 0;
            last_flip_wall_ = wall_ns;
            last_waited_ = waited_ns;
            last_flips_ = flips;
            if (c_.mode != GameSpeedMode::Measure)
                control(span / static_cast<int64_t>(df), busy / static_cast<int64_t>(df), ran, rd, wr, user);
        }
        return s_.ticks_now;
    }

    // Game speed over everything seen: ticks per wall second / 60 needs the wall span; the caller keeps it (see
    // GuestRateTimeline in the game NRO, fed with stats().ticks).

private:
    // wall_ns: the frame's whole flip-to-flip wall time (what game time must cover); busy_ns: that minus the anchor's
    // slack (what the frame really needed; decides the cadence); ran: ticks it ran.
    void control(int64_t wall_ns, int64_t busy_ns, uint32_t ran, Read32 rd, Write32 wr, void* user) {
        // The title changed the count itself (a 2-tick scene starts or ends): remember its request. The title only ever
        // asks for 1 or 2; a larger value that is not ours is one of our own earlier counts the title saved and put back
        // (seen on the harness at a cutscene start), not a request.
        const uint32_t cur = rd(user, c_.ticks_addr);
        if (cur != written_ && (cur == 1 || cur == 2)) {
            title_req_ = cur;
            ++s_.title_requests;
        }
        const double P = static_cast<double>(c_.period_ns);
        // Cadence. Interval two (an exact 30 Hz) only where frames fit it: after up_frames frames in a row between 1.15 and
        // 1.9 periods. Frames over 2.05 periods would wait for a third vblank under interval two (TWO_OR_IMMEDIATE still
        // holds to the vblank grid on the harness: 38 ms frames ran at 20 instead of 26 a second), so two such frames in
        // a row go back to interval one, which presents as soon as a frame is done; the tick count keeps game time right
        // either way. Back to interval one also after down_frames frames in a row under 0.85 of a period (60 again).
        const int64_t Pn = c_.period_ns;
        const bool was_two = two_;
        int snap = 0;   // the hysteresis changed the cadence: 1 (to 60) or 2 (to 30); a late frame's exit is not a snap
        if (busy_ns > Pn * 205 / 100) {
            over_ = fit_ = light_run_ = 0;
            if (two_ && ++late_ >= 2) two_ = false, late_ = 0;
        } else if (busy_ns > Pn * 115 / 100) {
            fit_ = late_ = light_run_ = 0;
            if (!two_ && busy_ns <= Pn * 190 / 100 && ++over_ >= c_.up_frames) two_ = true, over_ = 0, snap = 2;
        } else {
            over_ = late_ = 0;
            if (two_ && busy_ns <= Pn * 85 / 100) {
                // The light path needs the backoff's bookkeeping (its bounce detection): off with NGB_GAME_SPEED_BACKOFF=0.
                const bool light = c_.light_down && c_.down_backoff && busy_ns <= Pn * c_.light_pct / 100;
                light_run_ = light ? light_run_ + 1 : 0;
                if (++fit_ >= (c_.down_backoff ? down_need_ : c_.down_frames)) {
                    two_ = false, fit_ = light_run_ = 0, since_down_ = 0, snap = 1;
                    last_down_light_ = false;
                } else if (light_run_ >= c_.light_frames && light_rest_ == 0) {
                    two_ = false, fit_ = light_run_ = 0, since_down_ = 0, snap = 1;
                    last_down_light_ = true;
                    ++s_.light_downs;
                }
            } else {
                fit_ = light_run_ = 0;
            }
        }
        if (two_ && light_rest_ > 0) --light_rest_;
        if (c_.mode == GameSpeedMode::Lock30) two_ = true;
        if (c_.down_backoff) backoff(was_two);
        // Ticks: game time must cover wall time. The debt is wall periods minus ticks run, carried from frame to frame,
        // so a 42 ms frame (2.5 periods) runs 2 and 3 in turn. A frame counts for max_ticks periods at most (a load or a
        // hitch is not caught up), and the debt is bounded, so a frame never runs more than max_ticks.
        const double cap = static_cast<double>(c_.max_ticks);
        const double ideal = static_cast<double>(wall_ns) / P;
        debt_ += (ideal < cap ? ideal : cap) - static_cast<double>(ran);   // a longer frame (a load) owes max_ticks at most
        if (debt_ > cap) debt_ = cap;
        // Ahead by less than half a tick beyond the dead band at most: a surplus never rounds a steady 2-period frame
        // down to one tick (a visible stutter at the 30 cadence).
        if (debt_ < -1.49) debt_ = -1.49;
        // The count always follows the wall clock (if the title does not honour the interval request in some screen, a
        // 2-tick floor would run it fast); only the title's own request is a floor.
        const uint32_t lo = 1u;
        // The next frame's periods: one at the 60 cadence (a late frame is a one-off), a smoothed average at the 30
        // cadence (a flip seen one vblank early or late makes single spans of 1 and 3 periods around a steady 2). Debt
        // within one tick either way is left alone for the same reason; only what is beyond it is paid. Game time stays
        // within about a tick of the wall clock and a steady cadence runs a steady count.
        // A frame counts for max_ticks periods at most here too (rc11): a wake from sleep, HOME or a long stall is one late frame,
        // not a new cadence; the raw gap would keep the steady count at the cap for dozens of frames (fast forward).
        ema_ += 0.15 * ((ideal < cap ? ideal : cap) - ema_);
        const double owed = debt_ > 1.0 ? debt_ - 1.0 : (debt_ < -1.0 ? debt_ + 1.0 : 0.0);
        const double want = (two_ ? ema_ : 1.0) + owed;
        uint32_t target = want < lo ? lo : static_cast<uint32_t>(want + 0.5);
        if (target < lo) target = lo;
        if (c_.steady && snap && c_.mode != GameSpeedMode::Lock30) {
            // The cadence moved by the hysteresis: the count follows at once (2 ticks at 30, 1 at 60), so the steady_hold
            // frames it takes the smoothed periods to agree are neither slow motion nor fast forward.
            steady_n_ = static_cast<uint32_t>(snap);
            steady_run_ = 0;
            ema_ = static_cast<double>(snap);
        }
        if (c_.steady) {
            uint32_t w = static_cast<uint32_t>(ema_ + 0.5);
            if (w < 1) w = 1;
            if (w > c_.max_ticks) w = c_.max_ticks;
            if (w == steady_n_ || steady_n_ == 0) {
                steady_run_ = 0;
                if (steady_n_ == 0) steady_n_ = w;
            } else if (++steady_run_ >= c_.steady_hold) {
                steady_n_ = w;
                steady_run_ = 0;
            }
            target = steady_n_;
            debt_ = 0;
        }
        if (target > c_.max_ticks) target = c_.max_ticks;
        if (target < title_req_) target = title_req_;
        s_.title_req = title_req_;
        s_.debt = debt_;
        // Interval two while two or more ticks are the rule (two_), else one (unless the title asked for two itself).
        // The title consumes the request (it reads it once and goes back to "none"), so it is asked again every frame
        // while interval two is wanted; one is asked for once when leaving.
        const bool want_two = two_ || title_req_ >= 2;
        if (want_two || present_two_) {
            if (want_two || rd(user, c_.present_addr) != 4) wr(user, c_.present_addr, want_two ? 5 : 4);
            present_two_ = want_two;
        }
        if (target != s_.ticks_now || cur != target) {
            wr(user, c_.ticks_addr, target);
            written_ = target;
            ++s_.writes;
            s_.ticks_now = target;
        }
    }

    // Step-down backoff (GameSpeedConfig::down_backoff): since_down_ counts frames since the last step down to interval
    // one (-1: none pending), down_need_ is the step-down threshold in effect.
    void backoff(bool was_two) {
        if (two_ && !was_two) {   // back up to interval two
            if (since_down_ >= 0 && since_down_ < c_.backoff_window) {
                down_need_ = down_need_ * 2 > c_.backoff_max_frames ? c_.backoff_max_frames : down_need_ * 2;
                ++s_.backoffs;
                if (last_down_light_) {   // the light step down did not hold: rest the light path, longer each time
                    ++s_.light_bounces;
                    light_rest_ = light_cool_;
                    light_cool_ = light_cool_ * 2 > c_.light_cooldown_max ? c_.light_cooldown_max : light_cool_ * 2;
                }
            }
            since_down_ = -1;
            last_down_light_ = false;
        } else if (!two_ && since_down_ >= 0 && ++since_down_ >= c_.backoff_reset_frames) {
            down_need_ = c_.down_frames;   // interval one held: the scene changed
            light_cool_ = c_.light_cooldown;
            since_down_ = -1;
        }
        s_.down_need = static_cast<uint32_t>(down_need_);
        const int lvl = down_need_ >= 8 * c_.down_frames ? 3 : down_need_ >= 4 * c_.down_frames ? 2 : down_need_ >= 2 * c_.down_frames ? 1 : 0;
        ++s_.frames_at_need[lvl];
    }

    GameSpeedConfig c_;
    GameSpeedStats s_;
    uint32_t steady_n_ = 0;
    int steady_run_ = 0;
    bool have_ = false;
    uint64_t last_flips_ = 0;
    int64_t last_flip_wall_ = 0, last_waited_ = 0;
    uint32_t written_ = 0, title_req_ = 1;
    int fit_ = 0, over_ = 0, late_ = 0;
    bool two_ = false, present_two_ = false;
    double debt_ = 0, ema_ = 1.0;
    int down_need_ = 45, since_down_ = -1;
    int light_run_ = 0, light_rest_ = 0, light_cool_ = 300;   // light path: frames in a row, rest left, next rest
    bool last_down_light_ = false;                           // the last step down was by the light path
};

}  // namespace ngb::rt
