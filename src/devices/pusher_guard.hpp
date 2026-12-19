// SPDX-License-Identifier: GPL-3.0-or-later
// The async pusher's "slower" fallback (ADR 0041 amendment 3, ASYNC-2). Pure logic, fed by rt_boot's watchdog thread.
//
// Async (ADR 0033) takes the push-buffer parse and the flip wait off the guest's core. It can still lose against sync
// in one way: the guest is no longer blocked inside its push-buffer writes, so a load-adaptive title draws more (the
// shadow-map pass of ADR 0041 amendment 2) and the render thread, not the guest, becomes the limit. Then the render
// thread is busy all the time and the game's frame rate drops below what sync gave. The guard watches exactly that:
// over `windows` consecutive windows of `window_ms` (after `warmup_ms`, so loading screens and pipeline prewarm do not
// count) the render thread was busy at least `busy_frac` of the wall time AND the guest flipped fewer than `min_fps`
// frames a second. Then feed() returns "slower" once and the caller falls back to the synchronous parse for the rest
// of the run (as for "runaway" and "stall"). A window that misses either condition resets the count. A window with no
// flips at all is a load or a pause, not a slowdown: it resets the count too.
#pragma once
#include <cstdint>

namespace ngb::dev {

class PusherSlowGuard {
public:
    struct Options {
        std::int64_t window_ms = 1000;
        int windows = 10;              // consecutive windows (10 s): a heavy moment does not trip it, a heavy scene does
        std::int64_t warmup_ms = 20000;
        double busy_frac = 0.95;       // render thread inside the consumer (decode, record, GPU waits) / wall time
        double min_fps = 27.0;         // under the 30 fps floor (ADR 0041) with margin for the window's rounding
    };
    PusherSlowGuard() = default;
    explicit PusherSlowGuard(const Options& o) : o_(o) {}

    // Call often (every 100 ms is plenty) with the wall clock, the guest's flip count and the render thread's
    // cumulative busy time. Returns "slower" when the rule above holds, else nullptr.
    const char* feed(std::int64_t wall_ns, std::uint64_t flips, std::uint64_t render_busy_us) {
        if (fired_) return nullptr;
        if (t0_ < 0) {
            t0_ = wall_ns;
            start_window(wall_ns, flips, render_busy_us);
            return nullptr;
        }
        const std::int64_t span = wall_ns - w_ns_;
        if (span < o_.window_ms * 1000000) return nullptr;
        const double secs = static_cast<double>(span) / 1e9;
        const double busy = render_busy_us >= w_busy_ ? static_cast<double>(render_busy_us - w_busy_) / 1e6 / secs : 0.0;
        const std::uint64_t nf = flips >= w_flips_ ? flips - w_flips_ : 0;
        const double fps = static_cast<double>(nf) / secs;
        last_busy_ = busy;
        last_fps_ = fps;
        const bool warm = wall_ns - t0_ >= o_.warmup_ms * 1000000;
        if (warm && nf > 0 && busy >= o_.busy_frac && fps < o_.min_fps) ++bad_;
        else bad_ = 0;
        start_window(wall_ns, flips, render_busy_us);
        if (bad_ >= o_.windows) {
            fired_ = true;
            return "slower";
        }
        return nullptr;
    }
    int bad_windows() const { return bad_; }
    double last_busy() const { return last_busy_; }   // the last full window's render busy fraction
    double last_fps() const { return last_fps_; }     // and the guest's flips per second in it
    bool fired() const { return fired_; }

private:
    void start_window(std::int64_t t, std::uint64_t f, std::uint64_t b) {
        w_ns_ = t;
        w_flips_ = f;
        w_busy_ = b;
    }
    Options o_;
    std::int64_t t0_ = -1, w_ns_ = 0;
    std::uint64_t w_flips_ = 0, w_busy_ = 0;
    int bad_ = 0;
    bool fired_ = false;
    double last_busy_ = 0, last_fps_ = 0;
};

}  // namespace ngb::dev
