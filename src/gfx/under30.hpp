// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: the UNDER30 diag lines (docs/perf/UNDER30.md): how often the game's own frames (guest flips, the
// frames GFRAME_VBL counts) miss 30 fps, per scene class.
//
// Per class (the profiler's menu, movie, loading, gameplay; fight has no signal yet and stays empty; all = every frame):
//   frames     intervals between consecutive flips (the first flip and the flip after a gap have none)
//   M1         share of frames whose interval is <= kOkMs (33.3 ms plus the profiler's 0.7 ms jitter allowance)
//   p95, p99   of the interval, from a fixed log-spaced histogram (3 % bins, the geometric middle of the bin, never
//              above the largest interval)
//   M2         10 s windows of frame time (consecutive intervals summed until they reach kWindowUs) whose average fps is
//              below 29.5; a window counts for a class only if every frame in it is of that class (mixed windows are
//              counted on the all line only, as win_mixed); the last, unfinished window is not counted
//   M3         judder pairs: a 3-vblank interval next to a 1-vblank one (either order; each interval in at most one pair),
//              per minute of the class's frame time; vblanks = (interval + 8333 us) / 16667 us, the GFRAME_VBL rule
//   level      seconds of frame time at each STABLE30 level (g_stable30_level, set by whoever owns a level; -1 = no
//              source, printed level=-)
// Intervals over kGapUs (a parked guest, the HOME menu, sleep) are gaps: counted, not frames, and they end a judder
// pair; note_gap() (any thread) drops the next interval the same way.
//
// Scene classes are known only when the profiler closes a scene (prof_hooks.hpp g_scene_closed), so frames go to an
// open-scene accumulator that close_scene(cls) hands to the class; windows that touch the open scene wait for its class.
//
// Cost: flip() is O(1) with no allocation and no lock (a std::log and a few relaxed atomic adds); close_scene() is
// O(kBins) once per scene. One writer thread (flip, close_scene); any thread may read (format) and call note_gap: the
// counters are relaxed atomics, so a reader can see one field a frame ahead of another (diagnostics only).
// scripts/under30-from-fliplog computes the same numbers offline from a harness --flip-log CSV.
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace ngb::gfx {

// STABLE30 level of the frame being shown (another lane owns it). -1: no level source; 0..Under30::kLevels-1 otherwise.
inline std::atomic<int> g_stable30_level{-1};
inline void set_stable30_level(int level) { g_stable30_level.store(level, std::memory_order_relaxed); }

class Under30 {
public:
    // The first four match prof::SceneClass (menu, movie, loading, gameplay).
    enum Cls : int { kMenu = 0, kMovie, kLoading, kGameplay, kFight, kAll, kClasses };
    static constexpr std::int64_t kOkUs = 34000;          // M1j: interval <= 34.0 ms (prof::kBudget30Ms, timer jitter allowed)
    static constexpr std::int64_t kOkStrictUs = 33333;    // M1: interval <= 33.3 ms (strict)
    static constexpr std::int64_t kWindowUs = 10000000;   // M2: 10 s of frame time
    static constexpr std::int64_t kGapUs = 2000000;       // an interval over 2 s is a gap, not a frame
    static constexpr int kLevels = 8;
    static constexpr int kBins = 240;
    static constexpr double kLoMs = 4.0, kStep = 1.03;    // bin 0 <= 4 ms, bin i (4*1.03^(i-1), 4*1.03^i], last open

    static const char* cls_name(int c) {
        static const char* const n[kClasses] = {"menu", "movie", "loading", "gameplay", "fight", "all"};
        return c >= 0 && c < kClasses ? n[c] : "?";
    }
    static int bin(double ms) {
        if (!(ms > kLoMs)) return 0;
        const int i = 1 + static_cast<int>(std::floor(std::log(ms / kLoMs) / std::log(kStep)));
        return std::min(std::max(i, 1), kBins - 1);
    }
    static double mid(int i) { return i == 0 ? kLoMs / 2 : kLoMs * std::pow(kStep, i - 0.5); }
    // vblanks of one interval, the PgraphTap::flip_vbl rule (nearest 60 Hz vblank count)
    static std::int64_t vblanks(std::int64_t dt_us) { return (dt_us + 8333) / 16667; }

    // Plain numbers of one class (a copy for formatting and tests).
    struct Stats {
        std::uint64_t frames = 0, ok = 0, ok_strict = 0, judder = 0, time_us = 0, max_us = 0, gaps = 0;
        std::uint64_t win = 0, win_under = 0, level_us[kLevels] = {};
        std::uint64_t hist[kBins] = {};
        double m1_pct() const { return frames ? 100.0 * static_cast<double>(ok_strict) / static_cast<double>(frames) : 0.0; }
        double m1j_pct() const { return frames ? 100.0 * static_cast<double>(ok) / static_cast<double>(frames) : 0.0; }
        double minutes() const { return static_cast<double>(time_us) / 60e6; }
        double judder_pm() const { return time_us ? static_cast<double>(judder) * 60e6 / static_cast<double>(time_us) : 0.0; }
        double percentile(double p) const {   // nearest rank; 0 when empty
            if (!frames) return 0.0;
            const double want = std::max(1.0, std::ceil(p / 100.0 * static_cast<double>(frames)));
            std::uint64_t acc = 0;
            int i = 0;
            for (; i < kBins - 1; ++i) {
                acc += hist[i];
                if (static_cast<double>(acc) >= want) break;
            }
            return std::min(mid(i), static_cast<double>(max_us) / 1000.0);
        }
    };

    // ---- writer thread ----
    // One flip at t_us (a monotonic clock). classes: a profiler classifies scenes (false: only the all class is fed).
    void flip(std::int64_t t_us, bool classes) {
        const bool gap_req = gap_.exchange(false, std::memory_order_relaxed);
        const std::int64_t last = last_us_;
        last_us_ = t_us;
        if (last == kNone) return;
        Agg& o = open_;
        const std::int64_t dt = t_us - last;
        if (gap_req || dt > kGapUs) {
            add(all_.gaps, 1);
            if (classes) add(o.gaps, 1);
            prev_v_ = 0;
            return;
        }
        const std::uint64_t d = dt > 0 ? static_cast<std::uint64_t>(dt) : 0;
        const int b = bin(static_cast<double>(d) / 1000.0);
        const std::int64_t v = vblanks(dt);
        const bool judder = (v == 3 && prev_v_ == 1) || (v <= 1 && prev_v_ == 3);
        prev_v_ = judder ? 0 : (v <= 1 ? 1 : v);
        const int lv = g_stable30_level.load(std::memory_order_relaxed);
        frame(all_, d, b, judder, lv);
        if (classes) frame(o, d, b, judder, lv);
        // M2 window
        ++win_n_;
        win_us_ += d;
        if (win_us_ >= static_cast<std::uint64_t>(kWindowUs)) {
            const bool under = win_n_ * 2000000ull < 59ull * win_us_;   // fps = n * 1e6 / us < 29.5
            add(all_.win, 1);
            if (under) add(all_.win_under, 1);
            if (classes) {
                if (win_mask_ == 0) {
                    ++pure_;
                    pure_under_ += under;
                } else {
                    first_ = true;
                    first_mask_ = win_mask_;
                    first_under_ = under;
                }
            }
            win_n_ = win_us_ = 0;
            win_mask_ = 0;
        }
    }
    // The profiler closed the open scene with class cls (prof::SceneClass): its frames and waiting windows become cls's.
    void close_scene(int cls) {
        if (cls < 0 || cls >= kFight) cls = kGameplay;   // never: the profiler has four classes
        const unsigned bit = 1u << cls;
        Agg& c = cls_[cls];
        if (first_) {
            const unsigned m = first_mask_ | bit;
            if ((m & (m - 1)) == 0) {
                add(c.win, 1);
                if (first_under_) add(c.win_under, 1);
            } else {
                add(mixed_, 1);
            }
            first_ = false;
        }
        add(c.win, pure_);
        add(c.win_under, pure_under_);
        pure_ = pure_under_ = 0;
        win_mask_ |= bit;
        merge(c, open_);
    }
    // ---- any thread ----
    void note_gap() { gap_.store(true, std::memory_order_relaxed); }
    Stats stats(int c) const {
        Stats s;
        const Agg& a = c == kAll ? all_ : cls_[c >= 0 && c < kFight ? c : kFight];
        s.frames = get(a.frames);
        s.ok = get(a.ok);
        s.ok_strict = get(a.ok_strict);
        s.judder = get(a.judder);
        s.time_us = get(a.time_us);
        s.max_us = get(a.max_us);
        s.gaps = get(a.gaps);
        s.win = get(a.win);
        s.win_under = get(a.win_under);
        for (int i = 0; i < kLevels; ++i) s.level_us[i] = get(a.level_us[i]);
        for (int i = 0; i < kBins; ++i) s.hist[i] = get(a.hist[i]);
        return s;
    }
    std::uint64_t mixed_windows() const { return get(mixed_); }
    // A profiler scene was handed over (some class other than all has frames or gaps).
    bool classified() const {
        for (const Agg& a : cls_)
            if (get(a.frames) || get(a.gaps)) return true;
        return false;
    }

    // One line body per class, without the prefix: "cls=gameplay frames=.. m1_pct=.. ...". classes: false prints the
    // four profiler classes as class=n/a (no profiler); fight is always class=n/a (no signal, docs/perf/UNDER30.md).
    // fight_route (host harness, a fight input route): the fight line reports the route's gameplay frames (all frames
    // without a profiler) and the gameplay line points at it.
    static std::string format(int c, const Stats& s, bool classes, std::uint64_t mixed = 0, bool fight_route = false) {
        char b[340];
        if (fight_route && c == kGameplay) return "cls=gameplay frames=0 class=n/a why=fight_route";
        if (c == kFight && !fight_route) {
            std::snprintf(b, sizeof b, "cls=fight frames=0 class=n/a why=no_signal");
            return b;
        }
        if (c != kAll && c != kFight && !classes) {
            std::snprintf(b, sizeof b, "cls=%s frames=0 class=n/a why=profiler_off", cls_name(c));
            return b;
        }
        std::snprintf(b, sizeof b,
                      "cls=%s frames=%llu m1_pct=%.1f m1j_pct=%.1f p95_ms=%.1f p99_ms=%.1f win_under=%llu win=%llu judder_pm=%.2f "
                      "judder=%llu min=%.2f gaps=%llu",
                      cls_name(c), (unsigned long long)s.frames, s.m1_pct(), s.m1j_pct(), s.percentile(95), s.percentile(99),
                      (unsigned long long)s.win_under, (unsigned long long)s.win, s.judder_pm(), (unsigned long long)s.judder,
                      s.minutes(), (unsigned long long)s.gaps);
        std::string out = b;
        if (c == kAll) {
            std::snprintf(b, sizeof b, " win_mixed=%llu", (unsigned long long)mixed);
            out += b;
        }
        out += " level=";
        std::string lv;
        for (int i = 0; i < kLevels; ++i) {
            if (!s.level_us[i]) continue;
            std::snprintf(b, sizeof b, "%s%d:%.1f", lv.empty() ? "" : ",", i, static_cast<double>(s.level_us[i]) / 1e6);
            lv += b;
        }
        if (lv.empty()) lv = g_stable30_level.load(std::memory_order_relaxed) < 0 ? "-" : "none";
        return out + lv;
    }
    // The six lines in print order (gameplay, fight, menu, movie, loading, all), each prefix + body + "\n".
    std::string lines(const char* prefix, bool classes, bool fight_route = false) const {
        static const int order[kClasses] = {kGameplay, kFight, kMenu, kMovie, kLoading, kAll};
        std::string out;
        for (int c : order) {
            const int src = fight_route && c == kFight ? (classes ? kGameplay : kAll) : c;
            out += std::string(prefix) + format(c, stats(src), classes, mixed_windows(), fight_route) + "\n";
        }
        return out;
    }

private:
    using Ctr = std::atomic<std::uint64_t>;
    struct Agg {
        Ctr frames{0}, ok{0}, ok_strict{0}, judder{0}, time_us{0}, max_us{0}, gaps{0}, win{0}, win_under{0};
        Ctr level_us[kLevels] = {};
        Ctr hist[kBins] = {};
    };
    static constexpr std::int64_t kNone = INT64_MIN;
    static void add(Ctr& c, std::uint64_t n) { c.store(c.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
    static std::uint64_t get(const Ctr& c) { return c.load(std::memory_order_relaxed); }
    static std::uint64_t take(Ctr& c) { return c.exchange(0, std::memory_order_relaxed); }
    static void frame(Agg& a, std::uint64_t d, int b, bool judder, int lv) {
        add(a.frames, 1);
        if (d <= static_cast<std::uint64_t>(kOkUs)) add(a.ok, 1);
        if (d <= static_cast<std::uint64_t>(kOkStrictUs)) add(a.ok_strict, 1);
        if (judder) add(a.judder, 1);
        add(a.time_us, d);
        if (d > get(a.max_us)) a.max_us.store(d, std::memory_order_relaxed);
        add(a.hist[b], 1);
        if (lv >= 0 && lv < kLevels) add(a.level_us[lv], d);
    }
    static void merge(Agg& to, Agg& from) {
        add(to.frames, take(from.frames));
        add(to.ok, take(from.ok));
        add(to.ok_strict, take(from.ok_strict));
        add(to.judder, take(from.judder));
        add(to.time_us, take(from.time_us));
        add(to.gaps, take(from.gaps));
        const std::uint64_t m = take(from.max_us);
        if (m > get(to.max_us)) to.max_us.store(m, std::memory_order_relaxed);
        for (int i = 0; i < kLevels; ++i) add(to.level_us[i], take(from.level_us[i]));
        for (int i = 0; i < kBins; ++i) add(to.hist[i], take(from.hist[i]));
    }

    Agg cls_[kFight + 1];   // menu, movie, loading, gameplay, fight (never fed)
    Agg all_, open_;
    Ctr mixed_{0};
    std::atomic<bool> gap_{false};
    // writer only
    std::int64_t last_us_ = kNone, prev_v_ = 0;
    std::uint64_t win_n_ = 0, win_us_ = 0, pure_ = 0, pure_under_ = 0;
    unsigned win_mask_ = 0, first_mask_ = 0;
    bool first_ = false, first_under_ = false;
};

}  // namespace ngb::gfx
