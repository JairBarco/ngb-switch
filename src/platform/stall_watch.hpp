// SPDX-License-Identifier: GPL-3.0-or-later
// RC12 stall watchdog (docs/perf/EVENT_TRACE.md, RC12 spec 3.1). Runs on the self-profiler's sampling thread (one
// feed() per tick, ~2 ms at 500 Hz), never on a critical thread. It watches four progress signals:
//   guest   no guest flip for more than stall_ms (100 ms)
//   pusher  the pusher has work queued and its progress counter has not moved for more than stall_ms
//   present no frame presented for more than stall_ms
//   audio   an audio ring underrun
// A stall opens at the first tick one of them trips and closes after merge_ms without any. Every tick inside it is
// classified from what the threads were doing (classify_tick: the guest zone, the decoding and record threads' render
// phases, the scheduler's device-hold flag, the scheduler's wake latency); the stall's cause is the class with the most
// ticks, "unknown" when none has at least 40 % (a failure to investigate, never an accepted result). Shorter frame misses
// (a present interval over two refreshes but under stall_ms) are only counted, by class, in STALL_SUM.
//
// before_ms/after_ms around the trigger, the watchdog copies the event rings (event_trace.hpp) once and reduces them to a
// few numbers (longest kernel wait, device-hold time, FIFO GET/PUT, interrupts, I/O and upload spans...) for the
// STALL_EVENT line, and for the first snapshots also to STALL_SPANS / STALL_TOP lines. Output is bounded (max_bytes for
// the run, max_events lines, max_snapshots snapshots); it never changes what the game does.
//
// Lines (fields name=value, no spaces in values):
//   STALL_CFG v=1 stall_ms=.. refresh_ms=.. merge_ms=.. before_ms=.. after_ms=.. rings=16x16384 min_span_us=..
//   STALL_EVENT n=.. host_monotonic_ns=.. t_s=.. dur_ms=.. trigger=guest+pusher+present+audio cause=.. share=.. mix=..
//       state=.. zone=.. render=.. record=.. guest_thread_id=.. guest_pc_or_runtime_symbol=0x.. pc_samples=..
//       wait_object_type=event|semaphore|mutant|timer|thread|delay|none wait_object_id=<slot> wait_owner_or_signaler=..
//       requested_timeout=<guest ns|inf> computed_deadline=<guest ns|inf> kernel_ordinal=.. actual_wait_ns=..
//       completion_status=0x.. fifo_get=0x.. fifo_put=0x.. pusher_busy=.. pending_interrupts=..
//       io_queue_depth=.. decompression_queue_depth=.. upload_queue_depth=.. gpu_wait_reason=.. renderer_queue_depth=..
//       audio_ring_fill_frames=.. audio_hardware_queue_depth=na scheduler_wake_latency_ns=.. dev_hold_ms=.. flips=..
//       presents=.. underruns=.. guest_oncpu_pct=.. offcpu_zone=.. reanchors=.. ends_in_reanchor=0|1 coverage_ms=..
//   STALL_SPANS n=.. role=.. kind=.. sub=.. count=.. total_ms=.. max_ms=..   (snapshot: span totals, largest first)
//   STALL_TOP n=.. r=.. role=.. kind=.. sub=.. at_ms=.. dur_ms=.. a=.. b=..   (snapshot: longest single spans)
//   STALL_SUM stalls=.. emitted=.. suppressed=.. by_cause=a:n,.. ms_by_cause=a:ms,.. present_misses=..
//       miss_by_cause=a:n,.. underruns=.. snapshots=.. dropped_events=.. ticks=..
#pragma once
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "event_trace.hpp"

namespace ngb::etrace {

enum Cause : std::uint8_t { kExecution = 0, kSchedStarvation, kGuestWait, kDeviceSync, kStorage, kDecode, kUpload,
                            kPipeline, kPresentWait, kUnknown, kCauses };
const char* cause_name(int c);

// One watchdog sample.
struct Tick {
    std::int64_t t_ns = 0;
    std::uint32_t pc = 0;              // the guest host thread's pc (offset in the executable, 0 = unknown)
    std::uint8_t guest = 0, render = 0, record = 0;   // prof::Guest / prof::Render
    std::uint8_t aux = 0;              // bit per prof::Aux kind busy
    bool dev_hold = false;             // inside a scheduler device hold
    bool pusher_busy = false, have_pusher = false;
    std::uint32_t flips = 0, presents = 0;
    std::uint64_t pusher_progress = 0, underruns = 0;
    std::int64_t sched_lat_ns = 0;     // largest readied-to-running latency (guest ns) since the previous tick
    std::int64_t cpu_ns = -1;          // the guest host thread's cumulative CPU time (-1 = unknown)
    std::uint64_t reanchors = 0;       // real-time vblank re-anchors so far
    std::int64_t model_hold_ns = 0;
    std::uint32_t render_queue = 0;    // render split queue depth at the last flip    // --cpu-slow: cumulative time the CPU model kept the guest stopped
    int oncpu_pct = -1;                // set by feed(): guest thread CPU time / wall time since the previous tick
};
// Every valid event of every ring with from <= t <= to (unsorted; events a writer may have overwritten during the copy
// are left out). For tests and the watchdog; never call it on a critical thread.
struct RawEvent {
    std::int64_t t;
    std::uint64_t w1, w2, w3;
    std::uint32_t role;
};
std::vector<RawEvent> read_events(std::int64_t from, std::int64_t to);

// The class of one tick (docs/perf/EVENT_TRACE.md has the table).
Cause classify_tick(const Tick& t);
// A Tick from the process-wide slots (prof_hooks.hpp, event_trace.hpp, the pusher probes).
Tick sample_now(std::int64_t t_ns, std::uint32_t pc);

struct WatchConfig {
    std::int64_t stall_ns = 100'000'000;
    std::int64_t refresh_ns = 16'666'667;
    std::int64_t merge_ns = 300'000'000;
    std::int64_t present_live_ns = 5'000'000'000;   // presents silent longer than this no longer trip (see feed())
    std::int64_t before_ns = 3'000'000'000;
    std::int64_t after_ns = 2'000'000'000;
    unsigned arm_flips = 60;           // armed once the game has flipped this many frames (not during boot)
    unsigned max_events = 200;         // STALL_EVENT lines per run
    unsigned max_snapshots = 8;        // STALL_SPANS/STALL_TOP blocks per run
    std::size_t max_bytes = 64 * 1024; // all output of the run
    double min_share = 0.40;           // below it the cause is unknown
};

class Watchdog {
public:
    explicit Watchdog(const WatchConfig& c = WatchConfig());
    ~Watchdog();
    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;
    void feed(const Tick& t);                     // the sampling thread
    std::string take_output();                    // lines produced since the last call (any thread)
    void finish(std::int64_t now_ns);             // closes an open stall, appends STALL_SUM (once)
    std::uint64_t stalls() const;
    std::uint64_t by_cause(Cause c) const;
    const WatchConfig& config() const { return cfg_; }

    // Implementation detail, public for event_trace.cpp's helpers.
    struct Detail;
    struct Episode;
private:
    void open(const Tick& t, unsigned trig, std::int64_t t0);
    void count_tick(Episode& e, const Tick& t);
    void collect(Episode& e, std::int64_t to_ns);
    void close_and_emit(Episode& e);
    void line(const std::string& s);
    WatchConfig cfg_;
    mutable std::mutex mu_;
    struct State;
    State* s_;
};

}  // namespace ngb::etrace
