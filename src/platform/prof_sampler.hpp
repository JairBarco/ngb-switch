// SPDX-License-Identifier: GPL-3.0-or-later
// The sampling thread of the self-profiler (docs/perf/PROFILER.md): every 1/hz s it asks a PcSource for the guest host
// thread's program counter (an offset in the executable, 0 = unknown), reads the zone and render-phase slots
// (prof_hooks.hpp) and feeds Profiler::sample. Portable; the platform part is the PcSource: the console one (libnx,
// src/switch/boot/main.cpp) pauses the guest thread and reads its context, the host one (macOS) suspends it with Mach.
// The source must not allocate or lock while it holds the target stopped.
#pragma once
#include <cstdio>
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
    // rc11 stall trace (host harness, local measurement). Call before start().
    // Raw trace: one line per tick, "t_us guest render record aux_io aux_prefetch aux_compile aux_urgent guest_flips
    // presents pc" (zone and phase numbers as in prof_hooks.hpp; pc = offset in the executable, hex). Counters only.
    void set_raw(std::FILE* f) { raw_ = f; }
    // CPU-speed model: after each tick, `hold(mask, ns)` keeps the threads in `mask` (bit 0 guest, 1 decoder, 2 record)
    // stopped for ns; the mask holds the threads that were doing CPU work at the tick, so each runs at 1/factor speed
    // while waits (GPU, vblank, I/O, compiles) keep their real duration.
    void set_cpu_model(unsigned factor, std::function<void(unsigned mask, std::int64_t ns)> hold) {
        slow_ = factor;
        hold_ = std::move(hold);
    }
    // RC12 stall watchdog (stall_watch.hpp): called on the sampler thread after every tick with the tick's steady-clock
    // time (the event trace's timebase) and the guest pc it read. Call before start().
    void set_tick_hook(std::function<void(std::int64_t t_ns, std::uint32_t pc)> h) { tick_ = std::move(h); }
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
    std::FILE* raw_ = nullptr;
    unsigned slow_ = 0;
    std::int64_t resumed_ns_ = 0;
    std::function<void(unsigned, std::int64_t)> hold_;
    std::function<void()> on_start_;
    std::function<void(std::int64_t, std::uint32_t)> tick_;
    std::thread th_;
    std::atomic<bool> stop_{false}, running_{false};
    std::atomic<std::uint64_t> ticks_{0}, missed_{0}, src_ns_{0}, no_pc_{0};
    std::int64_t t0_ns_ = 0, t_stop_ns_ = 0;
};

#if defined(__APPLE__)
// Host PcSource: suspends `target`, reads its pc, resumes it; the offset is relative to the main executable's image.
// Returns an empty function when the thread is invalid or the architecture is not handled.
PcSource make_host_pc_source(std::thread::native_handle_type target);
// Host CPU-speed model for Sampler::set_cpu_model: stops the guest thread (`guest`), the decoding thread and the record
// thread (which announce themselves through prof_hooks.hpp g_thread_hook) for the given time. Call before the run starts.
std::function<void(unsigned, std::int64_t)> make_host_hold(std::thread::native_handle_type guest);
#endif

}  // namespace ngb::prof
