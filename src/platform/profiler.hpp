// SPDX-License-Identifier: GPL-3.0-or-later
// Console and host self-profiler, aggregation side (docs/perf/PROFILER.md). A sampling thread (prof_sampler.hpp) feeds
// one sample per tick: the guest thread's program counter as an offset in the executable (0 = unknown), the guest
// state and the render phase (prof_hooks.hpp). The presenter feeds one FrameTimes per presented frame. Samples are
// grouped into scenes (a 10 s window, closed early by a marker) and each scene becomes a few compact PROF lines for
// the diag log: the top functions with sample counts, state/phase counts and p50/p95/p99 of the per-frame breakdown.
//
// Portable (no libnx), thread safe (one mutex; the sampler runs at ~1 kHz, frames at 60 Hz), memory bounded (fixed
// tables), output bounded (Config::max_bytes for the whole run, degraded scene by scene, with room kept for the run
// total). Only offsets, counters and labels: no game data, no names (names are resolved by scripts/diag-summary from a
// local symbol map that never enters the repo).
//
// Output (all lines start with PROF or are HOT or WORST; fields are name=value without spaces):
//   PROF_CFG v=1 hz=500 scene_ms=10000 top=30 key=fn|pc64 src=<source> max_bytes=65536
//   (gframe is the game's own frame: ms between guest flips; frame is per presented frame. Both lines are in ms.)
//   PROF s=<n|T> t=<start s> ms=<length> samples=<n> nopc=<n> [label=<x>] cls=<class> guest=lifted:..,shim:.. render=parse:..,..
//        frames=<n> frame=<p50>/<p95>/<p99> gframe=<p50>/<p95>/<p99> over30=<n> guest_cpu=<p50>/<p95>/<p99> pusher=.. render=.. gpu_wait=.. vblank=..  (ms)
//   HOT s=<n|T> r=<rank> id=0x<offset> n=<samples>
//   WORST s=<n|T> r=<rank> frame=<ms> guest_cpu=<ms> pusher=<ms> render=<ms> gpu_wait=<ms> vblank=<ms> why=<phase>
//        (8 slowest frames; why = frame_cause)
//   PROF_CLASS cls=<class> scenes=<n> gframes=<n> gframe=<p50>/<p95>/<p99> over30=<n> over30_pct=<x> worst=<ms> why=<phase> s=<n>
//        (at the end of the run, one per class seen: game-frame percentiles over every scene of the class, game frames
//        over kBudget30Ms; for movie scenes over30 is the cinematic drop counter)
//   HOTR s=<n|T|cls> r=<rank> id=0x<offset> n=<samples> [of=<busy render samples>]   (render thread, busy phases only:
//        top 5 per full scene, top 8 per class after its PROF_CLASS line, top 30 for the run)
//   PROF_END scenes=<written> dropped=<n> lost=<n> bytes=<n>
// "T" is the whole run. id is the start offset of the function when a symbol table is set (key=fn), else the offset
// rounded down to 64 bytes (key=pc64: .text offset >> 6; the summary script merges those into functions with the map).
#pragma once
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "prof_hooks.hpp"

namespace ngb::prof {

struct Config {
    unsigned hz = 500;                    // sampling rate, 20..2000
    unsigned scene_ms = 10000;            // window length, 1000..120000
    unsigned top_n = 30;                  // functions per scene, 1..40
    std::size_t max_bytes = 64 * 1024;    // output of the whole run, >= 8192
    const char* source = "pc";            // what produced the pcs: "pc" (thread context), "slot", "synthetic"
    static Config clamped(Config c);
};

// Times of one presented frame, in milliseconds.
struct FrameTimes {
    double frame = 0;   // wall time of the guest frame (flip to flip)
    double guest_cpu = 0, pusher = 0, render = 0, gpu_wait = 0, vblank_wait = 0;
};
constexpr int kFrameMetrics = 5;
constexpr unsigned kWorst = 8;
const char* frame_metric_name(int i);   // guest_cpu, pusher, render, gpu_wait, vblank
// The phase that dominates one slow frame: the largest of the five metrics, or "unattributed" when none reaches a
// quarter of the frame (time outside every measured phase, e.g. a compile or I/O wait the presenter does not see).
const char* frame_cause(const FrameTimes& f);

// Scene classes (heuristic, from the scene's own counters; docs/perf/PROFILER.md): menu, movie, loading, gameplay.
enum SceneClass : std::uint8_t { kClsMenu = 0, kClsMovie, kClsLoading, kClsGameplay, kSceneClasses };
const char* scene_class_name(int c);
constexpr double kBudget30Ms = 34.0;   // a game frame over this missed 30 fps (33.3 ms plus 0.7 ms of jitter)

// Millisecond histogram: 0.25 ms bins up to 50 ms and one overflow bin (the largest sample is kept for it).
class MsHistogram {
public:
    static constexpr int kBins = 200;
    static constexpr double kBinMs = 0.25;
    void add(double ms);
    std::uint64_t count() const { return n_; }
    double max() const { return max_; }
    double percentile(double p) const;   // nearest rank, never above the largest sample; 0 when empty
    void reset() { *this = MsHistogram(); }
    void merge(const MsHistogram& o);
private:
    std::uint32_t b_[kBins + 1] = {};
    std::uint64_t n_ = 0;
    double max_ = 0;
};

// Fixed-size open-addressing counter table keyed by a 32-bit id (the start offset of a function). Never grows: when
// full, new keys are counted in lost().
class KeyCounts {
public:
    explicit KeyCounts(unsigned slots_pow2);
    void add(std::uint32_t key, std::uint32_t n = 1);
    std::uint64_t lost() const { return lost_; }
    std::size_t distinct() const { return used_; }
    // The n largest counts, descending; ties by lower key.
    std::vector<std::pair<std::uint32_t, std::uint64_t>> top(std::size_t n) const;
    void reset();
private:
    std::vector<std::uint32_t> key_;     // key + 1, 0 = empty
    std::vector<std::uint32_t> count_;
    std::size_t used_ = 0;
    std::uint64_t lost_ = 0;
    unsigned mask_;
};

class Profiler {
public:
    explicit Profiler(const Config& c = Config());
    ~Profiler();
    Profiler(const Profiler&) = delete;
    Profiler& operator=(const Profiler&) = delete;
    const Config& config() const { return cfg_; }

    // Optional symbol table: sorted function start offsets and the end offset of the last one. With it samples are keyed
    // by function start (key=fn); without, by the offset rounded down to 64 bytes (key=pc64). Call before sampling.
    void set_symbols(std::vector<std::uint32_t> sorted_starts, std::uint32_t end);

    // record: the render split's record thread phase (prof_hooks.hpp g_record; idle when the split is off).
    void sample(std::uint64_t t_ms, std::uint32_t pc_offset, std::uint8_t guest, std::uint8_t render,
                std::uint8_t record = kRenderIdle);
    // One render-thread sample (rc8): its pc as an offset in the executable (0 = unknown), taken only while the render
    // thread is in a busy phase. Counted per scene, per scene class and for the run (HOTR lines).
    void render_sample(std::uint64_t t_ms, std::uint32_t pc_offset);
    void frame(std::uint64_t t_ms, const FrameTimes& f);
    void guest_flip(std::uint64_t t_ms, double interval_ms);   // one guest flip (a game frame): ms since the previous one
    void marker(std::uint64_t t_ms, std::string_view label);   // closes the open scene; the next one carries the label
    void finish(std::uint64_t t_ms);                           // closes the scene, appends the run total and PROF_END (once)

    std::string take_output();                 // the lines produced since the last call (each ends with \n)
    std::size_t emitted_bytes() const;         // everything produced so far, taken or not
    std::uint64_t scenes_written() const;
    std::uint64_t scenes_dropped() const;

private:
    struct Scene {
        std::uint64_t t0 = 0, samples = 0, nopc = 0, frames = 0;
        std::uint64_t guest[kGuestStates] = {}, render[kRenderPhases] = {}, record[kRenderPhases] = {};
        MsHistogram h[kFrameMetrics], hframe, hgframe;
        FrameTimes worst[kWorst];
        unsigned nworst = 0;
        std::uint64_t over30 = 0;   // game frames (guest flips) longer than kBudget30Ms
        void note_worst(const FrameTimes& f);
        KeyCounts pcs{12};
        KeyCounts rpcs{10};          // render-thread pcs (busy phases only)
        std::uint64_t rsamples = 0;
        std::string label;
        bool empty() const { return samples == 0 && frames == 0; }
        void reset(std::uint64_t t, std::string l);
    };
    void roll(std::uint64_t t_ms);                       // lock held
    void close_scene(std::uint64_t t_end, bool is_total); // lock held
    std::uint32_t key_of(std::uint32_t pc) const;
    std::string block(const char* sid, const Scene& s, std::uint64_t t_start_ms, std::uint64_t len_ms, int level) const;
    void push(const std::string& s);
    SceneClass classify(const Scene& s) const;
    void add_to_class(const Scene& s, std::uint64_t scene_no);   // lock held
    struct ClassAgg {
        std::uint64_t scenes = 0, over30 = 0;
        MsHistogram hg;
        FrameTimes worst;
        std::uint64_t worst_scene = 0;
        std::uint64_t rsamples = 0;
        KeyCounts rpcs{12};
    };
    ClassAgg cls_[kSceneClasses];

    Config cfg_;
    mutable std::mutex mu_;
    std::vector<std::uint32_t> syms_;
    std::uint32_t sym_end_ = 0;
    bool started_ = false, finished_ = false;
    std::uint64_t run_t0_ = 0, last_t_ = 0, scene_no_ = 0, dropped_ = 0;
    Scene cur_, run_;
    std::string pending_label_;
    std::string out_;
    std::size_t emitted_ = 0;
};

}  // namespace ngb::prof
