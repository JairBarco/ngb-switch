// SPDX-License-Identifier: GPL-3.0-or-later
// Q-05: the fps lock end to end on synthetic frame timings. The real PresentPacer (swap interval, vsync lock, late frames)
// drives a model of the console's FIFO swapchain (60 Hz vsync, interval N, three images: one on screen, at most two queued);
// the frame-time readout (FrameHud, work meter) takes its samples from the pacer exactly as src/switch/boot/main.cpp does.
// What it proves: exact 60 and 30-lock cadences, no frame presented twice within a hold (no double presents), flips only on
// vblanks (FIFO: no tearing), late frames re-phase and are never dropped, and the readout equals the pacer's own statistics.
// Synthetic numbers only; no renderer and no game data.
#define NGB_TEST_NAME "render_pacing"
#include "../platform/check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <vector>

#include "../../src/overlay/frame_hud.hpp"
#include "../../src/present/frame_pacing.hpp"
#include "../../src/settings/settings.hpp"

using namespace ngb::present;
using ngb::overlay::FrameHud;
using ngb::overlay::FrameSample;
using ngb::overlay::HudVerdict;
using ngb::settings::FpsMode;

namespace {

constexpr std::int64_t P = kVblankNs;

struct SimResult {
    int presents = 0;
    std::vector<std::int64_t> flip_vblank;   // vblank index of each flip (frame shown), in order
    std::vector<double> hud_ms;              // what the readout was handed (take_interval_ms)
    int max_queued = 0;                      // frames waiting behind the one on screen, at any present
    int late = 0, early = 0;
    PresentPacer pacer;
    FrameHud hud;
};

// The presenter loop of main.cpp against a FIFO display. `work(i)` is the time frame i takes between waking up and calling
// present (guest wait, composition, submit). `phase` is where the display's vsync sits relative to t = 0.
SimResult simulate(FpsMode mode, bool vsync_lock, int frames, const std::function<std::int64_t(int)>& work,
                   std::int64_t phase = 3'000'000) {
    SimResult r;
    const PacingPlan plan = plan_pacing(mode);
    const int N = plan.swap_interval;
    r.pacer.configure(N, true);
    r.pacer.set_vsync_locked(vsync_lock);
    auto vsync_at = [&](std::int64_t k) { return phase + k * P; };
    auto latest_vsync = [&](std::int64_t t) { return t < phase ? std::int64_t(-1) : (t - phase) / P; };

    std::int64_t t = 0, consumed = -1;     // consumed: the last vsync the event has been waited on
    std::vector<std::int64_t> queue;       // enqueue times of frames waiting to be shown
    std::int64_t shown_k = -1000, next_flip_scan = 0;   // vblank of the last flip
    auto advance_display = [&](std::int64_t until_k) {   // flip at every vblank <= until_k where the head is due
        for (std::int64_t k = next_flip_scan; k <= until_k; ++k) {
            if (!queue.empty() && queue.front() <= vsync_at(k) && k - shown_k >= N) {
                queue.erase(queue.begin());
                shown_k = k;
                r.flip_vblank.push_back(k);
            }
        }
        next_flip_scan = std::max(next_flip_scan, until_k + 1);
    };
    for (int i = 0; i < frames; ++i) {
        if (vsync_lock) {
            for (;;) {   // the auto-clearing vsync event: a vsync that passed while we were busy is already signalled
                const std::int64_t k = latest_vsync(t);
                if (k > consumed) consumed = k;                    // signalled: returns at once
                else { consumed = k + 1; t = vsync_at(consumed); } // blocks until the next vsync
                if (r.pacer.on_vsync(t)) break;
            }
        }
        t += work(i);
        // present(): blocks while two frames are already queued (three images)
        advance_display(latest_vsync(t));
        while (queue.size() >= 2) {
            const std::int64_t k = latest_vsync(t) + 1;
            t = vsync_at(k);
            advance_display(k);
        }
        queue.push_back(t);
        r.max_queued = std::max<int>(r.max_queued, static_cast<int>(queue.size()));
        r.pacer.on_presented(t);
        ++r.presents;
        double ms = 0;
        if (r.pacer.take_interval_ms(&ms)) {
            r.hud_ms.push_back(ms);
            FrameSample s;
            s.frame_ms = ms;
            r.hud.push(s);
        }
        // the loop's own cost between presents is part of `work` of the next frame
    }
    advance_display(latest_vsync(t) + 4);
    r.late = static_cast<int>(r.pacer.stats().late());
    r.early = static_cast<int>(r.pacer.stats().early());
    return r;
}

std::int64_t ms(double v) { return static_cast<std::int64_t>(v * 1e6); }

}  // namespace

TEST(exact_60_cadence_with_the_vsync_lock) {
    SimResult r = simulate(FpsMode::Fps60, true, 600, [](int) { return ms(9.0); });
    CHECK(r.presents == 600 && r.flip_vblank.size() == 600);   // every frame shown once
    int off = 0;
    for (std::size_t i = 1; i < r.flip_vblank.size(); ++i) off += r.flip_vblank[i] - r.flip_vblank[i - 1] != 1;
    CHECK(off == 0);                                           // one flip per vblank: exactly 60 Hz
    CHECK(r.late == 0 && r.early == 0 && r.max_queued <= 1);   // at most one frame waits (the lock's point)
    CHECK(std::fabs(r.pacer.stats().mean() - 16.666667) < 1e-3 && r.pacer.stats().stddev() < 1e-3);
}

TEST(exact_30_lock_cadence_and_no_double_present) {
    SimResult r = simulate(FpsMode::Present30, true, 600, [](int) { return ms(14.0); });
    CHECK(r.presents == 600 && r.flip_vblank.size() == 600);
    int off = 0, min_gap = 99;
    for (std::size_t i = 1; i < r.flip_vblank.size(); ++i) {
        const int g = static_cast<int>(r.flip_vblank[i] - r.flip_vblank[i - 1]);
        off += g != 2;
        min_gap = std::min(min_gap, g);
    }
    CHECK(off == 0 && min_gap == 2);                           // every frame is held two vblanks: 30 fps, never a faster flip
    CHECK(r.late == 0 && r.early == 0 && r.max_queued <= 1);
    CHECK(std::fabs(r.pacer.stats().mean() - 33.333333) < 1e-3);
    // The same work at the 60 setting would flip every vblank: the lock is the swap interval, not the workload.
    SimResult s = simulate(FpsMode::Fps60, true, 300, [](int) { return ms(14.0); });
    CHECK(s.flip_vblank.size() == 300 && s.flip_vblank.back() - s.flip_vblank.front() == 299);
}

TEST(any_vsync_phase_gives_the_same_cadence) {
    for (std::int64_t phase : {0, 1'000'000, 8'333'333, 16'000'000}) {
        for (FpsMode m : {FpsMode::Fps60, FpsMode::Present30, FpsMode::TwoTick30}) {
            const int n = plan_pacing(m).swap_interval;
            SimResult r = simulate(m, true, 240, [](int) { return ms(7.5); }, phase);
            int off = 0;
            for (std::size_t i = 1; i < r.flip_vblank.size(); ++i) off += r.flip_vblank[i] - r.flip_vblank[i - 1] != n;
            CHECK(off == 0 && r.late == 0);
        }
    }
}

TEST(late_frames_rephase_and_are_never_dropped) {
    // 60 fps: every 50th frame takes 21 ms (one vblank too long): that present lands a vblank late, the next is back on time.
    SimResult r = simulate(FpsMode::Fps60, true, 500, [](int i) { return ms(i % 50 == 25 ? 21.0 : 9.0); });
    CHECK(r.presents == 500 && r.flip_vblank.size() == 500);   // nothing dropped
    CHECK(r.late == 10 && r.early == 0);
    const std::uint64_t* h = r.pacer.stats().vblank_histogram();
    CHECK(h[2] == 10 && h[1] == 489);
    // 30 lock: a frame of 36 ms misses its second vblank: one 3-vblank interval, then 2 again.
    SimResult s = simulate(FpsMode::Present30, true, 400, [](int i) { return ms(i % 40 == 20 ? 36.0 : 14.0); });
    CHECK(s.presents == 400 && s.flip_vblank.size() == 400);
    CHECK(s.late == 10 && s.early == 0);
    // The stale wake after a late frame must not start a second frame at once at the 30 lock: that one used to queue behind
    // the late one and stay there (a whole hold of extra latency for good). One frame waits at most. At 60 the catch-up frame
    // does start at once and one vblank of queue stays (documented in docs/perf/FRAME_PACING.md).
    CHECK(s.max_queued <= 1);
    CHECK(r.max_queued <= 2);
    int over = 0;
    for (std::size_t i = 1; i < s.flip_vblank.size(); ++i) {
        const int g = static_cast<int>(s.flip_vblank[i] - s.flip_vblank[i - 1]);
        over += g > 2;
        CHECK(g >= 2);   // never a flip sooner than the hold, even right after a late one
    }
    CHECK(over == 10);
}

TEST(fifo_block_without_the_vsync_event_still_flips_on_the_cadence) {
    // No vsync event (the fallback): the presenter runs ahead until the queue is full and present() blocks. The queue is
    // two deep (one frame more latency, measured in docs/perf/FRAME_PACING.md) but the flips are still exactly N vblanks.
    for (FpsMode m : {FpsMode::Fps60, FpsMode::Present30}) {
        const int n = plan_pacing(m).swap_interval;
        SimResult r = simulate(m, false, 300, [](int) { return ms(5.0); });
        CHECK(r.max_queued == 2);
        int off = 0;
        for (std::size_t i = 1; i < r.flip_vblank.size(); ++i) off += r.flip_vblank[i] - r.flip_vblank[i - 1] != n;
        CHECK(off == 0);
        // after the queue has filled, presents come back every N vblanks (the block)
        const SimResult& rr = r;
        CHECK(std::fabs(rr.pacer.stats().mean() - n * 16.666667) < 0.5);
    }
}

TEST(readout_is_the_pacers_interval_and_nothing_else) {
    SimResult r = simulate(FpsMode::Present30, true, 400, [](int i) { return ms(i % 40 == 20 ? 36.0 : 14.0); });
    // one sample per interval: the first present of a cadence has none
    CHECK(r.hud_ms.size() == 399 && r.pacer.stats().count() == 399);
    double sum = 0, mx = 0;
    for (double v : r.hud_ms) { sum += v; mx = std::max(mx, v); }
    CHECK(std::fabs(sum / static_cast<double>(r.hud_ms.size()) - r.pacer.stats().mean()) < 1e-9);
    CHECK(std::fabs(mx - r.pacer.stats().max()) < 1e-9);
    // the HUD's own mean over the same window is that mean (window of 600 > 399 samples)
    CHECK(std::fabs(r.hud.mean(600) - r.pacer.stats().mean()) < 1e-9);
    CHECK(std::fabs(r.hud.percentile(99, 600) - r.pacer.stats().percentile(99)) < 1e-9);
    // a sample is handed out once; a reconfigure (mode change) starts a new cadence with no interval for its first present
    PresentPacer p;
    p.configure(2, true);
    double v = 0;
    CHECK(!p.take_interval_ms(&v));
    p.on_presented(0);
    CHECK(!p.take_interval_ms(&v));
    p.on_presented(2 * P);
    CHECK(p.take_interval_ms(&v) && std::fabs(v - 2 * P / 1e6) < 1e-9 && !p.take_interval_ms(&v));
    p.on_presented(4 * P);
    p.configure(1, true);
    CHECK(!p.take_interval_ms(&v));   // the pending sample belongs to the old cadence
    p.on_presented(5 * P);
    CHECK(!p.take_interval_ms(&v));
}

TEST(readout_verdict_follows_the_fps_target) {
    // A steady 30 lock reads Ok against the 33.3 ms budget the profile carries, Over against the 60 fps budget: the HUD
    // must be given fps_cap()'s budget (OverlayController::budget_ms does), otherwise a correct lock would show a warning.
    SimResult r = simulate(FpsMode::Present30, true, 200, [](int) { return ms(14.0); });
    ngb::settings::GraphicsProfile p;
    p.fps_mode = FpsMode::Present30;
    CHECK(ngb::overlay::frame_budget_ms(p.fps_cap() == 60) > 33.0 && ngb::overlay::frame_budget_ms(p.fps_cap() == 60) < 33.4);
    CHECK(r.hud.verdict(ngb::overlay::frame_budget_ms(p.fps_cap() == 60)) == HudVerdict::Ok);
    CHECK(r.hud.verdict(ngb::overlay::frame_budget_ms(true)) == HudVerdict::Over);
    SimResult s = simulate(FpsMode::Fps60, true, 200, [](int) { return ms(9.0); });
    CHECK(s.hud.verdict(ngb::overlay::frame_budget_ms(true)) == HudVerdict::Ok);
    // A run that cannot hold 60 (every frame 21 ms of work): the readout shows the 21 ms the presenter really took (47 fps),
    // warns, and the queue never grows past its two slots.
    SimResult g = simulate(FpsMode::Fps60, true, 200, [](int) { return ms(21.0); });
    CHECK(std::fabs(g.hud.mean(30) - 21.0) < 0.01 && g.hud.verdict(ngb::overlay::frame_budget_ms(true)) == HudVerdict::Over);
    CHECK(g.max_queued <= 2 && g.flip_vblank.size() == 200);
}

TEST(presets_map_to_the_lock) {
    using namespace ngb::settings;
    for (bool docked : {false, true}) {
        for (int q = 0; q < 4; ++q) {
            GraphicsProfile p;
            apply_quality_preset(p, static_cast<QualityPreset>(q), docked, true);
            const PacingPlan plan = plan_pacing(p.fps_mode);
            CHECK(plan.swap_interval == (q == 0 ? 2 : 1) && plan.target_fps == (q == 0 ? 30 : 60) && plan.guest_hz == 60);
            // a build without the 2-tick hook still runs Performance as the 30 lock
            GraphicsProfile n;
            apply_quality_preset(n, static_cast<QualityPreset>(q), docked, false);
            CHECK(plan_pacing(n.fps_mode).swap_interval == plan.swap_interval);
        }
    }
}
