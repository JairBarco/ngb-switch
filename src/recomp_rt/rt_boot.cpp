// SPDX-License-Identifier: GPL-3.0-or-later
#include "rt_boot.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <cstdio>
#include <ctime>
#if defined(__APPLE__)
#include <libproc.h>
#include <unistd.h>
#endif
#if (defined(NGB_PERF) && NGB_PERF > 0) || defined(__APPLE__) || defined(__linux__)
#include <dlfcn.h>
#endif
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <thread>

#include "exports.hpp"
#include "guest_space.hpp"
#include "kernel.hpp"
#include "sha1_hex.hpp"
#include "mem_budget.hpp"
#include "mmio_fault.hpp"
#include "ngb_perf.h"
#include "ngb_rt.h"
#include "posix_fault_host.hpp"
#include "../platform/prof_hooks.hpp"
#include "apu_ab.hpp"
#include "apu_reverb.hpp"
#include "archive_vfs.hpp"
#include "crash_context.hpp"
#include "event_trace.hpp"
#include "posix_vfs.hpp"
#include "pusher_guard.hpp"
#include "rt_fibers.hpp"
#include "sched_adapter.hpp"
#include "service_tick.hpp"
#include "vblank.hpp"
#include "scheduler.hpp"
#include "xbe_image.hpp"
#include "usb_ohci.hpp"
#include "xbox_devices.hpp"
#include "pad_source.hpp"
#include "xid_gamepad.hpp"

// Build marker for the packager (`ngb package`, ADR 0020; v2 = reads zpack containers of version 1 and 2, ADR 0034): only a game NRO built with the zpack reader (NGB_HAVE_ZSTD:
// ZpackVfs over game/, src/kshim/file_io.cpp) may be given a compressed game/. Logged at boot, so the linker keeps it.
#if defined(NGB_HAVE_ZSTD)
extern "C" const char ngb_zpack_reader_marker[] = "NGB-ZPACK-READER v2";
#endif

extern "C" volatile uint64_t g_icall_count;  // rt_runtime.cpp: indirect calls made by lifted code

// ADR 0041: why the watchdog switched the pusher back to sync (a string literal), nullptr while it has not.
static std::atomic<const char*> g_pusher_fallback_reason{nullptr};
static std::atomic<bool> g_gs_backoff_on{false};   // GameSpeedConfig::down_backoff of the running controller

namespace ngb::boot {

namespace {

// IGuestCalls for lifted code: run the routine through the generated dispatch on the context's stack (ADR 0023).
class LiftedCalls final : public glue::IGuestCalls {
public:
    uint32_t call(ngb_guest_ctx& ctx, uint32_t routine, const uint32_t* args, uint32_t nargs) override {
        return ngb_rt_enter(routine, ctx.esp, ctx.fs_base, args, nargs);
    }
};

struct Runtime {
    std::string image_hash;   // SHA-1 of the loaded XBE (game_image_hash), written once before the guest starts
    mem::GuestSpace space;
    kshim::KernelConfig cfg;
    kshim::PosixVfs vfs;
    std::unique_ptr<kshim::ArchiveVfs> archive;  // NGBA layout: serves <root>/game from game.zpk.NNN
    std::unique_ptr<kshim::IVfs> vfs_deco;       // harness decorator over the backend (BootOptions::vfs_wrap)
    std::unique_ptr<sched::Scheduler> sched;
    LiftedCalls calls;
    std::unique_ptr<glue::SchedAdapter> adapter;
    std::unique_ptr<kshim::Kernel> kernel;
    mem::MmioBus bus;
    dev::XboxDevices devices;
    // USB host controllers (OHCI): 0xFED00000 and 0xFED08000, 4 KiB each (xboxdevwiki "Memory", unverified), with
    // XID gamepads on USB0's root ports (usb_ohci.hpp, xid_gamepad.hpp).
    dev::OhciController usb0{dev::IrqSource::Usb0}, usb1{dev::IrqSource::Usb1};
    std::unique_ptr<dev::XidGamepad> pads[4];
    std::unique_ptr<dev::UsbHub> hubs[4];  // each controller's internal hub (gamepad on its port 1)
    int64_t usb_last_ns = 0;
    std::unique_ptr<mem::ExceptionSlotPool> pool;
    mem::FaultLog fault_log;
    std::unique_ptr<glue::VblankSource> vblank;
    std::unique_ptr<glue::ServiceTick> service;  // BootOptions::service_point (game NRO pause gate)
    std::unique_ptr<glue::ServiceTick> apu_tick;  // ADR 0039: the paced voice processor's 4 ms service point
    dev::MethodRecorder nv2a_methods;  // counts of the methods the NV2A puller executed (no drawing yet)
    std::vector<uint8_t> xbe;
    BootReport* rep = nullptr;
    std::function<void(const std::string&)> log;
    bool stopping = false;
    std::string relaunch_path;
    uint32_t relaunch_title = 0, relaunch_type = 0;
    std::vector<uint8_t> relaunch_data;
    int64_t window_ns = -1;                    // BootOptions::perf_window_ns, cleared once taken
    bool window_timeline = false;              // perf_window_ns was set: one log line per guest second
    uint64_t tl_words = 0;
    std::function<std::string()> window_probe;
    std::function<void(int64_t)> vblank_probe;  // BootOptions::vblank_probe
    std::unique_ptr<rt::GameSpeed> game_speed;  // ADR 0040 (null when off)
    int64_t throttle_flip_ns = 0;               // BootOptions::throttle_flip_ns (harness A/B)
    uint64_t throttle_flips = 0;
    int64_t gs_wall0 = -1;                      // wall clock at the controller's first vblank
    int64_t gs_last_log = 0;
    std::atomic<uint64_t> gs_frames{0}, gs_ticks{0};
    std::atomic<uint32_t> gs_ticks_now{1};
    std::atomic<uint64_t> gs_backoffs{0}, gs_at_need[4] = {}, gs_light_downs{0}, gs_light_bounces{0};
    std::atomic<uint32_t> gs_down_need{0};
    std::atomic<int> gs_mode_req{-1};           // set_game_speed_mode(), applied at the next vblank
};

Runtime* g = nullptr;  // one boot per process

// ADR 0039: the wall clock the APU's voice processor is paced by when vblanks follow real time (the game NRO). Read
// once at boot (vblank_hooks() takes a lock; XGSCNT reads run inside the fault handler and must not).
int64_t (*g_apu_wall)() = nullptr;
int64_t apu_steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ADR 0046: the paced voice processor on its own host thread (NGB_APU_VP=guest: the rc9 4 ms service tick instead).
bool start_apu_vp_thread(sched::Scheduler& s, dev::Apu& apu) {
    if (dev::ApuAbFlags::from_env().vp_guest) return false;
    return apu.start_vp_thread(dev::apu_vp_thread_start_hook,
                               [](void* u) { static_cast<sched::Scheduler*>(u)->wake_idle(); }, &s);
}

std::atomic<uint32_t> g_last_ordinal{0};   // last kernel call that returned (stall reports)

void on_kernel_call(uint32_t ordinal, const ngb_rt_kregs* in, const ngb_rt_kregs* out) {
    if (!g) return;
    g_last_ordinal.store(ordinal, std::memory_order_relaxed);
    BootReport& r = *g->rep;
    ++r.kernel_calls;
    if (ordinal == 170 && in && g->kernel) {
        // MmDeleteKernelStack(StackBase, StackLimit): XAPI's DeleteFiber frees a fiber's stack this way; release the
        // host stacks of guest fibers that lived on it (rt_fibers.hpp). The arguments are still on the guest stack.
        kshim::Kernel& kk = *g->kernel;
        if (kk.mem.valid(in->esp + 4, 8)) rt::fibers_stack_freed(kk.mem.rd32(in->esp + 8), kk.mem.rd32(in->esp + 4));
    }
    static const bool trace = std::getenv("NGB_BOOT_TRACE") != nullptr;  // every call, local log only
    if (trace) {
        char b[192];
        const bool args = in && g->kernel && g->kernel->mem.valid(in->esp, 12);
        std::snprintf(b, sizeof b, "[trace] %s -> %08x ret %08x t%u @%lldms args %08x %08x", kshim::export_name(ordinal),
                      out ? out->eax : 0u, args ? g->kernel->mem.rd32(in->esp) : 0u,
                      g->sched ? g->sched->current_thread() : 0u,
                      static_cast<long long>(g->sched ? g->sched->now_ns() / 1000000 : 0),
                      args ? g->kernel->mem.rd32(in->esp + 4) : 0u, args ? g->kernel->mem.rd32(in->esp + 8) : 0u);
        g->log(b);
    }
    if (ngb_rt_kernel_hits(ordinal) == 1) {
        r.exports_reached.push_back(kshim::export_name(ordinal));
        ++r.distinct_exports;
        g->log(std::string("[boot] first call: xboxkrnl!") + kshim::export_name(ordinal));
    }
}

// Busy-wait back edges per loop address (diagnostics: which loop a stuck thread spins in). Small fixed table.
struct SpinSite {
    uint32_t va = 0;
    uint64_t n = 0;
    uint32_t regs[8] = {};  // eax ecx edx esp ebx esi edi ebp at the latest back edge (lifter register order)
};
SpinSite g_spins[32];

// Busy-wait back edge in lifted code (every 64 iterations, ngb_gen_prelude.h): give other guest threads and
// simulated time a chance.
constexpr int64_t kSpinMaxNs = 100000;
void on_spin(uint32_t loop_va) {
    for (SpinSite& e : g_spins) {
        if (e.va == loop_va || e.va == 0) {
            e.va = loop_va;
            if ((++e.n & 1023) == 1) {  // sample the registers now and then (a ~330-byte copy)
                uint32_t r[128];
                if (ngb_rt_regs_size() <= sizeof r) {
                    ngb_rt_regs_save(r);
                    std::memcpy(e.regs, r, sizeof e.regs);
                }
            }
            break;
        }
    }
    if (!g) return;
    // Block until an interrupt, timer or DPC is delivered (or 100 us; up to the next deadline when nothing else is
    // ready): one scheduler round trip per event instead of one per 100 us (FRAME_BUDGET.md, G1).
    // NGB_SPIN_TIMED=1 (local A/B only): the earlier fixed 100 us delay.
    static const bool timed = std::getenv("NGB_SPIN_TIMED") != nullptr;
    if (g->sched && !timed) g->sched->spin_wait(kSpinMaxNs);
    else if (g->kernel) g->kernel->sched.delay(-1000, false);  // 100 us, relative
}

// Function-entry checkpoint (ngb_rt_set_entry_hook): every kEntryEvery lifted function entries, charge their guest
// time (kEntryNs each, the scheduler's ns_per_checkpoint default; an estimate, unverified against the console's
// 733 MHz CPU) and let the scheduler run timers, interrupts and preemption.
constexpr uint32_t kEntryEvery = 64;
constexpr int64_t kEntryNs = 100;
void (*g_entry_probe)() = nullptr;  // BootOptions::entry_probe (harness load model)

// RC12 diagnostic, NGB_ENTRY_GAPS=1 (off by default; harness and console logs): host time between two entry
// checkpoints of the same guest thread with no kernel call and no thread switch in between, i.e. lifted code only
// (64 function entries). Guest time is charged per entry, so a long "pure" gap is host CPU the guest clock never saw:
// a call-free loop (or a run of MMIO), during which no vblank, timer or preemption is delivered.
struct EntryGaps {
    bool on = false;
    int64_t last_ns = 0;
    uint64_t kcalls = 0, switches = 0;
    uint32_t va_prev = 0;
    uint64_t pure = 0, hist[16] = {};          // pure gaps; log2 buckets of microseconds (0: < 2 us ... 15: >= 32 ms)
    int64_t pure_ns = 0, over_1ms_ns = 0;      // host time in pure gaps; in the ones of 1 ms or more
    struct Top { int64_t ns = 0; uint32_t from = 0, to = 0; int64_t guest_ms = 0; };
    Top top[12];
};
EntryGaps g_gaps;

void gap_note(uint32_t va, int64_t now) {
    if (g_gaps.last_ns && g->rep->kernel_calls == g_gaps.kcalls && g->sched->stats().switches == g_gaps.switches) {
        const int64_t ns = now - g_gaps.last_ns;
        ++g_gaps.pure;
        g_gaps.pure_ns += ns;
        if (ns >= 1'000'000) g_gaps.over_1ms_ns += ns;
        int b = 0;
        for (int64_t us = ns / 2000; us > 0 && b < 15; us >>= 1) ++b;
        ++g_gaps.hist[b];
        EntryGaps::Top* lo = &g_gaps.top[0];
        for (auto& t : g_gaps.top)
            if (t.ns < lo->ns) lo = &t;
        if (ns > lo->ns) *lo = {ns, g_gaps.va_prev, va, g->sched->now_ns() / 1000000};
    }
}

void on_entry(uint32_t va) {
    if (g_entry_probe) g_entry_probe();
    if (g_gaps.on && g && g->sched && g->rep) gap_note(va, apu_steady_ns());
    if (g && g->sched) g->sched->consume(kEntryEvery * kEntryNs);
    if (g_gaps.on && g && g->sched && g->rep) {  // after consume: a switch or a service pass inside it is not guest code
        g_gaps.last_ns = apu_steady_ns();
        g_gaps.kcalls = g->rep->kernel_calls;
        g_gaps.switches = g->sched->stats().switches;
        g_gaps.va_prev = va;
    }
}

std::string entry_gaps_line() {
    char b[1200];
    int n = std::snprintf(b, sizeof b, "ENTRY_GAPS pure=%llu pure_ms=%.1f over_1ms_ms=%.1f hist_us=",
                          (unsigned long long)g_gaps.pure, g_gaps.pure_ns / 1e6, g_gaps.over_1ms_ns / 1e6);
    for (int i = 0; i < 16 && n > 0 && n < static_cast<int>(sizeof b); ++i)
        n += std::snprintf(b + n, sizeof b - static_cast<size_t>(n), "%s%llu", i ? "," : "", (unsigned long long)g_gaps.hist[i]);
    EntryGaps::Top t[12];
    std::copy(std::begin(g_gaps.top), std::end(g_gaps.top), t);
    std::sort(std::begin(t), std::end(t), [](const EntryGaps::Top& a, const EntryGaps::Top& c) { return a.ns > c.ns; });
    for (const auto& x : t)
        if (x.ns > 0 && n > 0 && n < static_cast<int>(sizeof b))
            n += std::snprintf(b + n, sizeof b - static_cast<size_t>(n), " %08x>%08x:%.2fms@%llds", x.from, x.to, x.ns / 1e6,
                               (long long)(x.guest_ms / 1000));
    return b;
}

std::string end_name(sched::RunResult r) {
    switch (r) {
        case sched::RunResult::AllExited: return "all-exited";
        case sched::RunResult::Deadlock: return "deadlock";
        case sched::RunResult::TimeLimit: return "time-limit";
        case sched::RunResult::Stopped: return "stopped";
        case sched::RunResult::Error: return "error";
    }
    return "?";
}


// sched::Config::device_wait_kind for the async NV2A pusher (RC13 C2, counters only).
int device_wait_kind(const dev::Nv2a& n) {
    return device_wait_kind_of(n.in_flip_wait(), prof::g_render.load(std::memory_order_relaxed),
                               prof::g_record.load(std::memory_order_relaxed), n.pusher_phase());
}
}  // namespace

// Any thread (racy reads, diagnostics): empty unless NGB_ENTRY_GAPS=1.
std::string entry_gaps_summary() { return g_gaps.on ? entry_gaps_line() : std::string(); }

bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    bool ok = false;
    if (std::fseek(f, 0, SEEK_END) == 0) {
        const long n = std::ftell(f);
        if (n >= 0 && std::fseek(f, 0, SEEK_SET) == 0) {
            out.resize(size_t(n));
            ok = n == 0 || std::fread(out.data(), 1, size_t(n), f) == size_t(n);
        }
    }
    std::fclose(f);
    if (!ok) out.clear();
    return ok;
}

int64_t game_time_limit_ns(const char* env_ms) {
    if (!env_ms || !*env_ms) return -1;
    char* end = nullptr;
    const long long ms = std::strtoll(env_ms, &end, 10);
    if (end == env_ms || *end || ms <= 0 || ms > 1000000000ll) return -1;
    return ms * 1'000'000ll;
}

static std::string nv2a_summary(const dev::Nv2a& n, const dev::MethodRecorder& m);

// USB counts (shareable): controller activity, enumeration and gamepad reports.
static std::string usb_summary() {
    const dev::OhciController::Stats& a = g->usb0.stats();
    uint64_t reports = 0, configured = 0;
    for (const auto& p : g->pads)
        if (p) reports += p->reports(), configured += p->configured() ? 1 : 0;
    char b[256];
    std::snprintf(b, sizeof b,
                  "usb: frames=%llu tds=%llu setups=%llu stalls=%llu naks=%llu writebacks=%llu pads_configured=%llu "
                  "pad_reports=%llu hcfs=%u",
                  (unsigned long long)a.frames, (unsigned long long)a.tds, (unsigned long long)a.setups,
                  (unsigned long long)a.stalls, (unsigned long long)a.naks, (unsigned long long)a.writebacks,
                  (unsigned long long)configured, (unsigned long long)reports,
                  (g->usb0.reg(dev::OhciController::HcControl) >> 6) & 3);
    return b;
}

#if defined(NGB_PERF) && NGB_PERF > 0
// NGB_PERF_FLAT=1 (measurement only): build the generated flat indirect-call table (recomp_dispatch_init in the
// lift's recomp_dispatch.c, ADR 0009 B6) before the run. Looked up at run time: the synthetic fixture has none.
static int perf_flat_dispatch() {
    using Init = int (*)(void);
    auto init = reinterpret_cast<Init>(dlsym(RTLD_DEFAULT, "recomp_dispatch_init"));
    return init ? init() : -1;
}
// Gate G1 counters (ngb_perf.h): totals for the run, counts and host ns only.
static std::string perf_summary(const sched::Stats& ss, uint64_t wall_ns, int flat) {
    ngb_rt_stats st;
    ngb_rt_get_stats(&st);
    char b[768];
    std::snprintf(b, sizeof b,
                  "perf: level=%d flat_dispatch=%d wall_ns=%llu lifted_ns=%llu runtime_ns=%llu lifted_calls=%llu "
                  "icalls=%llu kernel_calls=%llu enters=%llu spin_edges=%llu spin_pauses=%llu fiber_switches=%llu "
                  "isrs=%llu dpcs=%llu timers=%llu mem_lifted=%llu shim_mem=%llu entry_checkpoints=%llu spin_waits=%llu "
                  "spin_wakes=%llu idle_ns=%lld",
                  NGB_PERF, flat, (unsigned long long)wall_ns, (unsigned long long)ngb_perf.ns[NGB_PERF_LIFTED],
                  (unsigned long long)ngb_perf.ns[NGB_PERF_RUNTIME], (unsigned long long)ngb_perf.lifted_calls,
                  (unsigned long long)g_icall_count, (unsigned long long)st.kernel_calls,
                  (unsigned long long)ngb_perf.enters, (unsigned long long)ngb_perf.spin_edges,
                  (unsigned long long)st.spin_pauses, (unsigned long long)ss.switches, (unsigned long long)ss.isrs,
                  (unsigned long long)ss.dpcs, (unsigned long long)ss.timers_fired,
                  (unsigned long long)ngb_perf.mem_lifted,
#if NGB_PERF >= 2
                  (unsigned long long)ngb_perf_shim_mem,
#else
                  0ull,
#endif
                  (unsigned long long)st.entry_checkpoints, (unsigned long long)ss.spin_waits,
                  (unsigned long long)ss.spin_wakes, (long long)ss.idle_ns);
    return b;
}
#endif

// NGB_MMIO_SITES_OUT=<file> (local lifter feedback, ADR 0018 / ADR 0021 PERF-11): every distinct faulting host pc,
// as an offset from the executable's load address, with its fault count, the last guest address and 1 for a store.
// `ngb build` (NGB_MMIO_SITES + NGB_MMIO_SITES_BINARY, tools/ngbtool/mmiosites.py) maps the offsets to lifted
// functions with the binary's symbol table. The file names game code locations: it belongs next to the local build
// (e.g. ~/ngb-local), never in the repository; the stage refuses a path inside it.
static void write_fault_sites(const mem::FaultLog& log) {
    const char* path = std::getenv("NGB_MMIO_SITES_OUT");
    if (!path || !*path) return;
    static mem::FaultSite s[mem::FaultLog::kSites];
    const unsigned n = log.sites(s, mem::FaultLog::kSites);
    uintptr_t base = 0;
#if defined(__APPLE__) || defined(__linux__)
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&write_fault_sites), &info) && info.dli_fbase)
        base = reinterpret_cast<uintptr_t>(info.dli_fbase);
#endif
    std::FILE* f = std::fopen(path, "w");
    if (!f) return;
    std::fprintf(f, "# ngb mmio fault sites v1: offset count guest_addr write (dropped %llu)\n",
                 (unsigned long long)log.sites_dropped());
    for (unsigned i = 0; i < n; ++i)
        std::fprintf(f, "%llx %llu %08x %u\n", (unsigned long long)(s[i].pc - base), (unsigned long long)s[i].count,
                     s[i].guest_addr, unsigned(s[i].write));
    std::fclose(f);
}

// Counter snapshot for BootOptions::perf_window_ns, one line of key=value pairs: guest time, host wall and CPU time
// (the calling thread is the one host thread that runs every guest fiber; the process figure adds the renderer and
// other host threads), the NV2A, MMIO per device, kernel calls per export (our names), scheduler and runtime counts
// and, in NGB_PERF builds, the lifted-code counters. Counts and host ns only, no guest addresses.
// Host proxy for the A57's caches (ADR 0042, local harness builds only): with -DNGB_CACHEGRIND_WINDOW=1 the gameplay
// window (--perf-window-ms) is the only part Valgrind's cachegrind instruments (`valgrind --tool=cachegrind
// --instr-at-start=no --cache-sim=yes --I1=49152,3,64 --LL=2097152,16,64 ...`): instructions and I-cache misses of the
// window alone, after the boot ran uninstrumented.
#if defined(NGB_CACHEGRIND_WINDOW) && NGB_CACHEGRIND_WINDOW
#include <valgrind/cachegrind.h>
#define NGB_CG_WINDOW(on) do { if (on) { CACHEGRIND_START_INSTRUMENTATION; } else { CACHEGRIND_STOP_INSTRUMENTATION; } } while (0)
#else
#define NGB_CG_WINDOW(on) ((void)0)
#endif

static std::string window_snapshot() {
    std::string s;
    char b[256];
    auto put = [&](const char* k, unsigned long long v) {
        std::snprintf(b, sizeof b, "%s%s=%llu", s.empty() ? "" : " ", k, v);
        s += b;
    };
    put("guest_ns", static_cast<unsigned long long>(g->sched->now_ns()));
    put("wall_ns", static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                       std::chrono::steady_clock::now().time_since_epoch()).count()));
#if defined(CLOCK_THREAD_CPUTIME_ID) && defined(CLOCK_PROCESS_CPUTIME_ID)  // POSIX hosts; not in the Switch's newlib
    auto cpu_ns = [](clockid_t c) {
        timespec ts{};
        clock_gettime(c, &ts);
        return static_cast<unsigned long long>(ts.tv_sec) * 1000000000ull + static_cast<unsigned long long>(ts.tv_nsec);
    };
    put("guest_thread_cpu_ns", cpu_ns(CLOCK_THREAD_CPUTIME_ID));
    put("process_cpu_ns", cpu_ns(CLOCK_PROCESS_CPUTIME_ID));
#endif
#if defined(__APPLE__)
    // Retired instructions and core cycles of the process (macOS): a load-independent A/B measure on a shared host.
    rusage_info_v4 ru{};
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4, reinterpret_cast<rusage_info_t*>(&ru)) == 0) {
        put("process_instructions", ru.ri_instructions);
        put("process_cycles", ru.ri_cycles);
    }
#endif
    const dev::Nv2aStats n = g->devices.nv2a.stats();
    put("flips", n.flips);
    put("vblanks", n.vblanks);
    put("pb_words", n.words);
    put("pb_methods", n.methods);
    put("pb_kicks", n.kicks);
    put("mmio_faults", g->fault_log.total());
    put("mmio_direct", ngb_rt_mmio_direct);
    for (unsigned i = 0; i < g->bus.devices(); ++i) {
        const mem::MmioStats ms = g->bus.stats(i);
        std::snprintf(b, sizeof b, " mmio_r_%s=%llu mmio_w_%s=%llu", g->bus.name(i), (unsigned long long)ms.reads,
                      g->bus.name(i), (unsigned long long)ms.writes);
        s += b;
    }
    ngb_rt_stats st;
    ngb_rt_get_stats(&st);
    put("kernel_calls", st.kernel_calls);
    put("icalls", g_icall_count);
    put("entry_checkpoints", st.entry_checkpoints);
    put("spin_pauses", st.spin_pauses);
    put("port_io", st.port_in + st.port_out);
    const sched::Stats& ss = g->sched->stats();
    put("sched_switches", ss.switches);
    put("isrs", ss.isrs);
    put("dpcs", ss.dpcs);
    put("timers", ss.timers_fired);
    put("spin_waits", ss.spin_waits);
    put("guest_fiber_switches", rt::fiber_stats().switches);
#if defined(NGB_PERF) && NGB_PERF > 0
    ngb_perf_mode(ngb_perf.mode);  // charge the time up to now
    put("lifted_ns", ngb_perf.ns[NGB_PERF_LIFTED]);
    put("runtime_ns", ngb_perf.ns[NGB_PERF_RUNTIME]);
    put("lifted_calls", ngb_perf.lifted_calls);
    put("enters", ngb_perf.enters);
    put("spin_edges", ngb_perf.spin_edges);
    put("mem_lifted", ngb_perf.mem_lifted);
    put("dv_hits", ngb_perf.dv_hits);
    put("dv_tail_hits", ngb_perf.dv_tail_hits);
    put("itail_generic", ngb_perf.itail_generic);
#if NGB_PERF >= 2
    put("shim_mem", ngb_perf_shim_mem);
#endif
#endif
    for (uint32_t o = kshim::kFirstOrdinal; o <= kshim::kLastOrdinal; ++o)
        if (const uint64_t h = ngb_rt_kernel_hits(o)) {
            std::snprintf(b, sizeof b, " k_%s=%llu", kshim::export_name(o), (unsigned long long)h);
            s += b;
        }
    if (g->window_probe) s += " " + g->window_probe();
    return s;
}

int run(const BootOptions& opt, BootReport& rep) {
    rep = BootReport{};
    auto rt = new Runtime();  // deliberately leaked: stopped fibers may still reference it
    g = rt;
    rt->rep = &rep;
    rt->log = opt.log ? opt.log : [](const std::string& m) { std::fprintf(stderr, "%s\n", m.c_str()); };
    rt->window_ns = opt.perf_window_ns;
    rt->window_timeline = opt.perf_window_ns >= 0;
    rt->window_probe = opt.window_probe;
    rt->vblank_probe = opt.vblank_probe;
    if (opt.game_speed.mode != rt::GameSpeedMode::Off) {
        // ADR 0040: the title's variables by their annotation-set names (data.json); the controller stays off without them.
        rt::GameSpeedConfig gc = opt.game_speed;
        if (!gc.addresses_known()) {
            ngb_rt_data_va("game_ticks_next_frame", &gc.ticks_addr);
            ngb_rt_data_va("game_ticks_this_frame", &gc.ran_addr);
            ngb_rt_data_va("game_present_request", &gc.present_addr);
        }
        // Step-down backoff: on by default (rc7); NGB_GAME_SPEED_BACKOFF=0 is the A/B back to the rc6 controller.
        if (const char* e = std::getenv("NGB_GAME_SPEED_BACKOFF")) gc.down_backoff = e[0] != '0';
        // rc10 A/B: NGB_GAME_SPEED_MAX_TICKS=1..4 caps the catch-up (default 4); NGB_GAME_SPEED_STEADY=1 holds a steady
        // tick count (GameSpeedConfig::steady).
        if (const char* e = std::getenv("NGB_GAME_SPEED_MAX_TICKS")) {
            const long n = std::strtol(e, nullptr, 10);
            if (n >= 1 && n <= 4) gc.max_ticks = static_cast<uint32_t>(n);
        }
        if (const char* e = std::getenv("NGB_GAME_SPEED_STEADY")) gc.steady = e[0] == '1';
        // rc10.1 A/B: NGB_GAME_SPEED_LIGHT=0 turns off the quick return to 60 in light scenes (GameSpeedConfig::light_down).
        if (const char* e = std::getenv("NGB_GAME_SPEED_LIGHT")) gc.light_down = e[0] != '0';
        g_gs_backoff_on.store(gc.down_backoff, std::memory_order_relaxed);
        if (gc.addresses_known()) {
            rt->game_speed.reset(new rt::GameSpeed(gc));
            rt->log(gc.down_backoff ? "[boot] game speed (ADR 0040): controller on, step-down backoff on"
                                    : "[boot] game speed (ADR 0040): controller on, step-down backoff off (NGB_GAME_SPEED_BACKOFF=0)");
        } else {
            rt->log("[boot] game speed (ADR 0040): off, the annotation set does not name the title's tick variables");
        }
    }
    rt->throttle_flip_ns = opt.throttle_flip_ns;
    ngb_rt_log_sink = [](const char* l) { g->log(l); };
    auto progress = [&opt](const char* stage, const std::string& d) {
        if (opt.progress) opt.progress(stage, d.c_str());
    };

    // Stage wall times (host ms) for docs/perf/BOOT_TIME.md: one "[boot] stage_ms" line when the entry thread is about to start.
    auto stage_last = std::chrono::steady_clock::now();
    std::string stage_ms;
    auto stage_mark = [&](const char* name) {
        const auto now = std::chrono::steady_clock::now();
        char b[64];
        std::snprintf(b, sizeof b, "%s%s=%.2f", stage_ms.empty() ? "" : " ", name,
                      std::chrono::duration<double, std::milli>(now - stage_last).count());
        stage_ms += b;
        stage_last = now;
    };
    // 1. Guest space, kernel, scheduler.
    rep.stage = "reserve";
    rt->cfg.window = opt.window;
#if defined(NGB_CONSOLE_MEM) && NGB_CONSOLE_MEM
    // A console-layout build (ngb_gen_prelude.h): the lifted code was compiled for kshim's window only, with
    // 0x08000000 as its in-window bound, so the reserved space and the fault handler are never used here.
    const bool reserve_space = false;
    if (opt.window < 0x08000000u) {
        rt->log("[boot] console memory layout needs a guest window of at least 128 MiB");
        rep.end = "error";
        return 2;
    }
#else
    const bool reserve_space = opt.guest_space;
#endif
    if (opt.xbox_language >= 1 && opt.xbox_language <= 9) rt->cfg.language = opt.xbox_language;
    rt->cfg.video_flags = opt.xbox_video_flags;
    if (rt->cfg.ram > rt->cfg.window) rt->cfg.ram = rt->cfg.window;
    rt->cfg.roots.root = opt.root;
    rt->cfg.roots.game_dir = platform::game_dir_override(opt.root);  // romfs:/game in an installed title, else ""
    const std::string game_dir = platform::game_dir(opt.root);
    if (reserve_space && mem::GuestSpace::supported() && rt->space.reserve(rt->cfg.window, rt->cfg.ram)) {
        rt->cfg.host_window = rt->space.base();
        rep.guest_space = true;
    } else {
        const std::string why = !reserve_space ? std::string("console memory layout")
                                : !mem::GuestSpace::supported() ? std::string("not supported on this platform")
                                : (!rt->space.error() || !*rt->space.error()) ? std::string("reserve failed, no reason given")
                                                                              : std::string(rt->space.error());
#if defined(NGB_CONSOLE_MEM) && NGB_CONSOLE_MEM
        rt->log("[boot] no reserved 4 GiB guest space (" + why + "); lifted accesses are bounds-checked (ADR 0036)");
#else
        rt->log("[boot] no reserved 4 GiB guest space (" + why + "); out-of-window accesses are not caught");
#endif
    }
    stage_mark("reserve");
    rt->vfs.read_only_prefixes.push_back(game_dir);
    progress("files", "opening the game files");
    if (kshim::ngba::detect_layout(opt.root, rt->cfg.roots.game_dir) == kshim::ngba::Layout::Archive) {
        rt->archive.reset(new kshim::ArchiveVfs(rt->vfs, game_dir));
        const std::string why = rt->archive->open_archive(opt.root);
        if (!why.empty()) {
            rt->log("[boot] game archive: " + why);
            rep.stage = "archive";
            rep.end = "error";
            return 6;
        }
        rt->log("[boot] game layout: archive, " + std::to_string(rt->archive->entry_count()) + " files");
        progress(nullptr, "game archive open, " + std::to_string(rt->archive->entry_count()) + " files");
    }
#if defined(NGB_HAVE_ZSTD)
    rt->log(std::string("[boot] game files: ") + ngb_zpack_reader_marker + " (zpack containers in game/ decoded on read)");
#endif
    // Writable drives (path_map.hpp layout): E:\ = saves/ (UDATA, TDATA), X/Y/Z/C = cache/<letter>. Existing is fine.
    for (const char* d : {"/saves", "/saves/UDATA", "/saves/TDATA", "/cache", "/cache/X", "/cache/Y", "/cache/Z", "/cache/C"})
        rt->vfs.mkdir(opt.root + d);
    // \Device\Harddisk0\Partition0: a zeroed 512 KiB image (config area size per xboxdevwiki "Hard Drive", 1 source,
    // unverified) created once; XAPI reads it at start-up.
    {
        kshim::VfsStat st;
        const std::string p0 = opt.root + "/cache/partition0.img";
        kshim::IVfs::Fd fd = 0;
        if (rt->vfs.stat(p0, st) != kshim::VfsError::Ok && rt->vfs.open(p0, true, true, true, fd) == kshim::VfsError::Ok) {
            rt->vfs.truncate(fd, 512u * 1024u);
            rt->vfs.close(fd);
        }
    }
    progress("kernel", "kernel services and scheduler");
    sched::Config sc = glue::SchedAdapter::configure(sched::Config());
    sc.default_stack = 4u << 20;  // host stack per guest thread: lifted frames are large
    sc.time_limit_ns = opt.time_limit_ns;
    // ADR 0033: where the NV2A push-buffer parse runs. async = the model's pusher thread + the scheduler's device hooks.
    dev::PusherOptions pusher = opt.pusher;
    if (!opt.pusher_set) {
        const char* env = std::getenv("NGB_PUSHER");
        pusher.mode = dev::parse_pusher_mode(env);
        if (env && *env && std::strcmp(env, "sync") != 0 && std::strcmp(env, "async") != 0)
            rt->log(std::string("[boot] NGB_PUSHER=") + env + " is not \"sync\" or \"async\"; using sync");
    }
    // NGB_PUSHER_PARK=1 (off by default): adaptive spin-then-park for the device lock and the idle pusher (async only).
    if (const char* pk = std::getenv("NGB_PUSHER_PARK"); pk && pk[0] == '1' && pk[1] == '\0') pusher.park = true;
    // NGB_PUSHER_CPU_TIME=1 (off by default, counters only): thread CPU vs wall time of the pusher's chunks (C2 decode split).
    if (const char* ct = std::getenv("NGB_PUSHER_CPU_TIME"); ct && ct[0] == '1' && ct[1] == '\0') rt->devices.nv2a.set_cpu_time(true);
    // NGB_PUSHER_FAST (RC13 C1): "1" pulls runs of plain methods in one go, "0" keeps the per-word path; both modes.
    // On by default (identity routes + CPU A/B passed, docs/perf/CPU_METRICS.md); NGB_PUSHER_FAST=0 turns it off.
    {
        const char* pf = std::getenv("NGB_PUSHER_FAST");
        rt->devices.nv2a.set_fast_pull(dev::parse_pusher_fast(pf));
        char fbuf[96];
        rt->log(std::string("[boot] ") + dev::pusher_fast_diag(pf, fbuf, sizeof fbuf));
    }
    if (pusher.mode == dev::PusherMode::Async) {
        // Hooks only in async mode: with them null the scheduler is the deterministic one, bit for bit.
        sc.device_user = &rt->devices.nv2a;
        sc.device_busy = [](void* u) { return !static_cast<dev::Nv2a*>(u)->quiescent(); };
        sc.device_wait = [](void* u, int64_t ns) { static_cast<dev::Nv2a*>(u)->wait_quiescent(ns); };
        sc.device_progress = [](void* u) { return static_cast<dev::Nv2a*>(u)->progress(); };
        sc.device_wait_kind = [](void* u) { return device_wait_kind(*static_cast<dev::Nv2a*>(u)); };
        // rc11c (off by default): NGB_SCHED_DEVICE_HOLD_MS=N caps how long guest time may stand still behind a busy
        // pusher (sched::Config::device_hold_ns; ADR 0033 amendment).
        if (opt.deterministic_device) {
            sc.device_wait_budget_ns = -1;   // progress only: a loaded host must not move guest time
            if (std::getenv("NGB_SCHED_DEVICE_HOLD_MS"))
                rt->log("[boot] NGB_SCHED_DEVICE_HOLD_MS ignored: deterministic capture (the hold is wall-clock based)");
        } else {
            // RC12 default (supervisor 2026-12-23): guest time stands still behind a busy pusher for at most
            // kDeviceHoldDefaultMs of wall time. NGB_SCHED_DEVICE_HOLD_MS=-1 (or off) is the old behaviour (no cap).
            std::string why;
            sc.device_hold_ns = device_hold_ns_from_env(std::getenv("NGB_SCHED_DEVICE_HOLD_MS"), &why);
            if (!why.empty()) rt->log("[boot] " + why);
        }
    }
    rt->sched.reset(new sched::Scheduler(sc));
    rt->adapter.reset(new glue::SchedAdapter(*rt->sched, rt->calls));
    stage_mark("vfs_dirs");
    kshim::IVfs& game_vfs = rt->archive ? static_cast<kshim::IVfs&>(*rt->archive) : static_cast<kshim::IVfs&>(rt->vfs);
    kshim::IVfs* kernel_vfs = &game_vfs;
    if (opt.vfs_wrap) {
        // Harness only. The guest thread is the one that runs the scheduler (this one).
        const std::thread::id guest_tid = std::this_thread::get_id();
        VfsHooks h;
        h.on_guest_thread = [guest_tid] { return std::this_thread::get_id() == guest_tid; };
        glue::SchedAdapter* ad = rt->adapter.get();
        h.guest_ns = [ad] { return int64_t(ad->interrupt_time()) * 100; };
        h.charge_guest = [ad](uint64_t ns) {
            for (; ns; ) {  // stall_us takes 32 bits of microseconds
                const uint64_t us = std::min<uint64_t>((ns + 999) / 1000, 0x7fffffffu);
                ad->stall_us(uint32_t(us));
                ns -= std::min<uint64_t>(ns, us * 1000);
            }
        };
        rt->vfs_deco = opt.vfs_wrap(game_vfs, h);
        if (rt->vfs_deco) kernel_vfs = rt->vfs_deco.get();
    }
    rt->kernel.reset(new kshim::Kernel(rt->cfg, *kernel_vfs, *rt->adapter));
    kshim::Kernel& k = *rt->kernel;
    // Crash lines name a fault inside the guest window as "guest va ..." (crash_context.hpp).
    platform::crash_context().guest_size.store(rep.guest_space ? (uint64_t(1) << 32) : uint64_t(rt->cfg.window));
    platform::crash_context().guest_base.store(reinterpret_cast<uint64_t>(k.mem.host_base()));
    // Memory budget (ADR 0030 item n): committed guest-window granules feed the process ledger.
    mem::ledger().set(mem::Sub::GuestWindow, k.mem.committed_bytes());
    k.mem.set_commit_hook([](void*, uint32_t, uint32_t len) { mem::ledger().add(mem::Sub::GuestWindow, len); }, nullptr);
    if (std::getenv("NGB_BOOT_DEBUG")) k.diag.min_sev = kshim::Sev::Debug;  // local triage: shim debug lines
    k.diag.sink = [](kshim::Sev s, const std::string& m) { g->log(std::string("[kshim ") + kshim::to_string(s) + "] " + m); };
    k.diag.on_fatal = [](const std::string& m) {
        if (!g || g->stopping) return;
        g->stopping = true;
        // The shim's fail-loud message names the export as "xboxkrnl!<name> (ordinal ...": keep our name only.
        const size_t a = m.find("xboxkrnl!"), e = a == std::string::npos ? a : m.find(" (", a);
        g->rep->first_unimplemented = e == std::string::npos ? "unknown" : m.substr(a + 9, e - a - 9);
        g->rep->end = m.find("not implemented") != std::string::npos ? "unimplemented" : "fatal";
        // Park this guest thread and end the run here: the log stops at the first unimplemented service.
        g->sched->request_stop();
        g->sched->yield();
    };
    // HalReturnToFirmware: a quick reboot (routine 2) with a LaunchDataPage is XLaunchNewImage; record the target
    // (LAUNCH_DATA_PAGE: type @0, title id @4, path @8, data @0x400) for a relaunch and end the run.
    k.on_return_to_firmware = [](uint32_t routine) {
        if (!g || g->stopping) return;
        g->stopping = true;
        kshim::Kernel& kk = *g->kernel;
        const uint32_t page = kk.mem.rd32(kk.data_address(164));
        g->rep->end = "return-to-firmware";
        if (routine == 2 && page) {
            g->relaunch_path = kk.mem.read_cstr(page + 8, 520);
            g->relaunch_title = kk.mem.rd32(page + 4);
            g->relaunch_type = kk.mem.rd32(page);
            g->relaunch_data.resize(3072);
            kk.mem.read(page + 0x400, g->relaunch_data.data(), 3072);
            g->rep->end = "relaunch";
            g->rep->relaunch_path = g->relaunch_path;
            g->log("[boot] relaunch requested: " + g->relaunch_path);
        }
        g->sched->request_stop();
        g->sched->yield();
    };
    if (std::getenv("NGB_BOOT_SIGNALS")) rt->adapter->set_signal_trace(true);  // local diagnostics (wait_dump)
    if (!rt->adapter->attach(k)) {
        rt->log("[boot] scheduler glue failed to attach");
        return 1;
    }
    ngb_rt_attach_kernel(&k);
    ngb_rt_kernel_hook = on_kernel_call;
    // Kernel -> guest callbacks (driver dispatch, StartIo, completion routines) run on the calling guest thread,
    // below the frame of the kernel call that made them (its esp is kept in the thread's ngb_guest_ctx).
    ngb_rt_esp_slot = []() -> uint32_t* { return ngb_guest_cur ? &ngb_guest_cur->esp : nullptr; };
    k.guest_call = [](uint32_t routine, const uint32_t* args, uint32_t n) -> uint32_t {
        ngb_guest_ctx* c = ngb_guest_cur;
        if (!c || !c->esp) {
            g->log("[boot] guest callback outside a guest thread; skipped");
            return 0xC0000001u;  // STATUS_UNSUCCESSFUL
        }
        const uint32_t esp = (c->esp - 0x80u) & ~15u;
        const uint32_t saved = c->esp;
        c->esp = esp;  // nested kernel calls record deeper frames; this one is restored below
        const uint32_t eax = ngb_rt_enter(routine, esp, c->fs_base, args, n);
        c->esp = saved;
        return eax;
    };
    ngb_rt_spin_hook = on_spin;
    g_entry_probe = opt.entry_probe;
    if (opt.entry_checkpoints) ngb_rt_set_entry_hook(on_entry, kEntryEvery);
    g_gaps = EntryGaps();   // every boot starts off (a harness may boot twice in one process)
    if (const char* eg = std::getenv("NGB_ENTRY_GAPS"); eg && eg[0] == '1' && eg[1] == '\0') {
        g_gaps.on = true;
        rt->log("[boot] NGB_ENTRY_GAPS=1: timing lifted-code stretches between entry checkpoints (diagnostic)");
    }

    stage_mark("kernel_sched");
    // 2. Devices and the MMIO fault path.
    if (!rt->devices.attach(rt->bus)) rt->log("[boot] device bus attach failed");
    rt->devices.register_with(k.mm);
    if (!rt->bus.add("USB0", 0xFED00000u, 0x1000, rt->usb0.ops()) || !rt->bus.add("USB1", 0xFED08000u, 0x1000, rt->usb1.ops()))
        rt->log("[boot] USB stub windows not added");
    k.mm.register_device(0xFED00000u, 0x1000, "USB0");
    k.mm.register_device(0xFED08000u, 0x1000, "USB1");
    // Classified MMIO sites (ngb_rt.h, PERF-11) reach the same bus without a fault. A miss (no device, or refused)
    // returns 0 and the site falls back to the plain access, which takes the fault path as before.
    ngb_rt_mmio_unmap_all();
    for (unsigned i = 0; i < rt->bus.devices(); ++i) ngb_rt_mmio_map(rt->bus.base(i), rt->bus.size(i));
    ngb_rt_set_mmio(
        [](void* u, uint32_t a, unsigned n, uint64_t* v) -> int {
            auto* bus = static_cast<mem::MmioBus*>(u);
            return bus->find(a, n) >= 0 && bus->read(a, n, *v);
        },
        [](void* u, uint32_t a, unsigned n, uint64_t v) -> int {
            auto* bus = static_cast<mem::MmioBus*>(u);
            return bus->find(a, n) >= 0 && bus->write(a, n, v);
        },
        &rt->bus);
    rt->devices.set_irq_sink(&rt->adapter->irq_sink());  // device lines -> guest ISRs (KeConnectInterrupt)
    // Device DMA (NV2A, APU): guest physical memory as MmGetPhysicalAddress hands it out (GuestMemory::phys_ptr:
    // physical == VA above the NULL guard, including top-down pages above 64 MiB; the first 64 KiB through the
    // 0x80000000 alias). The pusher then consumes the pushbuffer (RENDERER.md section 18.3).
    const dev::RamView ram{&k.mem, [](void* u, uint32_t phys, uint32_t len) -> uint8_t* {
        return static_cast<kshim::GuestMemory*>(u)->phys_ptr(phys, len);
    }};
    rt->devices.nv2a.set_ram(ram, k.mem.ram());
    rt->devices.apu.set_ram(ram);  // the APU front end's notifier writes
    rt->devices.apu.set_clock(dev::Apu::Clock{rt->sched.get(), [](void* s) {
        return static_cast<sched::Scheduler*>(s)->now_ns();  // a plain read: safe inside the fault handler
    }});
    rt->devices.nv2a.set_method_sink(&rt->nv2a_methods);
    rt->vblank.reset(new glue::VblankSource(*rt->sched, rt->devices.nv2a));
    // RC12 event trace (docs/perf/EVENT_TRACE.md): this thread runs the guest; the stall watchdog reads the pusher through
    // these probes (atomic counters per tick, GET/PUT once per stall) until stop_pusher below clears them.
    ngb::etrace::set_thread_role(ngb::etrace::kRoleGuest);
    static ngb::etrace::Probes trace_probes;
    trace_probes.user = &rt->devices.nv2a;
    trace_probes.progress = [](void* u) { return static_cast<dev::Nv2a*>(u)->progress(); };
    trace_probes.busy = [](void* u) { return !static_cast<dev::Nv2a*>(u)->quiescent(); };
    trace_probes.get = [](void* u) { return static_cast<dev::Nv2a*>(u)->dma_get(); };
    trace_probes.put = [](void* u) { return static_cast<dev::Nv2a*>(u)->dma_put(); };
    ngb::etrace::set_probes(&trace_probes);
    {
        // ADR 0039: real-time vblanks (game NRO) also pace the voice processor by the wall clock, so a guest slower than
        // the console still hears 48 kHz of real time; off for the harness and every replay (guest clock, as before).
        const glue::VblankHooks h = glue::vblank_hooks();
        // A/B (apu_ab.hpp, ngb-env.txt): NGB_APU_PACE=guest keeps the rc5 guest-time voice processor; NGB_APU_LISTS mutes lists.
        const dev::ApuAbFlags ab = dev::ApuAbFlags::from_env();
        rt->devices.apu.set_list_mute(ab.list_mute);
        if (ab.any() || !ab.warn.empty())
            rt->log("[boot] APU A/B:" + (ab.any() ? " " + ab.describe() : std::string()) +
                    (ab.warn.empty() ? std::string() : " (ignored: " + ab.warn + ")"));
        if (h.realtime && !ab.pace_guest) {
            g_apu_wall = h.wall_now_ns ? h.wall_now_ns : &apu_steady_ns;
            rt->devices.apu.set_pace_clock(dev::Apu::Clock{nullptr, [](void*) { return g_apu_wall(); }});
            // ADR 0043: guest-fed streams are held at the guest's write point (NGB_APU_PACE=wall: the rc6 behaviour).
            rt->devices.apu.set_feed_hold(!ab.feed_hold_off);
            rt->devices.apu.set_trap_run(ab.trap_run);  // default on (rc11b); NGB_APU_TRAP=0 = old behaviour
            rt->devices.apu.set_guest_stall_ms(ab.stall_ms);  // NGB_APU_STALL_MS, default 200 (rc11b)
        }
    }
    // Gamepads: controller port p on USB0 root port kPadRootPort[p], behind the controller's own 3-port hub (xemu's default xbox machine wiring: players 1-4
    // on root ports 3, 4, 1, 2; one source, unverified). Port 1 always has a pad (neutral without a source); ports
    // 2-4 only when the source reports them connected at boot.
    {
        static const unsigned kPadRootPort[4] = {2, 3, 0, 1};
        platform::IXboxPadSource* src = opt.pads ? opt.pads : platform::pad_source();
        for (unsigned p = 0; p < 4; ++p) {
            if (p > 0 && !(src && src->read(static_cast<int>(p)).connected)) continue;
            rt->pads[p].reset(new dev::XidGamepad(p, src));
            rt->hubs[p].reset(new dev::UsbHub(3));
            rt->hubs[p]->attach(0, rt->pads[p].get());
            rt->usb0.attach(kPadRootPort[p], rt->hubs[p].get());
        }
        rt->usb0.set_ram(ram);
        rt->usb1.set_ram(ram);
        rt->usb0.set_irq_sink(&rt->adapter->irq_sink());
        rt->usb1.set_irq_sink(&rt->adapter->irq_sink());
    }
    // Per-vblank device service: the APU mailbox, and the USB frames (1 ms each) since the last vblank.
    rt->vblank->set_on_vblank([](void*) {
        if (g->window_ns >= 0 && g->sched->now_ns() >= g->window_ns) {
            g->window_ns = -1;
            g->rep->window_start = window_snapshot();
            NGB_CG_WINDOW(true);
        }
        if (g->window_timeline && g->devices.nv2a.stats().vblanks % 60 == 0) {
            // Local log: push-buffer words per guest second, to find a steady segment (menus vs a level).
            const uint64_t w = g->devices.nv2a.stats().words;
            char b[96];
            std::snprintf(b, sizeof b, "[perf] guest_s=%lld pb_words=%llu", (long long)(g->sched->now_ns() / 1000000000),
                          (unsigned long long)(w - g->tl_words));
            g->tl_words = w;
            g->log(b);
        }
        g->devices.apu.frame();
        const int64_t now = g->sched->now_ns();
        if (g->vblank_probe) g->vblank_probe(now);
        if (g->throttle_flip_ns > 0) {
            // Harness A/B (ADR 0040): every guest flip costs this much more wall time on the guest thread.
            const uint64_t f = g->devices.nv2a.stats().flips;
            if (f > g->throttle_flips) {
                std::this_thread::sleep_for(std::chrono::nanoseconds(g->throttle_flip_ns * int64_t(f - g->throttle_flips)));
                g->throttle_flips = f;
            }
        }
        if (g->game_speed) {
            // ADR 0040: between the title's frames (the guest thread is in the vblank's dispatch), before its next frame
            // reads its tick count. The wall clock and the anchor's slack come from the real-time vblank (glue/vblank).
            const glue::VblankClock vc = glue::vblank_clock();
            const int64_t wall = vc.last_wall_ns >= 0 ? vc.last_wall_ns
                                                      : std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                            std::chrono::steady_clock::now().time_since_epoch()).count();
            if (g->gs_wall0 < 0) g->gs_wall0 = wall;
            kshim::GuestMemory* m = &g->kernel->mem;
            auto wr32 = [](void* u, uint32_t va, uint32_t v) {
                auto* mm = static_cast<kshim::GuestMemory*>(u);
                if (mm->valid(va, 4)) mm->wr32(va, v);
            };
            const int req = g->gs_mode_req.exchange(-1, std::memory_order_acq_rel);
            if (req >= 0) g->game_speed->set_mode(static_cast<rt::GameSpeedMode>(req), wr32, m);
            g->game_speed->on_vblank(
                g->devices.nv2a.stats().flips, wall, vc.waited_ns,
                [](void* u, uint32_t va) { auto* mm = static_cast<kshim::GuestMemory*>(u); return mm->valid(va, 4) ? mm->rd32(va) : 0u; },
                wr32, m);
            const rt::GameSpeedStats& gst = g->game_speed->stats();
            g->gs_frames.store(gst.frames, std::memory_order_relaxed);
            g->gs_ticks.store(gst.ticks, std::memory_order_relaxed);
            g->gs_ticks_now.store(gst.ticks_now, std::memory_order_relaxed);
            g->gs_backoffs.store(gst.backoffs, std::memory_order_relaxed);
            g->gs_down_need.store(gst.down_need, std::memory_order_relaxed);
            for (int i = 0; i < 4; ++i) g->gs_at_need[i].store(gst.frames_at_need[i], std::memory_order_relaxed);
            g->gs_light_downs.store(gst.light_downs, std::memory_order_relaxed);
            g->gs_light_bounces.store(gst.light_bounces, std::memory_order_relaxed);
            if (wall - g->gs_last_log >= 10'000'000'000ll) {
                // One line per 10 s of wall time (boot.log / harness log): guest seconds, frames, ticks, ticks per frame.
                g->gs_last_log = wall;
                char b[160];
                std::snprintf(b, sizeof b, "[speed] wall_s=%.1f guest_s=%.1f frames=%llu ticks=%llu ticks_now=%u last_ran=%u title_req=%u debt=%.2f",
                              (wall - g->gs_wall0) / 1e9, now / 1e9, (unsigned long long)gst.frames,
                              (unsigned long long)gst.ticks, gst.ticks_now, gst.last_ran, gst.title_req, gst.debt);
                g->log(b);
            }
        }
        int64_t frames = (now - g->usb_last_ns) / 1000000;
        if (frames <= 0) return;
        g->usb_last_ns += frames * 1000000;
        if (frames > 64) frames = 64;  // after a long stall, do not replay seconds of frames at once
        g->usb0.tick(static_cast<unsigned>(frames));
        g->usb1.tick(static_cast<unsigned>(frames));
    }, nullptr);
    if (opt.fault_handler && rep.guest_space && mem::posix::supported()) {
        rt->pool.reset(new mem::ExceptionSlotPool(8, 16 * 1024));
        mem::GuestWindow w;
        w.host_base = reinterpret_cast<uint64_t>(rt->space.base());
        if (!mem::posix::install(&rt->bus, w, rt->pool.get(), &rt->fault_log))
            rt->log("[boot] MMIO fault handler not installed");
    }

    stage_mark("devices_mmio");
    // The kernel's PE header at 0x80010000 (only with the reserved space; see guest_mem.hpp kKernelImage): MZ,
    // e_lfanew 0x80, PE signature, i386, one section named ".text" with no INIT section (PE/COFF layout, Microsoft
    // PE format spec). Titles that look for the kernel's INIT section to reclaim it find none and move on.
    // Without the reserved space (the console layout) the same header goes into the runtime's own page, which the
    // lifted code reaches through ngb_xslow (ngb_gen_prelude.h NGB_CONSOLE_MEM); kshim's alias there is the window.
    {
        const uint32_t h = kshim::kKernelImage, pe = h + 0x80, opt_size = 0xE0, sect = pe + 0x18 + opt_size;
        uint8_t* own = rep.guest_space ? nullptr : ngb_rt_console_kernel_image();
        auto w16 = [&](uint32_t va, uint16_t v) { own ? (void)std::memcpy(own + (va - h), &v, 2) : k.mem.wr16(va, v); };
        auto w32 = [&](uint32_t va, uint32_t v) { own ? (void)std::memcpy(own + (va - h), &v, 4) : k.mem.wr32(va, v); };
        w16(h, 0x5A4D);
        w32(h + 0x3C, 0x80);
        w32(pe, 0x00004550);
        w16(pe + 4, 0x014C);
        w16(pe + 6, 1);
        w16(pe + 0x14, opt_size);
        w16(pe + 0x18, 0x010B);  // PE32 optional header magic
        if (own) std::memcpy(own + (sect - h), ".text\0\0\0", 8);
        else k.mem.write(sect, ".text\0\0\0", 8);
    }

    // 3. XBE.
    rep.stage = "load";
    progress(nullptr, "reading default.xbe");
    {
        if (rt->archive) {
            kshim::IVfs::Fd fd = 0;
            uint64_t n = 0;
            if (rt->archive->open(game_dir + "/default.xbe", false, false, false, fd) != kshim::VfsError::Ok ||
                rt->archive->size(fd, n) != kshim::VfsError::Ok) {
                rt->log("[boot] cannot read the XBE (default.xbe is not in the archive)");
                return 2;
            }
            rt->xbe.resize(size_t(n));
            uint32_t got = 0;
            if (n && (rt->archive->read(fd, 0, rt->xbe.data(), uint32_t(n), got) != kshim::VfsError::Ok || got != n)) {
                rt->log("[boot] cannot read the XBE from the archive");
                return 2;
            }
            rt->archive->close(fd);
        } else {
            if (!read_file_bytes(opt.xbe_path, rt->xbe)) {
                rt->log("[boot] cannot read the XBE");
                return 2;
            }
        }
    }
    stage_mark("xbe_read");
    kshim::XbeInfo info;
    std::string err;
    if (!kshim::load_xbe(k, rt->xbe, info, err)) {
        rt->log("[boot] XBE load failed: " + err);
        return 3;
    }
    stage_mark("xbe_load");
    rt->image_hash = kshim::sha1_hex(rt->xbe.data(), rt->xbe.size());   // names the disc for the cheats table (RC13)
    ngb_rt_set_code_range(info.code_lo, info.code_hi);
    progress(nullptr, "default.xbe loaded, " + std::to_string(rt->xbe.size() / 1024) + " KiB");
    rep.stage = "bind";
    rep.bound_slots = ngb_rt_bind_kernel_imports(info.thunk);
    if (rep.bound_slots < 0) {
        rt->log("[boot] kernel import binding failed");
        return 4;
    }

    stage_mark("bind");
    rt->log("[boot] stage_ms " + stage_ms);
    // 4. Entry point as the first guest thread.
    rep.stage = "entry";
    uint32_t handle = 0;
    if (const auto ts = rt->adapter->start_thread(info.entry, 0, handle); ts != 0) {
        rt->log("[boot] could not start the entry thread (status " + kshim::hex32(static_cast<uint32_t>(ts)) + ")");
        return 5;
    }
    rep.stage = "run";
    progress("guest-start", "entry thread started, " + std::to_string(rep.bound_slots) + " kernel imports bound");
    if (!rt->vblank->start()) rt->log("[boot] vblank timer not started");
    if (rt->devices.apu.paced()) {
        // Paced VP (ADR 0039): a service point every 4 ms of guest time between vblanks, so the frames due on the wall
        // clock reach the audio thread in small steps rather than one burst per (late) vblank. With the VP on its own
        // thread (ADR 0046) the tick is the guest's sign of life for the guest-fed voices (and the GP mailbox).
        if (start_apu_vp_thread(*rt->sched, rt->devices.apu)) rt->log("[boot] APU voice processor on its own thread (ADR 0046)");
        rt->apu_tick.reset(new glue::ServiceTick(*rt->sched, 4'000'000, [](void*) { g->devices.apu.frame(); }, nullptr));
        if (!rt->apu_tick->start()) rt->log("[boot] APU service tick not started");
    }
    if (opt.service_point) {
        rt->service.reset(new glue::ServiceTick(*rt->sched, opt.service_period_ns, opt.service_point, opt.service_user));
        if (!rt->service->start()) rt->log("[boot] service tick not started");
    }
#if defined(NGB_PERF) && NGB_PERF > 0
    const int perf_flat = std::getenv("NGB_PERF_FLAT") ? perf_flat_dispatch() : 0;
    ngb_perf.t_last = ngb_perf_now_ns();
    const uint64_t perf_t0 = ngb_perf.t_last;
#endif
    if (pusher.mode == dev::PusherMode::Async) {
        // After the unlock the pusher wakes a host-clock dispatcher that may sleep (src/devices does not know the scheduler).
        pusher.on_irq_changed = [](void* s) { static_cast<sched::Scheduler*>(s)->wake_idle(); };
        pusher.irq_user = rt->sched.get();
        if (dev::MethodTap* t = dev::method_tap()) t->set_deferred_flip(true);
        g_pusher_fallback_reason.store(nullptr, std::memory_order_release);
        rt->devices.nv2a.set_pusher(pusher);
        rt->log("[boot] NV2A pusher: async (ADR 0033), chunk " + std::to_string(pusher.chunk_words) + " words" +
                (pusher.park ? ", adaptive spin-then-park (NGB_PUSHER_PARK=1)" : ""));
    }
    // ADR 0041 watchdog: an async pusher that parks on a runaway or makes no progress with work pending for
    // NGB_PUSHER_WATCHDOG_MS (default 3000, 0 = off) falls back to the synchronous parse for the rest of the run.
    // ASYNC-2 (ADR 0041 amendment 3): so does a run where async makes the game slower, i.e. the render thread is
    // saturated while the guest flips under 27 times a second for 10 s in a row (dev::PusherSlowGuard);
    // NGB_PUSHER_SLOW_FALLBACK=0 turns that rule off.
    std::atomic<bool> watch_stop{false};
    std::thread watchdog;
    if (pusher.mode == dev::PusherMode::Async) {
        const char* wenv = std::getenv("NGB_PUSHER_WATCHDOG_MS");
        const int64_t stall_ms = wenv && *wenv ? std::strtoll(wenv, nullptr, 10) : 3000;
        const char* senv = std::getenv("NGB_PUSHER_SLOW_FALLBACK");
        const bool slow_rule = !(senv && senv[0] == '0');
        if (stall_ms > 0 || slow_rule) {
            watchdog = std::thread([rt, stall_ms, slow_rule, &watch_stop] {
                dev::PusherSlowGuard guard;
                while (!watch_stop.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    const char* why = stall_ms > 0 ? rt->devices.nv2a.watchdog_reason(stall_ms) : nullptr;
                    if (!why && slow_rule && rt->devices.nv2a.async_mode()) {
                        const dev::MethodTap* tap = dev::method_tap();
                        const auto now = std::chrono::steady_clock::now().time_since_epoch();
                        why = guard.feed(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count(),
                                         rt->devices.nv2a.stats().flips, tap ? tap->consumer_busy_us() : 0);
                    }
                    if (why) {
                        char line[224];
                        std::snprintf(line, sizeof line,
                                      "[boot] PUSHER_FALLBACK reason=%s ms_since_progress=%lld render_busy=%.2f fps=%.1f: "
                                      "sync parse from here on",
                                      why, (long long)rt->devices.nv2a.ms_since_progress(), guard.last_busy(), guard.last_fps());
                        g_pusher_fallback_reason.store(why, std::memory_order_release);
                        rt->devices.nv2a.fallback_to_sync();
                        rt->log(line);
                        return;
                    }
                }
            });
        }
    }
    const sched::RunResult rr = rt->sched->run();
    watch_stop.store(true, std::memory_order_release);
    if (watchdog.joinable()) watchdog.join();
    // ADR 0033 section 8 order: the scheduler run has returned; stop the vblank, then join the pusher (it writes guest
    // RAM and calls the tap and the sinks), before the report reads the pusher-written counters. The tap and renderer
    // belong to the caller and stop after this function returns.
    rt->vblank->stop();
    if (rt->apu_tick) rt->apu_tick->stop();
    rt->devices.apu.stop_vp_thread();  // it reads and writes guest RAM and feeds the tap
    ngb::etrace::clear_probes();       // waits for a watchdog read in flight
    rt->devices.nv2a.stop_pusher();
#if defined(NGB_PERF) && NGB_PERF > 0
    ngb_perf_mode(NGB_PERF_RUNTIME);
    rep.perf = perf_summary(rt->sched->stats(), ngb_perf.t_last - perf_t0, perf_flat);
#endif
    NGB_CG_WINDOW(false);
    if (!rep.window_start.empty()) rep.window_end = window_snapshot();
    rep.stage = "stopped";
    if (rep.end.empty()) rep.end = end_name(rr);
    const glue::GlueStats& gs = rt->adapter->stats();
    rep.threads_created = gs.threads_created;
    rep.threads_exited = gs.threads_exited;
    rep.files_opened = rt->vfs.opens();
    rep.nv2a_kicks = rt->devices.nv2a.stats().kicks;
    rep.nv2a = nv2a_summary(rt->devices.nv2a, rt->nv2a_methods);
    if (pusher.mode == dev::PusherMode::Async) {  // how often the scheduler waited for the pusher, and gave up (ADR 0033)
        const sched::Stats& ss = rt->sched->stats();
        if (!rep.nv2a.empty() && rep.nv2a.back() == '\n') rep.nv2a.pop_back();
        rep.nv2a += " device_waits=" + std::to_string(ss.device_waits) +
                    " device_wait_timeouts=" + std::to_string(ss.device_wait_timeouts) +
                    " device_hold_releases=" + std::to_string(ss.device_hold_releases) +
                    " device_wait_ms=" + std::to_string(rt->sched->live_clock().device_wait_ns / 1000000) +
                    " idle_jump_ms=" + std::to_string(rt->sched->live_clock().idle_ns / 1000000);
        // RC13 C2: the device wait split by what the pusher was doing (device_wait_kind_of); the four sum to the
        // waits' wall time (device_wait_ms, up to rounding).
        for (int k = 0; k < kDevWaitKinds; ++k)
            rep.nv2a += std::string(" device_wait_") + device_wait_kind_name(k) + "_ms=" +
                        std::to_string(ss.device_wait_kind_ns[k] / 1000000);
        rep.nv2a += "\n";
    }
    if (g_gaps.on) rt->log("[boot] " + entry_gaps_line());
    if (rt->game_speed) {
        const rt::GameSpeedStats& gst = rt->game_speed->stats();
        const glue::VblankClock vc = glue::vblank_clock();
        const double secs = (vc.last_wall_ns >= 0 && rt->gs_wall0 >= 0) ? (vc.last_wall_ns - rt->gs_wall0) / 1e9 : 0;
        static const char* kModes[] = {"off", "measure", "auto", "lock30"};
        char b[320];
        std::snprintf(b, sizeof b,
                      "mode=%s frames=%llu ticks=%llu wall_s=%.1f fps=%.2f speed=%.3f writes=%llu title_requests=%llu "
                      "by_ticks=%llu,%llu,%llu,%llu,%llu ticks_now=%u",
                      kModes[static_cast<int>(opt.game_speed.mode)], (unsigned long long)gst.frames, (unsigned long long)gst.ticks,
                      secs, secs > 0 ? gst.frames / secs : 0.0, secs > 0 ? gst.ticks / (60.0 * secs) : 0.0,
                      (unsigned long long)gst.writes, (unsigned long long)gst.title_requests,
                      (unsigned long long)gst.frames_by_ticks[0], (unsigned long long)gst.frames_by_ticks[1],
                      (unsigned long long)gst.frames_by_ticks[2], (unsigned long long)gst.frames_by_ticks[3],
                      (unsigned long long)gst.frames_by_ticks[4], gst.ticks_now);
        rep.game_speed = b;
    }
    rep.mmio_faults = rt->fault_log.total();
    rep.mmio_direct = ngb_rt_mmio_direct;
    rep.console_alias = ngb_rt_console_alias;
    rep.console_stray = ngb_rt_console_stray;
    write_fault_sites(rt->fault_log);
    if (ngb_rt_icall_recording) {
        const int rows = ngb_rt_icall_sites_flush();
        rt->log(rows >= 0 ? "[boot] indirect-call target sets written (NGB_ICALL_SITES_OUT), " + std::to_string(rows) + " rows"
                          : std::string("[boot] NGB_ICALL_SITES_OUT could not be written"));
    }
    rep.usb_accesses = rt->usb0.stats().reads + rt->usb0.stats().writes + rt->usb1.stats().reads + rt->usb1.stats().writes;
    rep.usb = usb_summary();
    ngb_rt_stats st;
    ngb_rt_get_stats(&st);
    rep.icall_misses = st.icall_fail + st.icall_not_code;
    rep.untranslated = st.unimpl;
    rep.debug_prints = st.debug_prints;
    rep.guest_ns = rt->sched->now_ns();
    return 0;
}

static std::string nv2a_summary(const dev::Nv2a& n, const dev::MethodRecorder& m) {
    const dev::Nv2aStats st = n.stats();
    char b[640];
    std::snprintf(b, sizeof b,
                  "nv2a: words=%llu methods=%llu kelvin=%llu distinct=%u jumps=%llu calls=%llu returns=%llu "
                  "errors=%llu stalls=%llu sw_methods=%llu ctx_switches=%llu ref_writes=%llu sem_releases=%llu "
                  "flips=%llu vblanks=%llu idle=%d get_eq_put=%d unmodelled=%llu\n",
                  (unsigned long long)st.words, (unsigned long long)st.methods, (unsigned long long)m.kelvin(),
                  m.distinct_methods(), (unsigned long long)st.jumps, (unsigned long long)st.calls,
                  (unsigned long long)st.returns, (unsigned long long)st.pusher_errors, (unsigned long long)st.stalls,
                  (unsigned long long)st.sw_methods, (unsigned long long)st.ctx_switches,
                  (unsigned long long)st.ref_writes, (unsigned long long)st.semaphore_releases,
                  (unsigned long long)st.flips, (unsigned long long)st.vblanks, n.idle_racy() ? 1 : 0, n.drained_racy() ? 1 : 0,
                  (unsigned long long)st.unmodelled);
    // ADR 0033: the pusher mode in the NV2A line; async adds its stall and runaway counts. Racy reads, no lock.
    char p[256];
    n.pusher_summary(p, sizeof p);
    std::string line = b;
    if (!line.empty() && line.back() == '\n') line.pop_back();
    line += std::string(" ") + p + " runaways=" + std::to_string(st.runaways);
    // NGB_PUSHER_FAST: data words taken as runs of plain methods (absent while off, so the line stays as before).
    if (st.fast_words) line += " fast_words=" + std::to_string(st.fast_words);
    return line + "\n";
}

std::string pusher_live_summary() {
    if (!g) return std::string();
    const dev::Nv2a& n = g->devices.nv2a;
    const dev::SpinLockStats l = n.lock_stats();
    const char* why = g_pusher_fallback_reason.load(std::memory_order_acquire);
    const dev::Nv2a::IdleStats i = n.idle_stats();
    // Spin-then-park counters (NGB_PUSHER_PARK A/B): lock_spins/lock_parks and the mean and longest time from a release
    // to its parked waiter running; idle_* are the same for the idle pusher (yields, sleeps, kick to running).
    char b[640];
    std::snprintf(b, sizeof b,
                  "mode=%s fallbacks=%llu fallback_reason=%s runaways=%llu ms_since_progress=%lld lock_contended=%llu "
                  "lock_sleeps=%llu lock_wait_ms=%.1f lock_max_us=%.1f lock_yields=%llu park=%d lock_spins=%llu "
                  "lock_parks=%llu lock_wake_us=%.1f lock_wake_max_us=%.1f lock_spin_bound=%u idle_spins=%llu "
                  "idle_parks=%llu idle_wake_us=%.1f idle_wake_max_us=%.1f idle_spin_bound=%u",
                  n.async_mode() ? "async" : "sync", (unsigned long long)n.fallbacks(), why ? why : "none",
                  (unsigned long long)n.stats().runaways, (long long)(n.async_mode() ? n.ms_since_progress() : 0),
                  (unsigned long long)l.contended, (unsigned long long)l.sleeps, l.wait_ns / 1e6, l.max_wait_ns / 1e3,
                  (unsigned long long)n.lock_yields(), i.park ? 1 : 0, (unsigned long long)l.spins,
                  (unsigned long long)l.parks, l.wakes ? l.wake_ns / 1e3 / double(l.wakes) : 0.0, l.max_wake_ns / 1e3,
                  unsigned(l.spin_bound), (unsigned long long)i.spins, (unsigned long long)i.parks,
                  i.wakes ? i.wake_ns / 1e3 / double(i.wakes) : 0.0, i.max_wake_ns / 1e3, unsigned(i.spin_bound));
    std::string out = b;
    // NGB_PUSHER_CPU_TIME=1 (counters only): wall vs thread CPU time of the chunks run under the device lock.
    if (n.cpu_time())
        out += " run_wall_ms=" + std::to_string(n.run_wall_ns() / 1000000) + " run_cpu_ms=" + std::to_string(n.run_cpu_ns() / 1000000);
    return out;
}

LiveCounters live_counters() {
    LiveCounters c;
    if (!g || !g->sched || !g->adapter) return c;
    c.running = true;
    c.kernel_calls = g->rep->kernel_calls;
    c.distinct_exports = g->rep->distinct_exports;
    const glue::GlueStats& gs = g->adapter->stats();
    c.threads_created = gs.threads_created;
    c.threads_exited = gs.threads_exited;
    c.files_opened = g->vfs.opens();
    const dev::Nv2aStats ns = g->devices.nv2a.stats();
    c.nv2a_kicks = ns.kicks;
    c.nv2a_flips = ns.flips;
    c.vblanks = ns.vblanks;
    c.guest_ms = g->sched->now_ns() / 1000000;
    c.current_thread = g->sched->current_thread();
    const uint32_t o = g_last_ordinal.load(std::memory_order_relaxed);
    c.last_kernel_call = o ? kshim::export_name(o) : "none";
    return c;
}

static_assert(int{kDevWaitKinds} == sched::Config::kDeviceWaitKinds, "the C2 split has one Stats bucket per kind");

int device_wait_kind_of(bool pusher_in_flip_wait, std::uint8_t render_phase, std::uint8_t record_phase,
                        std::uint8_t pusher_phase) {
    if (!pusher_in_flip_wait) {
        switch (pusher_phase) {
            case dev::Nv2a::kPhaseLockWait: return kDevWaitLock;
            case dev::Nv2a::kPhaseReserve: return kDevWaitReserve;
            case dev::Nv2a::kPhaseOther: return kDevWaitIdle;
            default: return kDevWaitDecode;
        }
    }
    if (render_phase == prof::kPipeWait || record_phase == prof::kPipeWait) return kDevWaitUber;
    if (render_phase == prof::kSubmit || record_phase == prof::kSubmit) return kDevWaitSubmit;
    return kDevWaitFlip;
}

const char* device_wait_kind_name(int kind) {
    static const char* const n[kDevWaitKinds] = {"decode", "flip", "uber", "submit", "lock", "reserve", "idle"};
    return kind >= 0 && kind < kDevWaitKinds ? n[kind] : "?";
}

int64_t device_hold_ns_from_env(const char* v, std::string* why) {
    const int64_t def = kDeviceHoldDefaultMs * 1'000'000;
    if (!v || !*v) return def;
    if (std::strcmp(v, "off") == 0) return -1;
    char* end = nullptr;
    const long n = std::strtol(v, &end, 10);
    if (end && *end == '\0' && n == -1) return -1;
    if (end && *end == '\0' && n >= 0 && n <= 1000) return static_cast<int64_t>(n) * 1'000'000;
    if (why) *why = std::string("NGB_SCHED_DEVICE_HOLD_MS=") + v + " is not -1, off or 0..1000; the default " +
                    std::to_string(kDeviceHoldDefaultMs) + " ms applies";
    return def;
}

int64_t guest_ms() { return g && g->sched ? g->sched->now_ns() / 1000000 : 0; }

uint8_t* guest_ptr(uint32_t va, uint32_t len) { return g && g->kernel ? g->kernel->mem.phys_ptr(va, len) : nullptr; }
void set_saves_blocked(bool on) {
    if (g && g->kernel) g->kernel->saves_blocked.store(on, std::memory_order_relaxed);
}
std::string game_image_hash() { return g ? g->image_hash : std::string(); }

GuestClock guest_clock() {
    GuestClock c;
    if (!g || !g->sched) return c;
    c.guest_ns = g->sched->now_ns();
    const sched::Scheduler::LiveClock l = g->sched->live_clock();
    c.idle_ns = l.idle_ns;
    c.device_wait_ns = l.device_wait_ns;
    c.device_waits = l.device_waits;
    c.device_wait_timeouts = l.device_wait_timeouts;
    c.device_hold_releases = l.device_hold_releases;
    return c;
}

DevWaitSplit dev_wait_split() {
    DevWaitSplit d;
    if (!g || !g->sched) return d;
    const sched::Scheduler::LiveClock l = g->sched->live_clock();
    for (int k = 0; k < kDevWaitKinds; ++k) d.kind_ns[k] = l.device_wait_kind_ns[k];
    const dev::Nv2a& n = g->devices.nv2a;
    d.cpu_time = n.cpu_time();
    if (d.cpu_time) {
        d.run_wall_ns = n.run_wall_ns();
        d.run_cpu_ns = n.run_cpu_ns();
    }
    return d;
}

void set_game_speed_mode(rt::GameSpeedMode m) {
    if (g) g->gs_mode_req.store(static_cast<int>(m), std::memory_order_release);
}

GameSpeedBackoff game_speed_backoff() {
    GameSpeedBackoff b;
    b.on = g && g->game_speed && g_gs_backoff_on.load(std::memory_order_relaxed);
    if (!b.on) return b;
    b.backoffs = g->gs_backoffs.load(std::memory_order_relaxed);
    b.down_need = g->gs_down_need.load(std::memory_order_relaxed);
    for (int i = 0; i < 4; ++i) b.frames_at_need[i] = g->gs_at_need[i].load(std::memory_order_relaxed);
    b.light_downs = g->gs_light_downs.load(std::memory_order_relaxed);
    b.light_bounces = g->gs_light_bounces.load(std::memory_order_relaxed);
    return b;
}

void game_speed_counters(uint64_t* frames, uint64_t* ticks, uint32_t* ticks_now) {
    const bool on = g && g->game_speed;
    if (frames) *frames = on ? g->gs_frames.load(std::memory_order_relaxed) : 0;
    if (ticks) *ticks = on ? g->gs_ticks.load(std::memory_order_relaxed) : 0;
    if (ticks_now) *ticks_now = on ? g->gs_ticks_now.load(std::memory_order_relaxed) : 1;
}

void nv2a_progress(uint64_t* flips, uint64_t* vblanks) {
    const dev::Nv2aStats n = g ? g->devices.nv2a.stats() : dev::Nv2aStats{};
    if (flips) *flips = n.flips;
    if (vblanks) *vblanks = n.vblanks;
}

void apu_progress(uint64_t* vp_frames, bool* paced, uint64_t* skipped) {
    if (vp_frames) *vp_frames = g ? g->devices.apu.vp_frames() : 0;
    if (paced) *paced = g && g->devices.apu.paced();
    if (skipped) *skipped = g ? g->devices.apu.pace_skipped_frames() : 0;
}

void apu_voice_counters(uint64_t out[5]) {
    for (int i = 0; i < 5; ++i) out[i] = 0;
    if (!g) return;
    const dev::Apu& a = g->devices.apu;
    out[0] = a.vp_list_voices(0);
    out[1] = a.vp_list_voices(1);
    out[2] = a.vp_list_voices(2);
    out[3] = a.vp_voices_on();
    out[4] = a.vp_voices_ended();
}

void apu_vp_diag(uint64_t out[4]) {
    for (int i = 0; i < 4; ++i) out[i] = 0;
    if (!g) return;
    const dev::Apu::VpDiag d = g->devices.apu.vp_diag_take();
    out[0] = d.iters; out[1] = d.late_max_ns; out[2] = d.lock_wait_max_ns; out[3] = d.chunk_max_ns;
}

void apu_feed_counters(uint64_t out[kApuFeedCounters]) {
    for (int i = 0; i < kApuFeedCounters; ++i) out[i] = 0;
    if (!g) return;
    const dev::Apu::FeedStats& f = g->devices.apu.feed_stats();
    out[0] = f.ssl_flips; out[1] = f.ssl_stale; out[2] = f.ring_voices; out[3] = f.ring_stale;
    out[4] = f.held_frames; out[5] = f.holds; out[6] = f.hold_timeouts;
    out[7] = f.stall_pauses; out[8] = f.stall_frames;
    out[9] = f.lost_trapped; out[10] = f.lost_halted; out[11] = f.lost_other; out[12] = g->devices.apu.vp_traps();
}

void apu_pace_wall_now(bool feed_hold, int resume_frames) {
    if (!g || g->devices.apu.paced()) return;
    if (resume_frames >= 0) g->devices.apu.set_feed_resume_frames(static_cast<uint32_t>(resume_frames));
    if (!g_apu_wall) g_apu_wall = &apu_steady_ns;
    g->devices.apu.set_feed_hold(feed_hold);
    const dev::ApuAbFlags ab = dev::ApuAbFlags::from_env();
    g->devices.apu.set_trap_run(ab.trap_run);
    g->devices.apu.set_guest_stall_ms(ab.stall_ms);
    g->devices.apu.set_pace_clock(dev::Apu::Clock{nullptr, [](void*) { return g_apu_wall(); }});
    if (start_apu_vp_thread(*g->sched, g->devices.apu)) g->log("[boot] APU voice processor on its own thread (ADR 0046)");
    g->apu_tick.reset(new glue::ServiceTick(*g->sched, 4'000'000, [](void*) { g->devices.apu.frame(); }, nullptr));
    if (!g->apu_tick->start()) g->log("[boot] APU service tick not started");
}

std::string live_summary() {
    if (!g) return "no boot running";
    std::string s;
    char b[128];
    s += g->adapter->wait_dump();
    for (const SpinSite& e : g_spins) {
        if (!e.va) break;
        std::snprintf(b, sizeof b, "  spin loop %08x: %llu back edges; regs", e.va, (unsigned long long)e.n);
        s += b;
        for (uint32_t v : e.regs) {
            std::snprintf(b, sizeof b, " %08x", v);
            s += b;
        }
        s += "\n";
    }
    std::snprintf(b, sizeof b, "kernel_calls=%llu mmio_faults=%llu nv2a_kicks=%llu vblanks=%llu\n",
                  (unsigned long long)g->rep->kernel_calls, (unsigned long long)g->fault_log.total(),
                  (unsigned long long)g->devices.nv2a.stats().kicks, (unsigned long long)g->devices.nv2a.stats().vblanks);
    s += b;
    const rt::FiberStats fs = rt::fiber_stats();
    std::snprintf(b, sizeof b, "guest fibers: switches=%llu started=%llu adopted=%llu recycled=%llu freed=%llu live=%llu\n",
                  (unsigned long long)fs.switches, (unsigned long long)fs.started, (unsigned long long)fs.adopted,
                  (unsigned long long)fs.recycled, (unsigned long long)fs.freed, (unsigned long long)fs.live);
    s += b;
    s += nv2a_summary(g->devices.nv2a, g->nv2a_methods);
    {
        dev::AccessRecord ar[16];
        const unsigned m = g->devices.nv2a.unmodelled_log().snapshot(ar, 16);
        for (unsigned i = 0; i < m; ++i) {
            std::snprintf(b, sizeof b, "  nv2a unmodelled %06x %s\n", ar[i].off, ar[i].write ? "write" : "read");
            s += b;
        }
    }
    {
        // APU DSP scratch: GP/EP scatter-gather tables (8-byte entries, first word = physical page), reset regs.
        const dev::StubDevice& a = g->devices.apu.regs();
        kshim::Kernel& k = *g->kernel;
        for (const auto& t : {std::make_pair("gp", 0x2040u), std::make_pair("ep", 0x2048u)}) {
            const uint32_t base = static_cast<uint32_t>(a.peek(t.second, 4));
            std::snprintf(b, sizeof b, "  apu %s scratch table %08x max %u rst %x pages", t.first, base,
                          (unsigned)a.peek(t.second == 0x2040u ? 0x20D4 : 0x20DC, 4),
                          (unsigned)a.peek(t.second == 0x2040u ? 0x3FFFC : 0x5FFFC, 4));
            s += b;
            for (uint32_t i = 0; base && i < 4; ++i) {
                const uint32_t pa = base + 8 * i;
                std::snprintf(b, sizeof b, " %08x", k.mem.valid(0x80000000u | pa, 4) ? k.mem.rd32(0x80000000u | pa) : 0u);
                s += b;
            }
            s += "\n";
        }
        const dev::Apu& ap = g->devices.apu;
        char b2[320];
        std::snprintf(b2, sizeof b2, "  apu vp: frames=%llu methods=%llu voices_on=%llu ended=%llu notifies=%llu traps=%llu "
                      "fectl %08x sectl %08x ists %08x ien %08x\n",
                      (unsigned long long)ap.vp_frames(), (unsigned long long)ap.vp_methods(),
                      (unsigned long long)ap.vp_voices_on(), (unsigned long long)ap.vp_voices_ended(),
                      (unsigned long long)ap.vp_notifies(), (unsigned long long)ap.vp_traps(),
                      (unsigned)a.peek(dev::Apu::kFeCtl, 4), (unsigned)a.peek(dev::Apu::kSeCtl, 4),
                      (unsigned)a.peek(dev::Apu::kIsts, 4), (unsigned)a.peek(dev::Apu::kIen, 4));
        s += b2;
    }
    // Newest register accesses of the audio and USB devices, with values (newest first).
    const std::pair<const char*, const dev::AccessLog*> logs[] = {{"apu", &g->devices.apu.regs().log()},
                                                                    {"ac97", &g->devices.ac97.log()},
                                                                    {"usb0", &g->usb0.log()}};
    s += usb_summary() + "\n";
    for (const auto& p : g->pads) {
        if (!p) continue;
        uint8_t su[16][8];
        const unsigned m = p->setups(su);
        for (unsigned i = 0; i < m; ++i) {
            std::snprintf(b, sizeof b, "  pad setup %02x %02x %02x%02x %02x%02x %02x%02x\n", su[i][0], su[i][1], su[i][3],
                          su[i][2], su[i][5], su[i][4], su[i][7], su[i][6]);
            s += b;
        }
    }
    {
        const dev::OhciController& u = g->usb0;
        std::snprintf(b, sizeof b, "  usb0 control %08x status %08x enable %08x ports %08x %08x %08x %08x\n",
                      u.reg(dev::OhciController::HcControl), u.reg(dev::OhciController::HcInterruptStatus),
                      u.reg(dev::OhciController::HcInterruptEnable), u.reg(0x54), u.reg(0x58), u.reg(0x5C), u.reg(0x60));
        s += b;
    }
    for (const auto& l : logs) {
        dev::AccessRecord ar[64];
        const unsigned m = l.second->snapshot(ar, l.second == &g->usb0.log() ? 64 : 12);
        std::snprintf(b, sizeof b, "  %s: %llu accesses\n", l.first, (unsigned long long)l.second->total());
        s += b;
        for (unsigned i = 0; i < m; ++i) {
            std::snprintf(b, sizeof b, "    %s %05x/%u = %llx\n", ar[i].write ? "w" : "r", ar[i].off, ar[i].size,
                          (unsigned long long)ar[i].value);
            s += b;
        }
    }
    mem::FaultRecord fr[16];
    const unsigned n = g->fault_log.snapshot(fr, 16);
    for (unsigned i = 0; i < n; ++i) {
        std::snprintf(b, sizeof b, "  fault %08x size %u %s result %s host pc %llx\n", fr[i].guest_addr, fr[i].size,
                      fr[i].write ? "write" : "read", mem::to_string(fr[i].result), (unsigned long long)fr[i].pc);
        s += b;
    }
    return s;
}

std::string check_game_layout(const std::string& root, std::string& layout) {
    switch (kshim::ngba::detect_layout(root, platform::game_dir_override(root))) {
        case kshim::ngba::Layout::Tree: layout = "tree"; return {};
        case kshim::ngba::Layout::None: layout = "none"; return {};
        case kshim::ngba::Layout::Archive: break;
    }
    layout = "archive";
    kshim::PosixVfs posix;
    kshim::ArchiveVfs a(posix, platform::game_dir(root));
    return a.open_archive(root);
}

bool read_game_file_head(const std::string& root, const std::string& rel, std::vector<uint8_t>& out, size_t max) {
    out.clear();
    if (kshim::ngba::detect_layout(root, platform::game_dir_override(root)) == kshim::ngba::Layout::Archive) {
        kshim::PosixVfs posix;
        kshim::ArchiveVfs a(posix, platform::game_dir(root));
        if (!a.open_archive(root).empty()) return false;
        kshim::IVfs::Fd fd = 0;
        uint64_t n = 0;
        if (a.open(platform::game_dir(root) + "/" + rel, false, false, false, fd) != kshim::VfsError::Ok) return false;
        a.size(fd, n);
        out.resize(size_t(std::min<uint64_t>(n, max)));
        uint32_t got = 0;
        const bool ok = out.empty() || a.read(fd, 0, out.data(), uint32_t(out.size()), got) == kshim::VfsError::Ok;
        a.close(fd);
        out.resize(ok ? got : 0);
        return ok;
    }
    std::ifstream f(platform::game_dir(root) + "/" + rel, std::ios::binary);
    if (!f) return false;
    out.resize(max);
    f.read(reinterpret_cast<char*>(out.data()), std::streamsize(max));
    out.resize(size_t(f.gcount()));
    return true;
}

std::string format_report(const BootReport& r) {
    char b[640];
    std::snprintf(b, sizeof b,
                  "stage=%s end=%s first_unimplemented=%s guest_space=%d bound_slots=%d kernel_calls=%llu "
                  "distinct_exports=%u threads=%llu/%llu exited files_opened=%llu nv2a_kicks=%llu mmio_faults=%llu "
                  "mmio_direct=%llu usb_accesses=%llu icall_misses=%llu untranslated=%llu debug_prints=%llu guest_ms=%lld "
                  "console_alias=%llu console_stray=%llu",
                  r.stage.c_str(), r.end.c_str(), r.first_unimplemented.empty() ? "-" : r.first_unimplemented.c_str(),
                  r.guest_space ? 1 : 0, r.bound_slots, (unsigned long long)r.kernel_calls, r.distinct_exports,
                  (unsigned long long)r.threads_created, (unsigned long long)r.threads_exited,
                  (unsigned long long)r.files_opened, (unsigned long long)r.nv2a_kicks,
                  (unsigned long long)r.mmio_faults, (unsigned long long)r.mmio_direct, (unsigned long long)r.usb_accesses,
                  (unsigned long long)r.icall_misses,
                  (unsigned long long)r.untranslated, (unsigned long long)r.debug_prints,
                  (long long)(r.guest_ns / 1000000), (unsigned long long)r.console_alias,
                  (unsigned long long)r.console_stray);
    std::string s = b;
    if (!r.nv2a.empty()) s += "\n" + r.nv2a.substr(0, r.nv2a.size() - 1);
    if (!r.usb.empty()) s += "\n" + r.usb;
    if (!r.perf.empty()) s += "\n" + r.perf;
    if (!r.game_speed.empty()) s += "\ngame_speed: " + r.game_speed;
    if (!r.window_start.empty()) s += "\nwindow_start: " + r.window_start + "\nwindow_end: " + r.window_end;
    s += "\nexports reached:";
    for (const auto& n : r.exports_reached) s += " " + n;
    return s;
}

// The sound library's I3DL2 listener call (ADR 0047, per-scene room reverb), as the public API declares it: stdcall
// (this, const listener block*, apply flags). Only reads: the twelve words of the block go to I3dl2ListenerBox.
bool i3dl2_listener_peek() {
    if (!g || !g->kernel) return false;
    uint32_t gpr[8];
    ngb_rt_gpr_get(gpr);
    const uint32_t esp = gpr[3];  // at the return address
    auto& mem = g->kernel->mem;
    if (!mem.valid(esp, 16)) return false;
    const uint32_t block = mem.rd32(esp + 8);
    if (!mem.valid(block, 4 * dev::kI3dl2ListenerWords)) return false;
    uint32_t w[dev::kI3dl2ListenerWords];
    for (unsigned i = 0; i < dev::kI3dl2ListenerWords; ++i) w[i] = mem.rd32(block + 4 * i);
    dev::I3dl2Params p;
    if (!dev::i3dl2_from_listener(w, &p)) return false;
    dev::I3dl2ListenerBox::get().post(p);
    return true;
}

}  // namespace ngb::boot

// hooks.json hook (`fallback: true`) for the title's copy of the sound library's I3DL2 listener call; which guest
// function that is stays in the local annotation set. Always returns 0: the lifted body runs unchanged.
extern "C" int ngb_apu_i3dl2_listener_hook(void) {
    ngb::boot::i3dl2_listener_peek();
    return 0;
}
