// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: the GPU_SPIKES diag lines (docs/perf/GPU_SPIKES.md): how many frames cost the GPU more than a 30 fps
// frame (33.3 ms) or 50 ms, per scene class, cumulative since boot and per diag block.
//
// Fed one GPU time per presented frame (the delta of the renderer's completed-submit GPU time). Frames go to an
// open-scene accumulator; close_scene(cls) hands them to the class the profiler gave the scene (the Under30 scheme).
// Diagnostics only: no allocation, no lock, relaxed atomics, one writer thread (flip, close_scene), any thread reads.
// Generic: no game data, no renderer types.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <string>

namespace ngb::gfx {

class GpuSpikes {
public:
    // The first four match prof::SceneClass (menu, movie, loading, gameplay); all = every frame.
    enum Cls : int { kMenu = 0, kMovie, kLoading, kGameplay, kAll, kClasses };
    static constexpr double kOver33Ms = 33.3, kOver50Ms = 50.0;

    struct Stats {
        std::uint64_t frames = 0, over33 = 0, over50 = 0;
        double sum_ms = 0, max_ms = 0;
    };
    using Snapshot = std::array<Stats, kClasses>;

    static const char* cls_name(int c) {
        static const char* const n[kClasses] = {"menu", "movie", "loading", "gameplay", "all"};
        return c >= 0 && c < kClasses ? n[c] : "?";
    }

    // ---- writer thread ----
    void flip(double gpu_ms, bool classes) {
        if (!(gpu_ms >= 0.0)) return;   // NaN or negative: a counter that went backwards
        note(all_, gpu_ms);
        if (classes) note(open_, gpu_ms);
    }
    void close_scene(int cls) {
        if (cls < 0 || cls >= kAll) cls = kGameplay;
        Agg& c = cls_[cls];
        add(c.frames, take(open_.frames));
        add(c.over33, take(open_.over33));
        add(c.over50, take(open_.over50));
        addd(c.sum_ms, takd(open_.sum_ms));
        const double m = takd(open_.max_ms);
        if (m > c.max_ms.load(std::memory_order_relaxed)) c.max_ms.store(m, std::memory_order_relaxed);
    }
    // ---- any thread ----
    Stats stats(int c) const {
        const Agg& a = c == kAll ? all_ : cls_[c >= 0 && c < kAll ? c : kGameplay];
        Stats s;
        s.frames = a.frames.load(std::memory_order_relaxed);
        s.over33 = a.over33.load(std::memory_order_relaxed);
        s.over50 = a.over50.load(std::memory_order_relaxed);
        s.sum_ms = a.sum_ms.load(std::memory_order_relaxed);
        s.max_ms = a.max_ms.load(std::memory_order_relaxed);
        return s;
    }
    Snapshot snapshot() const {
        Snapshot s;
        for (int c = 0; c < kClasses; ++c) s[static_cast<std::size_t>(c)] = stats(c);
        return s;
    }
    // "<prefix>cls=gameplay frames=.. over33=.. over50=.. max_ms=.. mean_ms=.. blk_frames=.. blk_over33=.. blk_over50=.."
    // for one class; blk_* are the counts since `prev` (the snapshot of the previous diag block).
    static std::string format(int c, const Stats& cur, const Stats& prev) {
        char b[256];
        const double mean = cur.frames ? cur.sum_ms / static_cast<double>(cur.frames) : 0.0;
        std::snprintf(b, sizeof b,
                      "cls=%s frames=%llu over33=%llu over50=%llu max_ms=%.1f mean_ms=%.2f blk_frames=%llu blk_over33=%llu blk_over50=%llu",
                      cls_name(c), static_cast<unsigned long long>(cur.frames), static_cast<unsigned long long>(cur.over33),
                      static_cast<unsigned long long>(cur.over50), cur.max_ms, mean,
                      static_cast<unsigned long long>(cur.frames - std::min(cur.frames, prev.frames)),
                      static_cast<unsigned long long>(cur.over33 - std::min(cur.over33, prev.over33)),
                      static_cast<unsigned long long>(cur.over50 - std::min(cur.over50, prev.over50)));
        return b;
    }
    // One line per class that has frames (all always), each prefix + body + "\n"; updates `prev` to the current counts.
    std::string lines(const char* prefix, Snapshot& prev) const {
        std::string out;
        const Snapshot now = snapshot();
        for (int c = 0; c < kClasses; ++c) {
            const auto i = static_cast<std::size_t>(c);
            if (c != kAll && now[i].frames == 0) continue;
            out += std::string(prefix) + format(c, now[i], prev[i]) + "\n";
        }
        prev = now;
        return out;
    }

private:
    using Ctr = std::atomic<std::uint64_t>;
    using Dbl = std::atomic<double>;
    struct Agg {
        Ctr frames{0}, over33{0}, over50{0};
        Dbl sum_ms{0}, max_ms{0};
    };
    static void add(Ctr& c, std::uint64_t n) { c.store(c.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
    static void addd(Dbl& c, double n) { c.store(c.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
    static std::uint64_t take(Ctr& c) { return c.exchange(0, std::memory_order_relaxed); }
    static double takd(Dbl& c) { return c.exchange(0.0, std::memory_order_relaxed); }
    static void note(Agg& a, double ms) {
        add(a.frames, 1);
        if (ms > kOver33Ms) add(a.over33, 1);
        if (ms > kOver50Ms) add(a.over50, 1);
        addd(a.sum_ms, ms);
        if (ms > a.max_ms.load(std::memory_order_relaxed)) a.max_ms.store(ms, std::memory_order_relaxed);
    }
    Agg cls_[kAll];
    Agg open_;
    Agg all_;
};

}  // namespace ngb::gfx
