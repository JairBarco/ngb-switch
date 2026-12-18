// SPDX-License-Identifier: GPL-3.0-or-later
// The game's own frame rate (guest flips per wall second), kept apart from the presenter's rate. The presenter holds the
// display at 60 Hz whatever the game does, so its frame time says nothing about how often the game finishes a frame
// (rc4 console run: presenter 60.0 fps while the game flipped 5 to 40 times a second). Fed once a second from the
// presenter with the guest's cumulative flip counter; pure logic, host-tested (tests/platform/test_guest_rate.cpp).
//
// Outputs:
//   - rate_fps(): flips per second over the last sample interval (the HUD's "game" line);
//   - a 10 s window timeline: a histogram of windows by flips/s and the worst windows (lowest rate, guest running), as
//     one diag line: "GUEST_FPS windows=.. mean_fps=.. b<10=.. b<20=.. b<30=.. b<45=.. b<55=.. b>=55=.. idle=..
//     worst=t<start s>:<fps>,...". A window with no flip at all (loading, a paused menu, the guest not started) counts as
//     idle and is not in the histogram, the mean or the worst list.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace ngb::platform {

class GuestRateTimeline {
public:
    // label: the line's first word. "GUEST_FPS" counts flips; the game NRO also feeds the game's logic ticks to a second
    // timeline labelled "GAME_SPEED" (ADR 0040: ticks per second / 60 = game speed, so 60 ticks/s = 100 %).
    explicit GuestRateTimeline(const char* label = "GUEST_FPS") : label_(label) {}

    static constexpr int kWindowS = 10;
    static constexpr std::size_t kWorst = 6;
    static constexpr double kEdges[5] = {10, 20, 30, 45, 55};   // bucket i holds windows below kEdges[i]; the last, >= 55

    // t_ms: wall time (monotonic); flips: the guest's cumulative flip count. A counter that goes backwards (a new boot in
    // the same process) restarts the delta from there.
    void sample(std::uint64_t t_ms, std::uint64_t flips) {
        if (!have_) {
            have_ = true;
            last_t_ = win_t0_ = t_ms;
            last_f_ = flips;
            return;
        }
        if (t_ms <= last_t_) return;
        const std::uint64_t df = flips >= last_f_ ? flips - last_f_ : 0;
        rate_ = 1000.0 * static_cast<double>(df) / static_cast<double>(t_ms - last_t_);
        last_t_ = t_ms;
        last_f_ = flips;
        win_flips_ += df;
        if (t_ms - win_t0_ >= static_cast<std::uint64_t>(kWindowS) * 1000) close_window(t_ms);
    }

    double rate_fps() const { return rate_; }               // last interval; 0 before two samples
    std::size_t windows() const { return n_; }             // closed windows with at least one flip
    std::size_t idle_windows() const { return idle_; }
    std::uint64_t bucket(int i) const { return b_[i]; }     // 0..5
    double mean_fps() const { return busy_s_ > 0 ? static_cast<double>(busy_flips_) / busy_s_ : 0; }
    struct Window {
        double start_s = 0, fps = 0;
    };
    const std::vector<Window>& worst() const { return worst_; }   // lowest rate first

    std::string format() const {
        char b[192];
        std::snprintf(b, sizeof b, "%s windows=%zu mean_fps=%.1f b<10=%llu b<20=%llu b<30=%llu b<45=%llu b<55=%llu b>=55=%llu idle=%zu worst=",
                      label_, n_, mean_fps(), (unsigned long long)b_[0], (unsigned long long)b_[1], (unsigned long long)b_[2],
                      (unsigned long long)b_[3], (unsigned long long)b_[4], (unsigned long long)b_[5], idle_);
        std::string s = b;
        if (worst_.empty()) s += "none";
        for (std::size_t i = 0; i < worst_.size(); ++i) {
            std::snprintf(b, sizeof b, "%st%.0f:%.1f", i ? "," : "", worst_[i].start_s, worst_[i].fps);
            s += b;
        }
        return s;
    }

private:
    void close_window(std::uint64_t t_ms) {
        const double secs = static_cast<double>(t_ms - win_t0_) / 1000.0;
        if (win_flips_ == 0) {
            ++idle_;
        } else {
            const double fps = static_cast<double>(win_flips_) / secs;
            int i = 0;
            while (i < 5 && fps >= kEdges[i]) ++i;
            ++b_[i];
            ++n_;
            busy_flips_ += win_flips_;
            busy_s_ += secs;
            worst_.push_back(Window{static_cast<double>(win_t0_) / 1000.0, fps});
            std::stable_sort(worst_.begin(), worst_.end(), [](const Window& a, const Window& c) { return a.fps < c.fps; });
            if (worst_.size() > kWorst) worst_.pop_back();
        }
        win_t0_ = t_ms;
        win_flips_ = 0;
    }

    const char* label_;
    bool have_ = false;
    std::uint64_t last_t_ = 0, last_f_ = 0, win_t0_ = 0, win_flips_ = 0;
    double rate_ = 0;
    std::uint64_t b_[6] = {};
    std::size_t n_ = 0, idle_ = 0;
    std::uint64_t busy_flips_ = 0;
    double busy_s_ = 0;
    std::vector<Window> worst_;
};

}  // namespace ngb::platform
