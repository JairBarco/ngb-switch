// SPDX-License-Identifier: GPL-3.0-or-later
// Session diagnostics the NRO writes to the SD card (logs/diag-NNN.txt): frame-time histograms per preset and dock state,
// periodic memory/texture-cache/I-O blocks and CRASH lines. Everything here is portable (no libnx) so the host tests cover
// it; the console glue in src/switch/boot/main.cpp only supplies the numbers. Counters and labels only: no guest data, no
// paths, no personal data. The file is written on a periodic tick and at exit/crash, never per frame, and is size-bounded.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "audio_pacer.hpp"

namespace ngb::platform {

// Frame-time histogram. Buckets (ms): <16.7, <20, <25, <33.3, <40, <50, >=50. Count, mean, max, and p95/p99 estimated by
// linear interpolation inside the bucket that holds the rank (the last bucket is capped at the largest sample).
class FrameHistogram {
public:
    static constexpr int kBuckets = 7;
    static constexpr double kEdges[kBuckets - 1] = {16.7, 20.0, 25.0, 33.3, 40.0, 50.0};
    void add(double ms);
    uint64_t count() const { return n_; }
    uint64_t bucket(int i) const { return b_[i]; }
    double mean() const { return n_ ? sum_ / static_cast<double>(n_) : 0.0; }
    double max() const { return max_; }
    double percentile(double p) const;   // p in (0, 100]; 0 when empty
    std::string format() const;          // "n=.. mean=.. p95=.. p99=.. max=.. b<16.7=.. b<20=.. ... b>=50=.."
private:
    uint64_t b_[kBuckets] = {};
    uint64_t n_ = 0;
    double sum_ = 0, max_ = 0;
};

// One histogram per (preset label, docked) pair. Labels are the literals of settings::to_string(QualityPreset).
class FrameStatsTable {
public:
    void add(const char* preset, bool docked, double ms);
    std::string format() const;          // one "FRAMES preset=.. mode=.. <histogram>" line per pair, empty when none
    size_t pairs() const { return e_.size(); }
    const FrameHistogram* find(const char* preset, bool docked) const;
private:
    struct Entry { std::string preset; bool docked; FrameHistogram h; };
    std::vector<Entry> e_;
    size_t last_ = 0;                    // the entry used by the previous add (frames repeat the same pair)
};

// "CRASH <reason> at <where> after <s>s". `pc_kind` is "guest pc", "host pc" or empty (unknown); the reason has control
// characters replaced so the entry is exactly one line.
std::string format_crash_line(std::string_view reason, std::string_view pc_kind, uint64_t pc, double seconds);

// "hits=.. misses=.. hit_rate=0.xxx" (hit_rate 0 when there were no lookups).
std::string format_hit_rate(uint64_t hits, uint64_t misses);

// Specialised-pipeline counters (ADR 0028 amendment 3, Q-02): "PIPELINES recipes=.. skipped=.. prewarmed=.. prewarm_ms=..
// ondemand=.. built=.. spec_draws=.. uber_draws=.. fallback_frames=..". `ondemand` is what the startup prewarm should drive down.
struct PipelineCounters {
    bool valid = false;
    uint64_t recipes_loaded = 0, recipes_skipped = 0, prewarmed = 0, ondemand = 0, built = 0, spec_draws = 0, uber_draws = 0,
             fallback_frames = 0;
    double prewarm_ms = 0;
    // Compile accounting: uber twins built on the worker, worker compile time, draws skipped while a twin compiled, and
    // pipelines built ON the render thread (what blocks a frame; the goal is 0), saves of the cache files.
    uint64_t uber_built = 0, skipped_draws = 0, sync_compiles = 0, saves = 0;
    double compile_ms = 0, compile_max_ms = 0, sync_ms = 0, sync_max_ms = 0;
    // rc7: draws that waited for their uber twin instead of being skipped (NGB_PGRAPH_DRAW_WAIT), recipes still to prewarm.
    uint64_t draw_waits = 0, prewarm_left = 0;
    uint64_t cache_loaded = 0, cache_hits = 0, cache_misses = 0;   // blob bytes loaded at open; creation feedback
    const char* recipes_status = "none";
    double draw_wait_ms = 0, draw_wait_max_ms = 0;
    uint64_t draw_wait_timeouts = 0;   // waits that hit the cap: the draw was skipped
    uint64_t urgent_built = 0;         // rc11 P1: twins built on the urgent compile thread
    double urgent_ms = 0;
    // rc11 R3: " stage_pipelines=.. stage_vs=.. stage_fs=.. stage_per_pipeline=.. stage_cls=..": pipelines built and the
    // distinct vertex / fragment stages among them (NVK compiles per stage: the stage count drives compile time), and
    // per profiler scene class "cls:pipelines/new_vs/new_fs" ("none" without the profiler).
    uint64_t stage_pipelines = 0, stage_vs = 0, stage_fs = 0;
    std::string stage_classes = "none";
};
std::string format_pipeline_counters(const PipelineCounters& c);

// Audio output (ADR 0039): "AUDIO vp_pace=wall|guest secs=.. underruns=.. underruns_per_s=.. latency_ms=.. fill_ms=..
// fill_avg_ms=.. fill_min_ms=.. fill_max_ms=.. target_ms=.. drift_ppm=.. concealed_ms=.. dropped_ms=.. starts=..
// out_frames=.. nonsilent=.. vp_frames=.. vp_skipped=.. sink_dropped=..". Rates are per second of device output since the
// first start; latency_ms is the average ring fill plus the device queue. audio_counters() fills the pacer's part.
struct AudioCounters {
    bool valid = false, paced = false;
    double secs = 0, fill_ms = 0, fill_avg_ms = 0, fill_min_ms = 0, fill_max_ms = 0, target_ms = 0, device_ms = 0;
    double concealed_ms = 0, dropped_ms = 0;
    // RC12: what the concealed time was: replayed (repeated audio), synthesized (decay of the last sample), silence (missing).
    double replayed_ms = 0, synth_ms = 0, silence_ms = 0;
    int64_t drift_ppm = 0;
    uint64_t underruns = 0, starts = 0, out_frames = 0, nonsilent = 0, vp_frames = 0, vp_skipped = 0, sink_dropped = 0;
    // The s16 conversion: samples clamped to 16 bits (L and R each) and the 32-sample frames that had any (cumulative).
    uint64_t clipped = 0, clipped_blocks = 0;
};
AudioCounters audio_counters(const AudioPacer::Stats& s, unsigned target_frames, unsigned device_queue_frames);
std::string format_audio_counters(const AudioCounters& c);

// APU_VOICES, one per diag block (cumulative since boot): "APU_VOICES list2d=.. list3d=.. listmp=.. effect_only=..
// voices_on=.. voices_ended=.. max_voices=.. unsupported=.. adpcm_rewrites=..". listNN: voice records the processor
// handled per list (per voice and 32-sample frame); effect_only: voices the mixer played only through effect-send bins
// (monitor rule); max_voices: most voice records in one frame; adpcm_rewrites: cached ADPCM blocks the title rewrote.
struct ApuVoiceCounters {
    bool valid = false;
    uint64_t list2d = 0, list3d = 0, listmp = 0, effect_only = 0, voices_on = 0, voices_ended = 0, max_voices = 0,
             unsupported = 0, adpcm_rewrites = 0;
    // Feed tracking (ADR 0043), appended when `feed` is set: " rings=.. ring_stale=.. ssl_stale=.. holds=.. held_ms=..
    // holds_given_up=..". rings: looping buffers the guest rewrites while they play; ring_stale / ssl_stale: times the
    // processor played samples it had already played there (the guest had not written: a replay); holds: times a voice
    // waited at the guest's write point instead; held_ms: voice time spent waiting; holds_given_up: waits that hit the cap.
    // ADR 0046 (the voice processor on its own thread), appended: " stall_pauses=.. stall_ms=..": guest-fed voices paused
    // while the guest thread was stalled, and the voice time paused.
    bool feed = false;
    uint64_t rings = 0, ring_stale = 0, ssl_stale = 0, held_frames = 0, holds = 0, holds_given_up = 0;
    uint64_t stall_pauses = 0, stall_frames = 0;
    // rc11 lane C, appended when `feed` is set: " trap_lost_ms=.. halt_lost_ms=.. other_lost_ms=.. traps=..": voice
    // processor time lost (not run, never made up) while the FE was trapped / halted / otherwise not runnable, and the
    // idle-voice traps raised.
    uint64_t lost_trapped = 0, lost_halted = 0, lost_other = 0, traps = 0;
};
std::string format_apu_voices(const ApuVoiceCounters& c);

// APU_RT, one per diag block (RC12 spec 4.3): the real-time behaviour of the two audio threads since the previous
// block. "APU_RT vp_iters=.. vp_late_max_us=.. vp_lock_wait_max_us=.. vp_chunk_max_us=.. mix_block_avg_us=..
// mix_block_max_us=.. sink_dropped=..". vp_*: the voice processor thread (2 ms period): loop iterations, its latest
// wake-up, its longest wait for the APU lock it shares with the guest's register accesses, and the longest it held that
// lock for one chunk of frames. mix_*: the mixer thread's cost per 5 ms block (max is since boot). sink_dropped: frames
// the mixer could not hand to the output ring within 100 ms (cumulative).
struct ApuRtCounters {
    bool valid = false;
    uint64_t vp_iters = 0, vp_late_max_ns = 0, vp_lock_wait_max_ns = 0, vp_chunk_max_ns = 0;
    uint64_t mix_blocks = 0, mix_ns = 0, mix_max_block_ns = 0, sink_dropped = 0;
};
std::string format_apu_rt(const ApuRtCounters& c);

// Which session file to use in logs/ and which old ones to delete. `existing` are file names in the folder; only
// "diag-NNN.txt" and "diag-NNN.old.txt" are looked at. The new session is one above the highest number; sessions at or
// below (new - keep) are listed in `prune`.
std::string plan_session(const std::vector<std::string>& existing, int keep, std::vector<std::string>* prune);
std::string session_old_name(const std::string& name);   // "diag-003.txt" -> "diag-003.old.txt"

// A size-bounded append-only text file with an in-memory buffer. append() is memory only; flush() writes it. When the file
// would exceed max_bytes the current file moves to the .old name (replacing an older one) and a fresh file starts, so at
// most about 2 * max_bytes are kept. The buffer itself is capped at max_bytes (oldest text dropped).
class DiagLog {
public:
    explicit DiagLog(size_t max_bytes = 1u << 20) : max_(max_bytes) {}
    ~DiagLog() { close(); }
    bool open(const std::string& path);          // truncates nothing: appends to an existing file
    void close();                                // flush + close
    void append(std::string_view text);          // memory only; a missing trailing newline is added
    bool flush();
    // Crash path: appends `line` and writes everything now. Safe to call from an exception or signal handler of this
    // process: it never blocks on the buffer lock (when another thread holds it, only `line` is written, by itself).
    void crash(std::string_view line);
    size_t pending_bytes() const { return pending_.size(); }
    uint64_t file_bytes() const { return file_bytes_; }
    int rotations() const { return rotations_; }
    const std::string& path() const { return path_; }
private:
    bool write_out(const std::string& s);        // under the lock
    void rotate();
    std::string path_;
    size_t max_;
    std::string pending_;
    uint64_t file_bytes_ = 0;
    int rotations_ = 0;
    std::atomic_flag busy_ = ATOMIC_FLAG_INIT;
};

// Process-wide crash target: the console glue registers the session log once; fault/abort/out-of-memory hooks call
// diag_crash() with whatever they know. Time since start comes from a steady clock read at diag_crash_register().
void diag_crash_register(DiagLog* log);
void diag_crash(std::string_view reason, std::string_view pc_kind = {}, uint64_t pc = 0);
// Same, with the seconds supplied (host tests).
void diag_crash_at(std::string_view reason, std::string_view pc_kind, uint64_t pc, double seconds);
// Lists names in `dir` (no recursion). Empty when the folder cannot be read.
std::vector<std::string> list_dir(const std::string& dir);
// Creates logs/, picks the session name, prunes old sessions, opens it. Returns the file name ("" on failure).
std::string diag_open_session(DiagLog& log, const std::string& dir, int keep = 5);

}  // namespace ngb::platform
