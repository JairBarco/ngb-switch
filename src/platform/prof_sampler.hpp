// SPDX-License-Identifier: GPL-3.0-or-later
// The sampling thread of the self-profiler (docs/perf/PROFILER.md): every 1/hz s it asks a PcSource for the guest host
// thread's program counter (an offset in the executable, 0 = unknown), reads the zone and render-phase slots
// (prof_hooks.hpp) and feeds Profiler::sample. Portable; the platform part is the PcSource: the console one (libnx,
// src/switch/boot/main.cpp) pauses the guest thread and reads its context, the host one (macOS) suspends it with Mach.
// The source must not allocate or lock while it holds the target stopped.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>

#include "profiler.hpp"

namespace ngb::prof {

using PcSource = std::function<std::uint32_t()>;

struct SamplerStats {
    std::uint64_t ticks = 0;       // samples taken
    std::uint64_t missed = 0;      // ticks skipped because the thread ran late (re-anchored)
    std::uint64_t source_ns = 0;   // total time inside the PcSource: the target is stopped for most of it (the overhead)
    std::uint64_t no_pc = 0;       // source returned 0
};

class Sampler {
public:
    // on_thread_start runs first on the sampler thread (core and priority on the console).
    Sampler(Profiler& p, PcSource src, std::function<void()> on_thread_start = {});
    ~Sampler() { stop(); }
    // Optional second source: the render thread's pc, asked only while the render phase slot is busy (rc8). Call
    // before start().
    void set_render_source(PcSource s) { rsrc_ = std::move(s); }
    bool start();
    void stop();
    SamplerStats stats() const;
    // "PROF_COST hz=.. ticks=.. missed=.. no_pc=.. src_us_avg=.. stopped_pct=.." : the sampling cost in the log.
    std::string cost_line() const;
    std::uint64_t now_ms() const;   // the clock the samples use (ms since start())
private:
    void run();
    Profiler& p_;
    PcSource src_, rsrc_;
    std::function<void()> on_start_;
    std::thread th_;
    std::atomic<bool> stop_{false}, running_{false};
    std::atomic<std::uint64_t> ticks_{0}, missed_{0}, src_ns_{0}, no_pc_{0};
    std::int64_t t0_ns_ = 0, t_stop_ns_ = 0;
};

#if defined(__APPLE__)
// Host PcSource: suspends `target`, reads its pc, resumes it; the offset is relative to the main executable's image.
// Returns an empty function when the thread is invalid or the architecture is not handled.
PcSource make_host_pc_source(std::thread::native_handle_type target);
#endif

}  // namespace ngb::prof
