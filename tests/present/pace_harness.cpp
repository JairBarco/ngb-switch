// SPDX-License-Identifier: GPL-3.0-or-later
// Host pacing harness (ADR 0031): input-to-present latency in display frames and present jitter, on real host threads
// and the real host clock, with the game NRO's pacing pieces: glue::RealtimeAnchor for the guest's 60 Hz vblank,
// platform::InputPump (late sampling at the guest vblank, or the old once-per-present poll), XboxPadBridge, and
// present::PresentPacer for the cadence statistics. The display is a model of Horizon's FIFO queue (3 swapchain images:
// one on screen, at most 2 queued; swap interval N) driven by a 60 Hz host timer. Guest and render work are fixed
// synthetic loads. No game, no GPU: these are host numbers for the pacing logic, not console numbers.
//
//   make -C src/present harness && src/present/build/pace_harness [seconds_per_case] [x: the phase-lock A/B instead]
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "../../src/glue/vblank_anchor.hpp"
#include "../../src/platform/input_pump.hpp"
#include "../../src/present/frame_pacing.hpp"

using namespace ngb;
using clk = std::chrono::steady_clock;

namespace {

std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(clk::now().time_since_epoch()).count();
}
void sleep_until_ns(std::int64_t t) { std::this_thread::sleep_until(clk::time_point(std::chrono::nanoseconds(t))); }
// Work stand-in: a timed wait, not a busy loop, so a loaded host (other jobs on every core) delays the work by its
// wake-up latency only instead of starving it; the numbers then describe the pacing logic, not the host's contention.
void busy_ns(std::int64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }

struct Config {
    int interval = 1;          // display swap interval: 1 = 60, 2 = 30 lock
    bool late_input = true;    // sample at the guest vblank (ADR 0031) vs once per present (before)
    bool vsync_lock = true;    // start each frame right after a display vsync (depth 1) vs block on the acquire
    double seconds = 12;
    std::int64_t guest_work = 6'000'000, render_work = 5'000'000, compose_work = 1'000'000;
    std::int64_t render_jitter = 0;   // render work varies uniformly by +-this (frame-to-frame noise)
    bool phase_lock = false;          // present::PhaseLock steering the anchor (opt-in, NGB_PACE_PHASE_LOCK=1)
    std::int64_t phase = -1;          // guest vblank phase against the display (-1: random from the seed)
    int flip_every = 1;               // guest flips every Nth vblank (2: the title's 2-tick mode at the 30 lock)
};

struct Frame {
    std::uint64_t id = 0;
    bool pressed = false;   // the pad state the guest's tick read
    std::int64_t ready_ns = 0;   // when the render finished it
};

struct Result {
    std::vector<double> latency_frames;   // input change -> first shown frame with it, in 16.67 ms display frames
    present::FrameTimeStats present_stats;
    std::uint64_t shown = 0, repeats = 0, max_queued = 0, drops = 0;   // drops: guest frames never shown
    std::uint64_t guest_vblanks = 0, reanchors = 0;
};

Result run(const Config& cfg) {
    Result res;
    std::atomic<bool> stop{false};
    const std::int64_t period = present::kVblankNs;

    // Physical pad: toggles A at random times; each toggle's wall time is recorded.
    std::mutex phys_mu;
    bool phys_pressed = false;
    std::vector<std::pair<std::int64_t, bool>> toggles;   // (wall ns, new state)

    platform::XboxPadBridge bridge;
    platform::InputPump pump(
        bridge,
        [&](platform::SwitchPadState& s) {
            std::lock_guard<std::mutex> g(phys_mu);
            s = platform::SwitchPadState();
            s.buttons = phys_pressed ? platform::SW_B : 0;   // Switch B = Xbox A in the default layout
            return true;
        },
        &now_ns);

    // Render -> presenter: newest finished frame.
    std::mutex rmu;
    std::condition_variable rcv;
    std::deque<Frame> to_render;
    Frame newest;
    bool have_newest = false;

    // Display model: FIFO queue of presented frames.
    std::mutex dmu;
    std::condition_variable dcv;
    struct Queued {
        Frame f;
        std::int64_t presented_ns;
    };
    std::deque<Queued> queue;
    const std::size_t kMaxQueued = 2;   // 3 images: one on screen
    std::uint64_t last_shown_id = ~0ull;
    std::vector<std::pair<std::int64_t, Frame>> shown;   // (vsync time, frame)
    std::uint64_t vsync_seq = 0;                          // the display's vsync event
    std::int64_t vsync_t = 0;

    const std::int64_t t0 = now_ns() + 50'000'000;
    std::mt19937 rng(1234 + cfg.interval * 7 + (cfg.late_input ? 1 : 0) + (cfg.vsync_lock ? 2 : 0));
    // The guest's vblank phase against the display's is arbitrary on the console: pick one.
    const std::int64_t guest_phase =
        cfg.phase >= 0 ? cfg.phase : std::uniform_int_distribution<std::int64_t>(0, period - 1)(rng);
    std::atomic<std::int64_t> nudge{0};   // presenter -> guest anchor (glue::vblank_phase_nudge on the console)
    std::mt19937 jrng(99);

    std::thread display([&] {
        std::int64_t v = 0, last_flip = -1000;
        while (!stop.load()) {
            const std::int64_t tv = t0 + v * period;
            sleep_until_ns(tv);
            {
                std::lock_guard<std::mutex> g(dmu);
                if (!queue.empty() && v - last_flip >= cfg.interval) {
                    const Queued q = queue.front();
                    queue.pop_front();
                    last_flip = v;
                    shown.push_back({tv, q.f});
                    ++res.shown;
                    if (q.f.id == last_shown_id) ++res.repeats;
                    else if (last_shown_id != ~0ull && q.f.id > last_shown_id + 1 && tv > t0 + 2'000'000'000)
                        res.drops += q.f.id - last_shown_id - 1;   // after a 2 s settle
                    last_shown_id = q.f.id;
                }
                ++vsync_seq;
                vsync_t = now_ns();
            }
            dcv.notify_all();
            ++v;
        }
    });

    std::thread guest([&] {
        glue::RealtimeAnchor anchor;
        std::int64_t guest_ns = 0;   // simulated guest clock: advances by the vblank period (the guest keeps up)
        std::uint64_t id = 0;
        sleep_until_ns(t0 + guest_phase);
        while (!stop.load()) {
            if (const std::int64_t d = nudge.exchange(0)) anchor.nudge(d);
            const std::int64_t w = anchor.wait_ns(guest_ns, now_ns());
            if (w > 0) std::this_thread::sleep_for(std::chrono::nanoseconds(w));
            if (cfg.late_input) pump.on_guest_vblank();   // the vblank hook
            ++res.guest_vblanks;
            if (cfg.flip_every > 1 && res.guest_vblanks % static_cast<std::uint64_t>(cfg.flip_every) != 0) {
                guest_ns += period;   // a tick without a flip (2-tick mode)
                continue;
            }
            Frame f;
            f.id = ++id;
            f.pressed = bridge.read(0).pad.analog[platform::XA_A] != 0;   // the tick reads the pad at its start
            busy_ns(cfg.guest_work);
            {
                std::lock_guard<std::mutex> g(rmu);
                to_render.push_back(f);   // the flip
            }
            rcv.notify_all();
            guest_ns += period;
        }
        res.reanchors = anchor.reanchors();
    });

    std::thread render([&] {
        while (!stop.load()) {
            Frame f;
            {
                std::unique_lock<std::mutex> lk(rmu);
                rcv.wait_for(lk, std::chrono::milliseconds(50), [&] { return !to_render.empty() || stop.load(); });
                if (to_render.empty()) continue;
                f = to_render.front();
                to_render.pop_front();
            }
            std::int64_t rw = cfg.render_work;
            if (cfg.render_jitter > 0) rw += std::uniform_int_distribution<std::int64_t>(-cfg.render_jitter, cfg.render_jitter)(jrng);
            busy_ns(rw);
            std::lock_guard<std::mutex> g(rmu);
            f.ready_ns = now_ns();
            newest = f;
            have_newest = true;
        }
    });

    std::thread input([&] {
        std::uniform_int_distribution<std::int64_t> gap(180'000'000, 260'000'000);
        std::int64_t t = t0 + 300'000'000;
        while (!stop.load()) {
            sleep_until_ns(t);
            std::lock_guard<std::mutex> g(phys_mu);
            phys_pressed = !phys_pressed;
            toggles.push_back({now_ns(), phys_pressed});
            t += gap(rng);
        }
    });

    // The presenter loop under test.
    present::PresentPacer pacer;
    present::PhaseLock lock;
    {
        const char* m = std::getenv("NGB_PACE_MARGIN_MS");   // harness only: the lock's target slack
        lock.configure(period * cfg.interval, m ? static_cast<std::int64_t>(std::atof(m) * 1e6) : 8'000'000);
    }
    pacer.configure(cfg.interval, true);
    pacer.set_vsync_locked(cfg.vsync_lock);
    std::thread presenter([&] {
        Frame cur;
        std::uint64_t seen = 0;
        while (!stop.load()) {
            std::int64_t t = now_ns();
            if (cfg.vsync_lock) {   // wait for the display's vsync event; build a frame on every Nth one
                {
                    std::unique_lock<std::mutex> lk(dmu);
                    dcv.wait(lk, [&] { return vsync_seq != seen || stop.load(); });
                    if (stop.load()) break;
                    seen = vsync_seq;
                    t = vsync_t;
                }
                if (!pacer.on_vsync(t)) continue;
            }
            pump.latest(cfg.late_input ? 20'000'000 : 0);   // late mode: only when stale; old mode: every iteration
            {
                std::lock_guard<std::mutex> g(rmu);
                if (have_newest) {
                    if (cfg.phase_lock && newest.id != cur.id) nudge.fetch_add(lock.on_frame(newest.ready_ns, t));
                    cur = newest;
                }
            }
            busy_ns(cfg.compose_work);
            {
                std::unique_lock<std::mutex> lk(dmu);   // acquire: wait for a free image
                dcv.wait(lk, [&] { return queue.size() < kMaxQueued || stop.load(); });
                if (stop.load()) break;
                queue.push_back({cur, now_ns()});
                res.max_queued = std::max<std::uint64_t>(res.max_queued, queue.size());
            }
            pacer.on_presented(now_ns());
        }
    });

    sleep_until_ns(t0 + static_cast<std::int64_t>(cfg.seconds * 1e9));
    stop.store(true);
    rcv.notify_all();
    dcv.notify_all();
    for (std::thread* t : {&display, &guest, &render, &input, &presenter}) t->join();

    // Latency: each toggle -> the first shown frame (after it) whose guest tick read the new state.
    for (const auto& tg : toggles) {
        for (const auto& s : shown) {
            if (s.first < tg.first) continue;
            if (s.second.pressed == tg.second) {
                res.latency_frames.push_back(static_cast<double>(s.first - tg.first) / static_cast<double>(period));
                break;
            }
        }
    }
    res.present_stats = pacer.stats();
    return res;
}

double mean(const std::vector<double>& v) {
    double s = 0;
    for (double x : v) s += x;
    return v.empty() ? 0 : s / static_cast<double>(v.size());
}
double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    std::size_t k = static_cast<std::size_t>(p / 100.0 * static_cast<double>(v.size()) + 0.999999);
    k = std::min(std::max<std::size_t>(k, 1), v.size());
    return v[k - 1];
}

}  // namespace

int main(int argc, char** argv) {
    const double secs = argc > 1 ? std::atof(argv[1]) : 12.0;
    double load[3] = {0, 0, 0};
#if defined(__APPLE__) || defined(__linux__)
    getloadavg(load, 3);
#endif
    std::printf("host pacing harness: guest 6 ms + render 5 ms + compose 1 ms per frame (timed waits), FIFO 3 images, "
                "%.0f s per case, host load average %.1f\n",
                secs, load[0]);
    std::printf("%-8s %-14s %-12s %6s %9s %9s %9s %10s %10s %9s %7s %7s %8s\n", "fps", "input", "present", "events", "lat_mean",
                "lat_p95", "lat_max", "present_ms", "sd_ms", "p99_ms", "repeat", "maxq", "reanch");
    if (argc > 2) {   // rc6 pacing review: phase lock off/on at fixed phases, render work 5 ms +- 2 ms
        std::printf("%-8s %-6s %-5s %6s %9s %9s %7s %7s %7s\n", "fps", "phase", "lock", "shown", "lat_mean", "lat_p95",
                    "repeat", "drops", "reanch");
        for (int interval : {1, 2})
            for (std::int64_t ph : {0ll, 2'000'000ll, 5'000'000ll, 9'000'000ll, 13'000'000ll})
                for (bool pl : {false, true}) {
                    Config c;
                    c.interval = interval;
                    c.seconds = secs;
                    c.render_jitter = 2'000'000;
                    c.phase = ph;
                    c.phase_lock = pl;
                    c.flip_every = interval;
                    const Result r = run(c);
                    std::printf("%-8s %-6.1f %-5s %6llu %9.2f %9.2f %7llu %7llu %7llu\n", interval == 1 ? "60" : "30-lock",
                                ph / 1e6, pl ? "on" : "off", (unsigned long long)r.shown, mean(r.latency_frames),
                                pct(r.latency_frames, 95), (unsigned long long)r.repeats, (unsigned long long)r.drops,
                                (unsigned long long)r.reanchors);
                }
        return 0;
    }
    struct Case {
        bool late, lock;
    };
    for (int interval : {1, 2}) {
        for (const Case k : {Case{true, true}, Case{true, false}, Case{false, false}}) {
            Config c;
            c.interval = interval;
            c.late_input = k.late;
            c.vsync_lock = k.lock;
            c.seconds = secs;
            const Result r = run(c);
            const bool late = k.late;
            std::printf("%-8s %-14s %-12s %6zu %9.2f %9.2f %9.2f %10.3f %10.3f %9.3f %7llu %7llu %8llu\n",
                        interval == 1 ? "60" : "30-lock", late ? "guest-vblank" : "per-present", k.lock ? "vsync-lock" : "fifo-block",
                        r.latency_frames.size(),
                        mean(r.latency_frames), pct(r.latency_frames, 95), pct(r.latency_frames, 100),
                        r.present_stats.mean(), r.present_stats.stddev(), r.present_stats.percentile(99),
                        static_cast<unsigned long long>(r.repeats), static_cast<unsigned long long>(r.max_queued),
                        static_cast<unsigned long long>(r.reanchors));
        }
    }
    return 0;
}
