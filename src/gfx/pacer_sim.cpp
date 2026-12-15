// SPDX-License-Identifier: GPL-3.0-or-later
#include "pacer_sim.hpp"

#include "hash.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ngb::gfx {

const char* to_string(TraceKind k) {
    switch (k) {
        case TraceKind::Steady: return "steady";
        case TraceKind::Spiky: return "spiky";
        case TraceKind::CpuBound: return "cpu-bound";
        case TraceKind::ShaderHitch: return "shader-hitch";
        case TraceKind::Borderline30: return "borderline-30";
    }
    return "?";
}

std::vector<TraceFrame> make_trace(TraceKind kind, int frames, std::uint64_t seed) {
    Rng rng(seed);
    std::vector<TraceFrame> t;
    t.reserve(static_cast<std::size_t>(frames));
    for (int i = 0; i < frames; ++i) {
        TraceFrame f;
        switch (kind) {
            case TraceKind::Steady:
                f.logic_ms_per_tick = std::max(1.0, rng.normal(7.0, 0.3));
                f.render_ms = std::max(1.0, rng.normal(6.5, 0.3));
                break;
            case TraceKind::Spiky:
                f.logic_ms_per_tick = std::max(1.0, rng.normal(6.5, 0.4));
                f.render_ms = std::max(1.0, rng.normal(5.5, 0.4));
                if (rng.uniform() < 0.03) f.render_ms += rng.uniform(8.0, 18.0);
                break;
            case TraceKind::CpuBound:
                f.logic_ms_per_tick = std::max(1.0, rng.normal(9.0, 0.5));
                f.render_ms = std::max(1.0, rng.normal(12.0, 0.6));
                break;
            case TraceKind::ShaderHitch:
                f.logic_ms_per_tick = std::max(1.0, rng.normal(7.0, 0.3));
                f.render_ms = std::max(1.0, rng.normal(6.5, 0.3));
                if (i == 3 || i == 4 || rng.uniform() < 0.002) {
                    f.render_ms += rng.uniform(60.0, 245.0);
                    f.compile_hitch = true;
                }
                break;
            case TraceKind::Borderline30:
                f.logic_ms_per_tick = std::max(1.0, rng.normal(9.5, 0.6));
                f.render_ms = std::max(1.0, rng.normal(12.0, 0.8));
                if (rng.uniform() < 0.04) f.render_ms += rng.uniform(9.0, 14.0);
                break;
        }
        t.push_back(f);
    }
    return t;
}

bool FakeTickController::request_ticks_per_frame(int ticks) {
    ++requests_;
    if (!supported_ && ticks != 1) return false;
    if (ticks != 1 && ticks != 2) return false;
    pending_ = ticks;
    return true;
}

std::size_t SimResult::count_ge(double ms) const {
    std::size_t n = 0;
    for (double x : shown_intervals_ms)
        if (x >= ms - 0.01) ++n;
    return n;
}

SimResult simulate(const std::vector<TraceFrame>& trace, const SimConfig& cfg) {
    SimResult r;
    FramePacer pacer(cfg.pacer);
    FakeTickController ticks(cfg.tick_mode_supported);
    AdaptiveRateSelector selector(cfg.selector, cfg.pacer.rate);
    if (cfg.pacer.rate == RateMode::FullSpeed30) ticks.request_ticks_per_frame(2);

    const Nanos P = ms_to_ns(cfg.panel_period_ms);
    const Nanos latch = ms_to_ns(cfg.compose_latch_ms);
    auto vblank_ceil = [&](Nanos t) { return t <= 0 ? 0 : ((t + P - 1) / P) * P; };

    // The WSI's own default interval for the swapchain's mode (IMMEDIATE -> 0, FIFO -> 1).
    int wsi_interval = cfg.pacer.present_mode == PresentMode::Immediate ? 0 : 1;
    Nanos t = 0;
    Nanos last_shown = -1;
    int last_min_vblanks = 1;
    std::uint64_t guest_frame = 0;
    long long ticks_total = 0;
    Nanos next_timer = 0;
    struct Mark { Nanos t; long long ticks; };
    std::vector<Mark> marks;
    marks.push_back({0, 0});

    for (std::size_t i = 0; i < trace.size(); ++i) {
        const TraceFrame& f = trace[i];
        if (static_cast<int>(i) == cfg.swapchain_recreate_at) {
            pacer.on_swapchain_recreated();
            wsi_interval = pacer.config().present_mode == PresentMode::Immediate ? 0 : 1;
            last_shown = -1;
        }
        ticks.begin_frame();
        const int nt = ticks.ticks_per_frame();
        const double logic = f.logic_ms_per_tick * nt;

        if (!pacer.should_submit(guest_frame)) {  // PresentCap30: recorded (CPU cost stays), not submitted
            t += ms_to_ns(logic + f.render_ms);
            ticks_total += nt;
            ++guest_frame;
            marks.push_back({t, ticks_total});
            continue;
        }
        int guest_flips = nt;
        if (pacer.rate_mode() == RateMode::PresentCap30) guest_flips = 2;  // this frame stands for two guest frames
        const Nanos ready = t + ms_to_ns(logic + f.render_ms);
        ++guest_frame;
        ticks_total += nt;
        ++r.frames_rendered;

        int apply = pacer.swap_interval_to_apply(guest_flips);
        if (apply >= 0) {
            wsi_interval = apply;
            ++r.swap_interval_calls;
        }
        const int minv = pacer.min_vblanks(guest_flips);
        Nanos shown;
        if (wsi_interval == 0) {
            Nanos p;
            if (cfg.free_running_timer) {
                const Nanos tp = ms_to_ns(cfg.timer_period_ms);
                while (next_timer < ready) next_timer += tp;
                p = next_timer;
                next_timer += tp;
            } else {
                p = pacer.present_time(ready, guest_flips);
            }
            shown = vblank_ceil(p + latch);
            t = p;
        } else {
            shown = vblank_ceil(ready + latch);
            if (last_shown >= 0) shown = std::max(shown, last_shown + wsi_interval * P);
            t = std::max(ready + ms_to_ns(cfg.fifo_present_block_ms), shown - wsi_interval * P);
            pacer.present_time(ready, guest_flips);
        }
        if (last_shown >= 0) {
            if (shown == last_shown) {
                ++r.compositor_dropped;
            } else {
                const double iv = ns_to_ms(shown - last_shown);
                r.shown_intervals_ms.push_back(iv);
                r.nominal_ms.push_back(last_min_vblanks * cfg.panel_period_ms);
                if (shown - last_shown < last_min_vblanks * P) ++r.early_shows;
            }
        }
        last_shown = shown;
        last_min_vblanks = minv;
        if (cfg.shown_feedback) pacer.on_frame_shown(shown);
        marks.push_back({t, ticks_total});

        if (cfg.policy == RatePolicy::Auto) {
            FrameCostSample s;
            s.logic_ms = logic;
            s.ticks = nt;
            s.render_ms = f.render_ms;
            s.compile_hitch = f.compile_hitch;
            s.dt_s = r.shown_intervals_ms.empty() ? 1.0 / 60 : r.shown_intervals_ms.back() / 1000.0;
            RateMode m = selector.update(s);
            if (m != pacer.rate_mode()) {
                const bool want_two = m == RateMode::FullSpeed30;
                if (!want_two || ticks.request_ticks_per_frame(2)) {
                    if (!want_two) ticks.request_ticks_per_frame(1);
                    pacer.set_rate_mode(m);
                    ++r.mode_switches;
                }
            }
        }
    }
    r.final_mode = pacer.rate_mode();

    FrameTimeHistory h(r.shown_intervals_ms.size() + 1);
    std::size_t off = 0;
    for (std::size_t i = 0; i < r.shown_intervals_ms.size(); ++i) {
        h.push(r.shown_intervals_ms[i]);
        if (std::fabs(r.shown_intervals_ms[i] - r.nominal_ms[i]) > 1.0) ++off;
    }
    r.stats = h.stats();
    r.off_cadence = r.shown_intervals_ms.empty() ? 0 : static_cast<double>(off) / r.shown_intervals_ms.size();

    const double tick_ms = 1000.0 / 60.0;
    const Nanos end = marks.back().t;
    r.speed = end > 0 ? ticks_total * tick_ms / ns_to_ms(end) : 0;
    // Worst 10 s window (sliding over the marks, step = one frame).
    const Nanos win = 10 * 1000 * kNsPerMs;
    r.min_window_speed = r.speed;
    std::size_t j = 0;
    for (std::size_t i = 0; i < marks.size(); ++i) {
        while (j < marks.size() && marks[j].t - marks[i].t < win) ++j;
        if (j >= marks.size()) break;
        double s = (marks[j].ticks - marks[i].ticks) * tick_ms / ns_to_ms(marks[j].t - marks[i].t);
        r.min_window_speed = std::min(r.min_window_speed, s);
    }
    return r;
}

std::string summarize(const SimResult& r) {
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "shown=%zu mean=%.2f p95=%.2f p99=%.2f max=%.1f >33=%zu >50=%zu >=66.7=%zu off-cadence=%.2f%% "
                  "speed=%.3f min10s=%.3f drops=%zu early=%zu switches=%llu final=%s",
                  r.shown_intervals_ms.size(), r.stats.mean, r.stats.p95, r.stats.p99, r.stats.max, r.stats.over_33,
                  r.stats.over_50, r.count_ge(66.6), r.off_cadence * 100.0, r.speed, r.min_window_speed,
                  r.compositor_dropped, r.early_shows, static_cast<unsigned long long>(r.mode_switches),
                  to_string(r.final_mode));
    return buf;
}

}  // namespace ngb::gfx
