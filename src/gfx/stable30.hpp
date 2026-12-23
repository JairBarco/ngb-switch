// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: "Stable 30", an opt-in graded quality controller on the measured frame time (docs/perf/QUALITY_KNOBS.md
// section 5). Pure logic, no Vulkan, no libnx, header only.
//
// The goal is that no presented gameplay frame takes longer than a 30 fps slot (33.3 ms). The controller is fed one sample
// per presented gameplay frame (the present-to-present interval, the busiest thread's CPU time and the GPU time over it)
// and closes a window about once a second. Frames that missed their slot make it step DOWN one level, in a fixed order of
// renderer-only knobs; a long clean stretch with headroom makes it step back UP, with the same undo lockout as dynamic
// resolution so it cannot oscillate. Steps that bought nothing (frames late for a reason no renderer knob reaches) are
// undone. It never touches game logic, guest timing or the frame-rate lock.
//
//   level 0  the preset as chosen (dynamic resolution runs as usual)
//   level 1  render scale pinned to the dynamic-resolution floor of the preset
//   level 2  MSAA off (only once the pipelines at 1x are prewarmed: the caller says so through set_available)
//   level 3  cheaper shadows: one compare per shadow lookup instead of the 2x2 PCF
//   level 4  sub-native render scale (kStable30SubNativeScale) with the FSR1 upscaler engaged
//   level 5  cheaper texture filtering: the preset's anisotropy off (the title's own trilinear stays)
//
// A level whose knob would change nothing for the profile in force (MSAA already off, no anisotropy, ...) is skipped.
#pragma once
#include <algorithm>
#include <cstdio>
#include <string>

#include "nv_renderer.hpp"

namespace ngb::gfx {

constexpr int kStable30Levels = 6;                  // 0..5
constexpr double kStable30SubNativeScale = 0.667;   // level 4: 320 lines, upscaled with FSR1
constexpr const char* kStable30LevelNames[kStable30Levels] = {"preset", "scale floor", "MSAA off", "shadows 1 tap",
                                                              "sub-native + FSR 1", "filtering 1x"};

struct Stable30Config {
    double late_ms = 36.0;         // a presented frame longer than this missed its 30 fps slot (33.3 ms plus jitter)
    // A late frame followed at once by one shorter than this is a judder pair (3 vblanks then 1: the frame was a few ms
    // past its vblank and the next one caught up, two frames in two slots). No renderer knob moves that, so the pair
    // does not count towards a step (it is counted as judder=).
    double pair_ms = 25.0;
    double window_ms = 1000;       // one decision window
    int min_frames = 5;            // a window with fewer gameplay frames is dropped (loading, menu, a paused game)
    double down_share = 0.10;      // step down when at least this share of a window's frames is late ...
    int down_windows = 2;          // ... for this many windows in a row
    double jump_share = 0.50;      // or at once when one window is this bad
    // Quality knobs only buy GPU time. A late window whose GPU time per frame is under this is CPU bound (guest or
    // render thread): stepping down would cost image quality for nothing, so it is only counted. The default sits just
    // under the console's GPU knee (about 20 ms per flip, where the render thread starts to wait on fences: dyn_res.hpp
    // kDynResGpuKneeMs). 0: no gate. A window without a GPU time (no timestamps) passes the gate.
    double gpu_gate_ms = 18.0;
    // rc11c: the window mean hides spikes (console diag-007: late windows at a mean of 11-14 ms per flip whose late
    // frames carried 42-75 ms of GPU work). A late frame whose own GPU time is at least this passes the gate for its
    // window whatever the mean. 0: the mean only (rc11).
    double late_gpu_ms = 25.0;
    double up_work_ms = 25.0;      // step up when no frame was late and the busiest stage stayed under this ...
    // rc11c: "no frame late" never happens where the game's own 3-vblank / 1-vblank judder leaves a late frame now and
    // then, so a level could stay for the rest of a run. A window whose late share is at most this counts as clean
    // (0.04: one late frame in a 30-frame window). 0: none at all (rc11).
    double up_share = 0.04;
    int up_windows = 10;           // ... for this many windows in a row
    double cooldown_ms = 2000;     // no change sooner than this after the previous one
    double up_lockout_ms = 20000;  // a step up undone within this time locks step-ups out this long (doubles, capped)
    double max_lockout_ms = 600000;
    // Did the steps help? A run of steps down is checked this many windows after its last step: it helped when the late
    // share fell to verify_share of what it was when the run began, or the mean frame time to verify_ms of it. If
    // neither (the frames are late for a reason no renderer knob reaches), the level the run began at is restored and
    // steps down wait down_lockout_ms (doubles each time in a row, capped at max_lockout_ms).
    int verify_windows = 6;
    double verify_share = 0.67, verify_ms = 0.90;
    double down_lockout_ms = 60000;
    // rc11c (docs/research/NEXT.md item 1): a run that passed its check keeps earning its place. Every hold_windows
    // windows at a level below the one the run began at, the same test runs on those windows; when it fails the mode
    // goes back up one level and steps down wait (the same doubling lockout). 0: one check only (rc11).
    int hold_windows = 10;
};

// One presented gameplay frame.
struct Stable30Frame {
    double frame_ms = 0;   // present-to-present interval
    double cpu_ms = 0;     // the busiest CPU thread over it (0: unknown)
    double gpu_ms = 0;     // GPU time over it (0: unknown)
};

class Stable30Controller {
public:
    explicit Stable30Controller(Stable30Config c = Stable30Config()) : cfg_(c) {}
    const Stable30Config& config() const { return cfg_; }
    // Bit n set: level n changes something for the profile in force (bit 0 is always taken as set). A level that stops
    // being available while in force is left at the next decision. Does not reset the history.
    void set_available(unsigned mask) {
        avail_ = mask | 1u;
        if (!(avail_ >> level_ & 1u)) level_ = below(level_);
    }
    unsigned available() const { return avail_; }
    // No step up while set (the caller's reason: a step that would turn MSAA back on before its pipelines are built).
    void set_up_blocked(bool b) { up_blocked_ = b; }
    // A new profile (settings applied, dock change) or the mode turned on: level 0, clean history; the counters stay.
    void reset() {
        level_ = 0;
        over_ = under_ = 0;
        win_ = Window();
        last_change_ = last_up_ = lock_until_ = -1e18;
        lockout_ = 0;
        last_was_up_ = false;
        win_start_ = last_tick_ = -1;
        run_from_ = -1;
        run_checked_ = false;
        down_lockout_ = 0;
        down_lock_until_ = -1e18;
    }
    // One presented gameplay frame. Frames outside gameplay (menu, loading, a parked guest) are simply not fed.
    void frame(const Stable30Frame& f) {
        ++win_.frames;
        ++frames_;
        win_.frame_ms += f.frame_ms;
        if (f.frame_ms > cfg_.late_ms) {
            ++win_.late;
            ++late_frames_;
            if (cfg_.late_gpu_ms > 0 && f.gpu_ms >= cfg_.late_gpu_ms) ++win_.late_gpu;
            prev_late_ = true;
        } else {
            if (prev_late_ && f.frame_ms < cfg_.pair_ms) {
                if (win_.late > 0) --win_.late;
                ++judder_pairs_;
            }
            prev_late_ = false;
        }
        if (f.gpu_ms > 0) {
            win_.gpu_ms += f.gpu_ms;
            ++win_.gpu_n;
        }
        const double work = std::max(f.cpu_ms, f.gpu_ms);
        if (work > 0) {
            win_.work_ms += work;
            ++win_.work_n;
        }
    }
    // Call often (every presented frame or loop pass) with the wall clock. True when the level changed; level() is the
    // one to apply.
    bool tick(double now_ms) {
        if (last_tick_ >= 0 && now_ms > last_tick_) time_at_[level_] += now_ms - last_tick_;
        last_tick_ = now_ms;
        if (win_start_ < 0) win_start_ = now_ms;
        if (now_ms - win_start_ < cfg_.window_ms) return false;
        const Window w = win_;
        win_ = Window();
        win_start_ = now_ms;
        if (w.frames < cfg_.min_frames) return false;   // not gameplay: no decision, the streaks stand
        ++windows_;
        const double share = static_cast<double>(w.late) / w.frames;
        const double gpu = w.gpu_n ? w.gpu_ms / w.gpu_n : 0, work = w.work_n ? w.work_ms / w.work_n : 0;
        const bool late = share >= cfg_.down_share;
        const bool gpu_bound = cfg_.gpu_gate_ms <= 0 || w.gpu_n == 0 || gpu >= cfg_.gpu_gate_ms || w.late_gpu > 0;
        if (late && w.late_gpu > 0 && w.gpu_n && gpu < cfg_.gpu_gate_ms) ++spike_windows_;
        if (late) ++late_windows_;
        if (late && !gpu_bound) ++cpu_bound_windows_;
        over_ = late && gpu_bound ? over_ + 1 : 0;
        under_ = (w.late == 0 || share <= cfg_.up_share) && (w.work_n == 0 || work < cfg_.up_work_ms) ? under_ + 1 : 0;
        const double frame_ms = w.frame_ms / w.frames;
        if (run_from_ >= 0) {   // a run of steps down under check: the windows since its last step
            ++run_n_;
            run_share_ += share;
            run_ms_ += frame_ms;
        }
        if (now_ms - last_change_ < cfg_.cooldown_ms) return false;
        const int down = above(level_), up = below(level_);
        if (down != level_ && now_ms >= down_lock_until_ && (over_ >= cfg_.down_windows || (over_ > 0 && share >= cfg_.jump_share))) {
            if (last_was_up_ && now_ms - last_up_ < cfg_.up_lockout_ms) {   // the step up did not hold: wait longer next time
                lockout_ = std::min(cfg_.max_lockout_ms, lockout_ > 0 ? lockout_ * 2 : cfg_.up_lockout_ms);
                lock_until_ = now_ms + lockout_;
            }
            if (run_from_ < 0) {   // a new run: what it has to beat
                run_from_ = level_;
                run_share0_ = share;
                run_ms0_ = frame_ms;
            }
            run_n_ = 0;
            run_share_ = run_ms_ = 0;
            run_checked_ = false;
            return change(down, now_ms, false);
        }
        if (run_from_ >= 0 && level_ <= run_from_) {   // back at the level the run began at (steps up): nothing left to check
            run_from_ = -1;
            run_checked_ = false;
        }
        if (run_from_ >= 0 && run_n_ >= (run_checked_ ? cfg_.hold_windows : cfg_.verify_windows)) {
            const bool helped = run_share_ / run_n_ <= cfg_.verify_share * run_share0_ || run_ms_ / run_n_ <= cfg_.verify_ms * run_ms0_;
            if (helped) {
                if (!run_checked_) down_lockout_ = 0;
                if (cfg_.hold_windows > 0) {   // checked again on the next hold_windows windows
                    run_checked_ = true;
                    run_n_ = 0;
                    run_share_ = run_ms_ = 0;
                } else {
                    run_from_ = -1;
                }
            } else if (!up_blocked_) {   // nothing gained: the image back, and no new run for a while
                // First check: the whole run is undone. A later one: one level up, then the next windows decide again.
                const int to = run_checked_ ? below(level_) : (avail_ >> run_from_ & 1u) ? run_from_ : below(run_from_);
                if (run_checked_) ++hold_reverts_;
                if (!run_checked_ || to <= run_from_) {
                    run_from_ = -1;
                    run_checked_ = false;
                }
                run_n_ = 0;
                run_share_ = run_ms_ = 0;
                down_lockout_ = std::min(cfg_.max_lockout_ms, down_lockout_ > 0 ? down_lockout_ * 2 : cfg_.down_lockout_ms);
                down_lock_until_ = now_ms + down_lockout_;
                ++reverts_;
                level_ = to;
                last_was_up_ = false;
                last_change_ = now_ms;
                over_ = under_ = 0;
                return true;
            }
        }
        if (up != level_ && !up_blocked_ && under_ >= cfg_.up_windows && now_ms >= lock_until_) return change(up, now_ms, true);
        return false;
    }
    int level() const { return level_; }
    const char* level_name() const { return kStable30LevelNames[level_]; }
    int steps_down() const { return downs_; }
    int steps_up() const { return ups_; }
    int reverts() const { return reverts_; }   // runs of steps down undone because they did not help
    double down_lockout_ms() const { return down_lockout_; }
    double lockout_ms() const { return lockout_; }
    double time_at_ms(int level) const { return level >= 0 && level < kStable30Levels ? time_at_[level] : 0; }
    unsigned long long windows() const { return windows_; }
    unsigned long long late_windows() const { return late_windows_; }
    unsigned long long cpu_bound_windows() const { return cpu_bound_windows_; }
    // rc11c: late windows that passed the GPU gate on a late frame's own GPU time, and levels given back by a hold check.
    unsigned long long spike_windows() const { return spike_windows_; }
    int hold_reverts() const { return hold_reverts_; }
    unsigned long long frames() const { return frames_; }
    unsigned long long late_frames() const { return late_frames_; }
    unsigned long long judder_pairs() const { return judder_pairs_; }
    // "0:812.0,1:30.5,2:0.0,3:0.0,4:0.0,5:0.0" (level:seconds, every level), for the STABLE30 and UNDER30 diag lines.
    std::string level_times() const {
        std::string out;
        char b[32];
        for (int i = 0; i < kStable30Levels; ++i) {
            std::snprintf(b, sizeof b, "%s%d:%.1f", i ? "," : "", i, time_at_[i] / 1000.0);
            out += b;
        }
        return out;
    }
    // The fields of the STABLE30 diag line after the tag: level, time at each level, step counts, window counts.
    std::string diag_fields() const {
        char b[384];
        std::snprintf(b, sizeof b, "level=%d time_s=%s down=%d up=%d reverts=%d windows=%llu late_windows=%llu cpu_bound=%llu "
                                   "frames=%llu late_frames=%llu judder=%llu lockout_ms=%.0f down_lockout_ms=%.0f avail=0x%x spike=%llu "
                                   "hold_reverts=%d",
                      level_, level_times().c_str(), downs_, ups_, reverts_, windows_, late_windows_, cpu_bound_windows_,
                      frames_, late_frames_, judder_pairs_, lockout_, down_lockout_, avail_, spike_windows_, hold_reverts_);
        return b;
    }

private:
    struct Window {
        int frames = 0, late = 0, late_gpu = 0, gpu_n = 0, work_n = 0;
        double gpu_ms = 0, work_ms = 0, frame_ms = 0;
    };
    int above(int l) const {   // the next available level down the ladder (cheaper), or l
        for (int i = l + 1; i < kStable30Levels; ++i)
            if (avail_ >> i & 1u) return i;
        return l;
    }
    int below(int l) const {   // the next available level up the ladder (better image), or l; level 0 always exists
        for (int i = l - 1; i >= 0; --i)
            if (avail_ >> i & 1u) return i;
        return l;
    }
    bool change(int to, double now_ms, bool up) {
        level_ = to;
        last_was_up_ = up;
        last_change_ = now_ms;
        if (up) {
            last_up_ = now_ms;
            ++ups_;
        } else {
            ++downs_;
        }
        over_ = under_ = 0;
        return true;
    }

    Stable30Config cfg_;
    unsigned avail_ = (1u << kStable30Levels) - 1;
    int level_ = 0, over_ = 0, under_ = 0, downs_ = 0, ups_ = 0;
    Window win_;
    double win_start_ = -1, last_tick_ = -1;
    double last_change_ = -1e18, last_up_ = -1e18, lockout_ = 0, lock_until_ = -1e18;
    bool last_was_up_ = false, up_blocked_ = false, prev_late_ = false, run_checked_ = false;
    int hold_reverts_ = 0;
    unsigned long long spike_windows_ = 0;
    int run_from_ = -1, run_n_ = 0, reverts_ = 0;   // the run of steps down under check (level it began at), reverts so far
    double run_share0_ = 0, run_ms0_ = 0, run_share_ = 0, run_ms_ = 0;
    double down_lockout_ = 0, down_lock_until_ = -1e18;
    double time_at_[kStable30Levels] = {};
    unsigned long long windows_ = 0, late_windows_ = 0, cpu_bound_windows_ = 0, frames_ = 0, late_frames_ = 0, judder_pairs_ = 0;
};

// What a level does to the renderer quality. `q` is the quality in force without the mode (the preset's knobs, with the
// scale dynamic resolution picked); `floor_scale` is the preset's dynamic-resolution floor. *fsr is set when the level
// engages the FSR1 upscaler (left alone otherwise: the profile's own Upscaling setting stands).
inline NvQuality stable30_apply(NvQuality q, int level, double floor_scale, bool* fsr = nullptr) {
    if (level >= 1) q.scale = std::min(q.scale, floor_scale);
    if (level >= 2) q.msaa = 1;
    if (level >= 3) q.shadow_pcf = false;
    if (level >= 4) {
        q.scale = std::min(q.scale, kStable30SubNativeScale);
        if (fsr) *fsr = true;
    }
    if (level >= 5) q.anisotropy = 1;
    return q;
}

// The levels that change something for a profile: `ceiling` is its quality at the preset's own scale. msaa_ready: the
// pipelines at 1x are built (a step that would compile pipelines during play is not offered).
inline unsigned stable30_available(const NvQuality& ceiling, double floor_scale, bool msaa_ready = true) {
    unsigned m = 1u;
    if (floor_scale < ceiling.scale - 1e-9) m |= 1u << 1;
    if (ceiling.msaa > 1 && msaa_ready) m |= 1u << 2;
    if (ceiling.shadow_maps && ceiling.shadow_pcf) m |= 1u << 3;
    if (std::min(ceiling.scale, floor_scale) > kStable30SubNativeScale + 1e-9) m |= 1u << 4;
    if (ceiling.anisotropy > 1) m |= 1u << 5;
    return m;
}

// NGB_STABLE30 in ngb-env.txt (or the harness environment): "1" forces the mode on, "0" forces it off, anything else
// leaves the Settings row (settings v16 `stable30`) in charge.
inline bool stable30_enabled(bool setting, const char* env) {
    if (env && env[0] == '1') return true;
    if (env && env[0] == '0') return false;
    return setting;
}

}  // namespace ngb::gfx
