// SPDX-License-Identifier: GPL-3.0-or-later
// The lifted-code runtime that needs no generated header (ngb_rt.h explains the split and the kernel binding).
// Every symbol below is one the toolkit's generated headers declare `extern`; the behaviour is ours (ADR 0022).
// Stubs log once per site and never stop the program; the kernel shim stays fail-loud for unimplemented exports.
#include <chrono>
#include <cinttypes>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <cstdlib>
#if defined(__APPLE__) || defined(__linux__)
#include <execinfo.h>
#endif
#include <string>
#include <algorithm>
#include <unordered_map>
#include <utility>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

#include "../kshim/binding.hpp"
#include "../kshim/kernel.hpp"
#include "ngb_perf.h"
#include "../platform/prof_hooks.hpp"
#include "ngb_rt.h"

using ngb::kshim::Kernel;

#if defined(NGB_PERF) && NGB_PERF > 0
// Per-frame counters for gate G1 (ngb_perf.h). Only in local perf builds.
extern "C" {
ngb_perf_counters ngb_perf = {};
uint64_t ngb_perf_now_ns(void) {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
extern ptrdiff_t g_xbox_mem_offset;
ptrdiff_t ngb_perf_mem_off(void) {
    ++ngb_perf.mem_lifted;
    return g_xbox_mem_offset;
}
}
#endif

extern "C" {

// ---- globals the generated code reads ----
ptrdiff_t g_xbox_mem_offset = 0;   // host address of guest VA 0 (set by ngb_rt_attach_kernel)
uint32_t g_xbox_code_lo = 0;        // title code range; 0/0 = not loaded, which the lifter treats as allow-all
uint32_t g_xbox_code_hi = 0;
int g_force_return = 0;             // the lifter's --force-return switch: off
volatile uint32_t g_icall_trace[16];  // ring of recent indirect-call targets (crash forensics)
volatile uint32_t g_icall_trace_idx = 0;
volatile uint64_t g_icall_count = 0;
uint32_t g_recomp_capture_va = 0;   // differential capture: not supported, so never armed

void (*ngb_rt_spin_hook)(uint32_t) = nullptr;
void (*ngb_rt_log_sink)(const char*) = nullptr;
uint32_t* (*ngb_rt_esp_slot)(void) = nullptr;
void (*ngb_rt_kernel_hook)(uint32_t, const ngb_rt_kregs*, const ngb_rt_kregs*) = nullptr;

void ngb_rt_regs_snapshot(uint32_t out[4]);  // rt_gen_bridge.c

}  // extern "C"

namespace {

ngb::kshim::Kernel* g_kernel = nullptr;
std::mutex g_mu;
ngb_rt_stats g_stats{};
// Guest hot-path counters, outside g_stats and without g_mu: one host thread runs guest code at a time (fibers, ADR
// 0017/0023), so plain increments. Kernel calls were 2 lock round trips each (here and the boot's per-call hook);
// gameplay makes 300-900 of them per frame (docs/perf/FRAME_BUDGET.md, "Gameplay"). Readers on other threads
// (watchdog summaries) may see a stale count, never a torn 64-bit one on the hosts and the Switch (aligned stores).
uint64_t g_entry_checkpoints = 0;
uint64_t g_kernel_calls = 0, g_kernel_unattached = 0, g_spin_pauses = 0;
uint64_t g_hits[ngb::kshim::kLastOrdinal + 1] = {};

// Log-once set: open addressing over (kind pointer hash, key); bounded so a flood cannot grow memory.
constexpr size_t kOnceSlots = 4096;
struct OnceSlot {
    uint64_t tag;
    bool used;
};
OnceSlot g_once[kOnceSlots];
size_t g_once_used = 0;
uint64_t g_once_dropped = 0;

void emit(const char* line) {
    if (ngb_rt_log_sink) {
        ngb_rt_log_sink(line);
        return;
    }
    std::fprintf(stderr, "%s\n", line);
    std::fflush(stderr);
}

uint64_t fnv(const char* s) {
    uint64_t h = 1469598103934665603ull;
    for (; *s; ++s) h = (h ^ static_cast<unsigned char>(*s)) * 1099511628211ull;
    return h;
}

std::string hex32(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08" PRIX32, v);
    return b;
}

uint8_t* guest_ptr(uint32_t va, uint32_t len) {
    if (g_kernel) return g_kernel->mem.ptr(va, len);
    return nullptr;
}

}  // namespace

extern "C" {

int ngb_rt_log_once(const char* kind, uint32_t key, const char* msg) {
    const uint64_t tag = (fnv(kind) * 31u) ^ (uint64_t(key) << 1) ^ 1u;  // never 0
    std::lock_guard<std::mutex> lk(g_mu);
    size_t i = static_cast<size_t>(tag % kOnceSlots);
    for (size_t n = 0; n < kOnceSlots; ++n, i = (i + 1) % kOnceSlots) {
        if (g_once[i].used && g_once[i].tag == tag) return 0;
        if (!g_once[i].used) {
            if (g_once_used >= kOnceSlots * 3 / 4) {
                ++g_once_dropped;
                return 0;
            }
            g_once[i] = {tag, true};
            ++g_once_used;
            std::string line = std::string("[ngb-rt] ") + kind + ": " + msg;
            emit(line.c_str());
            return 1;
        }
    }
    return 0;
}

void ngb_rt_get_stats(ngb_rt_stats* out) {
    std::lock_guard<std::mutex> lk(g_mu);
    *out = g_stats;
    out->entry_checkpoints = g_entry_checkpoints;
    out->kernel_calls = g_kernel_calls;
    out->kernel_unattached = g_kernel_unattached;
    out->spin_pauses = g_spin_pauses;
}

// ---- kernel binding ----
uint32_t ngb_rt_kernel_va(uint32_t ordinal) {
    if (ordinal < ngb::kshim::kFirstOrdinal || ordinal > ngb::kshim::kLastOrdinal) return 0;
    return NGB_RT_KERNEL_VA_BASE | ngb::kshim::fn_token(ordinal);
}

int ngb_rt_kernel_ordinal(uint32_t va, uint32_t* ordinal) {
    if ((va & 0xFF000000u) != NGB_RT_KERNEL_VA_BASE) return 0;
    uint32_t ord;
    if (!ngb::kshim::is_fn_token(va & 0x00FFFFFFu, ord)) return 0;
    *ordinal = ord;
    return 1;
}

// Self-profiler zone of a kernel call: blocking waits are told apart from the rest of the shim (docs/perf/PROFILER.md).
static ngb::prof::Guest kernel_zone(uint32_t ordinal) {
    static const std::vector<uint8_t> waits = [] {
        std::vector<uint8_t> v(ngb::kshim::kLastOrdinal + 1, 0);
        for (uint32_t o = 0; o <= ngb::kshim::kLastOrdinal; ++o) {
            const char* n = ngb::kshim::export_name(o);
            if (n && (!strncmp(n, "KeWait", 6) || !strncmp(n, "NtWaitFor", 9) || !strncmp(n, "KeDelayExecution", 16) ||
                      !strncmp(n, "NtYield", 7)))
                v[o] = 1;
        }
        return v;
    }();
    return ordinal < waits.size() && waits[ordinal] ? ngb::prof::kWaitObject : ngb::prof::kShim;
}

// Kernel fast path (Kernel::fast_call: uncontended critical sections), taken by the trampoline before it saves the
// register block: those calls cannot switch fibers or call back into guest code. Same counters and hook as the full
// call below. 0 = not taken (nothing changed). NGB_KSHIM_FAST=0 turns it off (A/B).
int ngb_rt_kernel_fast(uint32_t ordinal, ngb_rt_kregs* r) {
    static const bool on = [] {
        const char* e = std::getenv("NGB_KSHIM_FAST");
        return !(e && e[0] == '0');
    }();
    if (!on || !g_kernel) return 0;
    ngb::kshim::CpuRegs c;
    c.eax = r->eax;
    c.ecx = r->ecx;
    c.edx = r->edx;
    c.esp = r->esp;
    {
        ngb::prof::GuestScope zone(ngb::prof::kShim);
        if (!g_kernel->fast_call(ordinal, c)) return 0;
    }
    ++g_kernel_calls;
    if (ordinal <= ngb::kshim::kLastOrdinal) ++g_hits[ordinal];
    const ngb_rt_kregs in = *r;
    r->esp = c.esp;
    if (ngb_rt_kernel_hook) ngb_rt_kernel_hook(ordinal, &in, r);
    return 1;
}

void ngb_rt_kernel_call(uint32_t ordinal, ngb_rt_kregs* r) {
    ++g_kernel_calls;
    if (!g_kernel) ++g_kernel_unattached;
    if (ordinal <= ngb::kshim::kLastOrdinal) ++g_hits[ordinal];
    const ngb_rt_kregs in = *r;
    if (g_kernel) {
        ngb::kshim::CpuRegs c;
        c.eax = r->eax;
        c.ecx = r->ecx;
        c.edx = r->edx;
        c.esp = r->esp;
        uint32_t* slot = ngb_rt_esp_slot ? ngb_rt_esp_slot() : nullptr;
        const uint32_t prev = slot ? *slot : 0;
        if (slot) *slot = r->esp;
        {
            const ngb::prof::Guest kz = kernel_zone(ordinal);
            const std::int64_t wt0 = kz == ngb::prof::kWaitObject ? ngb::etrace::span_begin() : 0;
            ngb::prof::GuestScope zone(kz);
            g_kernel->call(ordinal, c);
            if (wt0) {   // RC12 event trace: a kernel wait returned (ordinal, NTSTATUS, how long it blocked)
                ngb::etrace::g_kernel_waits.fetch_add(1, std::memory_order_relaxed);
                ngb::etrace::span_end(ngb::etrace::kKernelWait, 0, wt0, ordinal, c.eax);
            }
        }
        if (slot) *slot = prev;
        r->eax = c.eax;
        r->ecx = c.ecx;
        r->edx = c.edx;
        r->esp = c.esp;
        if (ngb_rt_kernel_hook) ngb_rt_kernel_hook(ordinal, &in, r);
        return;
    }
    // No kernel attached (link tests, or a call before boot finished): answer and keep the stack balanced.
    const ngb::kshim::ExportInfo* e = ngb::kshim::find_export(ordinal);
    std::string msg = std::string("no kernel attached; xboxkrnl!") + ngb::kshim::export_name(ordinal) + " (ordinal " +
                      std::to_string(ordinal) + ") returns STATUS_NOT_IMPLEMENTED";
    ngb_rt_log_once("kernel", ordinal, msg.c_str());
    r->eax = 0xC0000002u;  // STATUS_NOT_IMPLEMENTED
    r->esp += 4 + ((e && e->cc != ngb::kshim::ExpCc::CDECL) ? e->argbytes : 0);
}

// ---- services the lifter calls directly ----
// INT 2D debug service; service 1 prints the ANSI_STRING {u16 Length, u16 MaximumLength, u32 Buffer} at arg_va.
void recomp_debug_service(uint32_t service, uint32_t arg_va) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        ++g_stats.debug_prints;
    }
    if (service == 1 && g_kernel) {
        const uint16_t len = g_kernel->mem.rd16(arg_va);
        const uint32_t buf = g_kernel->mem.rd32(arg_va + 4);
        std::string s = "[guest] ";
        if (const uint8_t* p = guest_ptr(buf, len)) s.append(reinterpret_cast<const char*>(p), len);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        emit(s.c_str());
        return;
    }
    std::string msg = "service " + std::to_string(service) + " ignored";
    ngb_rt_log_once("debug-service", service, msg.c_str());
}

}  // extern "C"

namespace {
// Strict mode for missed indirect calls (NGB_ICALL_STRICT=1, opt-in): the default skips the call with eax = 0, logs
// once and counts, which keeps a run going but lets a missing target pass as a silent wrong result. Strict mode
// aborts on the first miss with the target, the recent-target ring and a host backtrace, so CI and harness runs fail
// loudly instead. -1 = not read yet (the environment is read once, on the first miss or query).
int g_icall_strict = -1;

[[noreturn]] void icall_strict_abort(const char* what, uint32_t va) {
    std::string msg = std::string("NGB_ICALL_STRICT: ") + what + " " + hex32(va) + "; aborting (unset NGB_ICALL_STRICT"
                      " to log once and skip). Recent indirect-call targets, oldest first:";
    for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t t = g_icall_trace[(g_icall_trace_idx + i) & 15u];
        if (t) msg += " " + hex32(t);
    }
    emit(msg.c_str());
    std::fputs((msg + "\n").c_str(), stderr);  // also stderr when a log sink is installed
#if defined(__APPLE__) || defined(__linux__)
    void* frames[48];
    const int n = backtrace(frames, 48);
    std::fputs("NGB_ICALL_STRICT: host backtrace (lifted functions are sub_<VA>):\n", stderr);
    std::fflush(stderr);
    backtrace_symbols_fd(frames, n, 2);
#endif
    std::fflush(stderr);
    std::abort();
}
}  // namespace

extern "C" {

int ngb_rt_icall_strict(void) {
    if (g_icall_strict < 0) {
        const char* e = std::getenv("NGB_ICALL_STRICT");
        g_icall_strict = (e && *e && std::strcmp(e, "0") != 0) ? 1 : 0;
    }
    return g_icall_strict;
}

void ngb_rt_set_icall_strict(int mode) { g_icall_strict = mode < 0 ? -1 : (mode ? 1 : 0); }

}  // extern "C"

// ---- indirect-call target sets (ADR 0030 item d; tools/ngbtool/devirt.py, `ngb icall-sites`) ----
// Every indirect-call site the devirtualise stage saw carries NGB_ICALL_SITE(site, tag, target) (ngb_gen_prelude.h):
// site = the guest address of the call instruction (tag 0), or for an indirect tail jump the lifted function's guest
// address and the jump's ordinal in it (tag >= 1). With NGB_ICALL_SITES_OUT=<file> in the environment the runtime
// counts (site, tag, target) and writes the table at the end of the run; otherwise the hook is one predictable
// branch. The file names game code addresses: it is local, game-derived output (never commit it; the guard blocks it
// by name and header), and the runtime refuses a path inside a git work tree. One host thread runs guest code (ADR
// 0009 B4), so no lock on the hot path.
namespace {
struct IcallKey {
    uint64_t site_tag;
    uint32_t target;
    bool operator==(const IcallKey& o) const { return site_tag == o.site_tag && target == o.target; }
};
struct IcallKeyHash {
    size_t operator()(const IcallKey& k) const {
        return static_cast<size_t>((k.site_tag * 0x9E3779B97F4A7C15ull) ^ (k.target * 0xC2B2AE3D27D4EB4Full));
    }
};
struct IcallRec {
    uint64_t count = 0;
    uint32_t flags = 0;  // bit 0: the target was in the title's code range (RECOMP_ICALL_IS_CODE) every time
};
std::unordered_map<IcallKey, IcallRec, IcallKeyHash>* g_icall_sites = nullptr;
std::string g_icall_sites_path;

bool inside_git_worktree(const std::string& path) {
    std::string d = path;
    for (;;) {
        const size_t slash = d.find_last_of('/');
        if (slash == std::string::npos) return false;
        d.erase(slash);
        struct stat st {};
        if (::stat(((d.empty() ? std::string("/") : d) + "/.git").c_str(), &st) == 0) return true;
        if (d.empty()) return false;
    }
}

int icall_recording_init() {
    const char* p = std::getenv("NGB_ICALL_SITES_OUT");
    if (!p || !*p) return 0;
    std::string path = p;
    if (path[0] != '/') {
        char cwd[4096];
        if (!::getcwd(cwd, sizeof cwd)) return 0;
        path = std::string(cwd) + "/" + path;
    }
    if (inside_git_worktree(path)) {
        std::fprintf(stderr, "NGB_ICALL_SITES_OUT: refusing %s: it is inside a git work tree; the file names game "
                     "code addresses and must stay outside any repository (e.g. under ~/ngb-local)\n", path.c_str());
        return 0;
    }
    g_icall_sites_path = path;
    g_icall_sites = new std::unordered_map<IcallKey, IcallRec, IcallKeyHash>();
    g_icall_sites->reserve(8192);
    std::atexit([] { ngb_rt_icall_sites_flush(); });
    return 1;
}
}  // namespace

extern "C" {

int ngb_rt_icall_recording = icall_recording_init();

void ngb_rt_icall_record(uint32_t site, uint32_t tag, uint32_t target) {
    if (!g_icall_sites) return;
    IcallRec& r = (*g_icall_sites)[IcallKey{(uint64_t(site) << 32) | tag, target}];
    const bool code = target >= 0xFE000000u || g_xbox_code_hi == 0u || (target >= g_xbox_code_lo && target < g_xbox_code_hi);
    r.flags = r.count == 0 ? (code ? 1u : 0u) : (r.flags & (code ? 1u : 0u));
    ++r.count;
}

int ngb_rt_icall_sites_flush(void) {
    if (!g_icall_sites || g_icall_sites_path.empty()) return -1;
    std::vector<std::pair<IcallKey, IcallRec>> rows(g_icall_sites->begin(), g_icall_sites->end());
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        return a.first.site_tag != b.first.site_tag ? a.first.site_tag < b.first.site_tag
                                                    : a.first.target < b.first.target;
    });
    const std::string tmp = g_icall_sites_path + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "w");
    if (!f) return -1;
    std::fprintf(f, "# ngb-icall-sites 1\n# Recorded by the ngb-switch runtime from your own run; names game code "
                 "addresses. Local only: never commit or share.\n# site tag target count flags\n");
    for (const auto& r : rows)
        std::fprintf(f, "%08x %u %08x %llu %u\n", unsigned(r.first.site_tag >> 32), unsigned(r.first.site_tag & 0xFFFFFFFFu),
                     r.first.target, (unsigned long long)r.second.count, r.second.flags);
    const bool ok = std::fclose(f) == 0;
    if (!ok || std::rename(tmp.c_str(), g_icall_sites_path.c_str()) != 0) return -1;
    return static_cast<int>(rows.size());
}

void ngb_rt_icall_sites_reset(const char* path) {
    delete g_icall_sites;
    g_icall_sites = nullptr;
    g_icall_sites_path.clear();
    ngb_rt_icall_recording = 0;
    if (path && *path) {
        g_icall_sites_path = path;
        g_icall_sites = new std::unordered_map<IcallKey, IcallRec, IcallKeyHash>();
        ngb_rt_icall_recording = 1;
    }
}

void recomp_icall_fail_log(uint32_t va) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        ++g_stats.icall_fail;
    }
    uint32_t r[4];
    ngb_rt_regs_snapshot(r);
    std::string msg = "no translated function at " + hex32(va) + " (esp " + hex32(r[3]) +
                      "); call skipped, eax = 0. Feed the address to annotations/<id>/icall_targets.json";
    ngb_rt_log_once("icall-miss", va, msg.c_str());
    if (ngb_rt_icall_strict()) icall_strict_abort("no translated function at", va);
}

void recomp_icall_not_code_log(uint32_t va) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        ++g_stats.icall_not_code;
    }
    std::string msg = "indirect call to " + hex32(va) + " outside the title's code range; skipped";
    const int first = ngb_rt_log_once("icall-not-code", va, msg.c_str());
#if defined(__APPLE__) || defined(__linux__)
    if (first && std::getenv("NGB_ICALL_BACKTRACE")) {
        // Local triage: the host call chain (lifted functions are named sub_<VA>) of the first miss per target.
        uint32_t r[8];
        ngb_rt_gpr_get(r);
        char rb[128];
        std::snprintf(rb, sizeof rb, "regs %08x %08x %08x %08x %08x %08x %08x %08x", r[0], r[1], r[2], r[3], r[4], r[5],
                      r[6], r[7]);
        ngb_rt_log_once("icall-regs", va, rb);
        void* frames[32];
        const int n = backtrace(frames, 32);
        char** names = backtrace_symbols(frames, n);
        for (int i = 1; names && i < n && i < 16; ++i) ngb_rt_log_once("icall-bt", static_cast<uint32_t>(i), names[i]);
        std::free(names);
    }
#else
    (void)first;
#endif
    if (ngb_rt_icall_strict()) icall_strict_abort("indirect call outside the title's code range to", va);
}

void recomp_unimpl(const char* text, uint32_t va) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        ++g_stats.unimpl;
    }
    std::string msg = "untranslated instruction reached at " + hex32(va) + " (" + (text ? text : "?") + "); no-op";
    ngb_rt_log_once("unimpl", va, msg.c_str());
}

namespace {
void (*g_entry_hook)(uint32_t) = nullptr;
int32_t g_entry_every = 1;
constexpr int32_t kEntryDisarmed = INT32_MAX;  // about 2^31 entries before a disarmed slow call; it just reloads
}  // namespace

// Entries left before the next checkpoint (ngb_gen_prelude.h decrements it inline in every lifted function). Plain:
// one guest CPU at a time (one host thread runs guest code), and no TLS on the hot path (ADR 0009 B4).
int32_t ngb_rt_entry_left = kEntryDisarmed;

void ngb_rt_set_entry_hook(void (*hook)(uint32_t), uint32_t every) {
    g_entry_hook = hook;
    g_entry_every = every ? static_cast<int32_t>(every < uint32_t(kEntryDisarmed) ? every : uint32_t(kEntryDisarmed)) : 1;
    ngb_rt_entry_left = hook ? g_entry_every : kEntryDisarmed;
    g_recomp_capture_va = hook ? 1u : 0u;  // arms the toolkit's own macro (builds without the prelude); no capture
}

// The checkpoint itself: reached once every `every` entries (from the prelude's inline countdown, or through
// recomp_capture_entry from the toolkit's macro). The hook may switch guest threads: the caller's registers are kept
// on this host stack around it.
void ngb_rt_entry_slow(uint32_t va) {
    if (!g_entry_hook) {
        ngb_rt_entry_left = kEntryDisarmed;
        return;
    }
    ngb_rt_entry_left = g_entry_every;
    ++g_entry_checkpoints;  // plain: one guest CPU at a time (no lock on the guest hot path)
    alignas(16) unsigned char saved[1024];
    if (ngb_rt_regs_size() > sizeof saved) return;
    ngb_rt_regs_save(saved);
    NGB_PERF_MODE_SAVE(perf_mode, NGB_PERF_RUNTIME);
    g_entry_hook(va);
    NGB_PERF_MODE_RESTORE(perf_mode);
    ngb_rt_regs_load(saved);
}

// Function entries passed so far while armed (checkpoints times the interval, plus the current interval's share):
// the movie kernels' differential mode compares the lifted path's entries with what a kernel charges (ngb_mv.cpp).
uint64_t ngb_rt_entry_count(void) {
    return g_entry_checkpoints * uint64_t(g_entry_every) + uint64_t(int64_t(g_entry_every) - ngb_rt_entry_left);
}

// Reached from the toolkit's RECOMP_ENTRY while armed (a lift compiled without ngb_gen_prelude.h): same countdown.
int recomp_capture_entry(uint32_t va) {
    if (--ngb_rt_entry_left <= 0) ngb_rt_entry_slow(va);
    return 0;  // always run the function
}

void recomp_spin_pause(uint32_t loop_va) {
    ++g_spin_pauses;
    if (!ngb_rt_spin_hook) return;
    // The hook may switch guest threads: keep this thread's registers on its own host stack (ADR 0023).
    alignas(16) unsigned char saved[1024];
    if (ngb_rt_regs_size() > sizeof saved) {
        ngb_rt_log_once("spin", 0, "register block larger than the save buffer; spin hook skipped");
        return;
    }
    ngb_rt_regs_save(saved);
    NGB_PERF_MODE_SAVE(perf_mode, NGB_PERF_RUNTIME);
    ngb_rt_spin_hook(loop_va);
    NGB_PERF_MODE_RESTORE(perf_mode);
    ngb_rt_regs_load(saved);
}

// Guest time source for RDTSC and the ACPI PM timer. The kernel's clocks (KeQueryPerformanceCounter, interrupt time)
// follow the scheduler's guest clock, which is simulated on the host (ADR 0014); reading the host clock here made the
// title see two clocks that disagree, and made runs depend on host speed and load (two identical harness runs
// diverged; docs/perf/FRAME_BUDGET.md, "Gameplay"). Default: the guest clock when a kernel is attached;
// NGB_HOST_TSC=1 (local A/B only) restores the host clock. Guest interrupt time is in 100 ns units.
static bool tsc_from_guest() {
    static const bool host = std::getenv("NGB_HOST_TSC") != nullptr;
    return !host && g_kernel;
}
static uint64_t host_ns_since_start() {
    using namespace std::chrono;
    static const steady_clock::time_point t0 = steady_clock::now();
    return static_cast<uint64_t>(duration_cast<nanoseconds>(steady_clock::now() - t0).count());
}
// The guest clock only moves at scheduler points (entry checkpoints, spin edges, kernel waits), so between two of them
// every read would return the same value: a polling loop with neither a lifted call nor a spin edge would never see
// time pass, and a rate computed from two reads would divide by zero. Each source therefore advances by at least one
// of its own ticks per read (strictly increasing, still deterministic); the guest clock takes over again as soon as it
// passes. Reset when a kernel is attached (a new boot starts its clock at 0). Plain: one host thread runs guest code.
static uint64_t g_tsc_last = 0, g_pm_last = 0;
static uint64_t advance(uint64_t& last, uint64_t t) {
    if (t <= last) t = last + 1;
    last = t;
    return t;
}

// RDTSC: the Xbox CPU clock, 733.33 MHz (xboxdevwiki "Xbox Hardware Specifications", unverified to the Hz).
uint64_t xbox_ReadTimeStampCounter(void) {
    if (tsc_from_guest()) {
        const uint64_t t = g_kernel->sched.interrupt_time();  // 100 ns units: 73.333 ticks each
        return advance(g_tsc_last, t / 3u * 220u + (t % 3u) * 220u / 3u);
    }
    return advance(g_tsc_last, host_ns_since_start() / 3u * 2200u / 1000u);  // 733.333 MHz = 2.2 ticks per 3 ns
}

// x86 port I/O. Only the ACPI PM timer (port 0x8008, 24 bit) is modelled, at the kernel shim's performance-counter
// rate (KernelConfig::perf_frequency, 3.375 MHz, one source: Cxbx-Reloaded; unverified), on the same clock as RDTSC.
// Everything else reads 0 and is logged once per port.
uint32_t xbox_PortIn(uint32_t port, int size) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        ++g_stats.port_in;
    }
    if (port == 0x8008u && size == 4) {
        const uint64_t ns = tsc_from_guest() ? g_kernel->sched.interrupt_time() * 100u : host_ns_since_start();
        return static_cast<uint32_t>(advance(g_pm_last, ns * 27u / 8000u)) & 0x00FFFFFFu;  // 3.375 MHz
    }
    std::string msg = "in " + hex32(port) + " (" + std::to_string(size) + " bytes) not modelled; reads 0";
    ngb_rt_log_once("port-in", port, msg.c_str());
    return 0;
}

void xbox_PortOut(uint32_t port, uint32_t value, int size) {
    {
        std::lock_guard<std::mutex> lk(g_mu);
        ++g_stats.port_out;
    }
    std::string msg = "out " + hex32(port) + " = " + hex32(value) + " (" + std::to_string(size) +
                      " bytes) not modelled; ignored";
    ngb_rt_log_once("port-out", port, msg.c_str());
}

}  // extern "C"

// Console memory layout (NGB_CONSOLE_MEM, ngb_gen_prelude.h): the out-of-line path of a guest access outside the
// window and the inline-folded alias (the alias's first 64 KiB, the kernel header page, the alias tail, strays).
// Kernel image page first (it lies inside the alias range), then the alias of RAM, then a window larger than the
// prelude's NGB_CONSOLE_WINDOW; anything else (a device the classifier did not route, an unmapped address) gets a
// scratch page and one log line per 64 KiB, so a stray access is visible and never reaches unrelated host memory.
namespace {
alignas(16) uint8_t g_console_kimage[ngb::kshim::kKernelImageSize + 16];
alignas(16) uint8_t g_console_scratch[0x2000];
}  // namespace

extern "C" {
uint64_t ngb_rt_console_alias = 0, ngb_rt_console_stray = 0;

uint8_t* ngb_rt_console_kernel_image() { return g_console_kimage; }

// NGB_CS_VERIFY=1 builds (ADR 0041 R5): a callee changed a callee-saved register whose reload after the call is
// trimmed by default. Counted and logged once per value pair; the reload still happens in this build.
uint64_t ngb_rt_cs_violations = 0;
void ngb_cs_violation(uint32_t had, uint32_t got) {
    ++ngb_rt_cs_violations;
    char msg[128];
    std::snprintf(msg, sizeof msg, "callee-saved register changed across a direct call: %s -> %s (violations %llu)",
                  hex32(had).c_str(), hex32(got).c_str(), (unsigned long long)ngb_rt_cs_violations);
    ngb_rt_log_once("cs-reload", had ^ got, msg);
}

// NGB_ELIDE_VERIFY=1 builds (ADR 0041 R3b): a register-based range check chose a different host address than the
// full check would have. Never expected (the fast path is exact by construction); stop with the site's operands.
void ngb_elide_fail(uint32_t reg, uint32_t disp) {
    std::fprintf(stderr, "[ngb] elided range check differs from the full check: reg=%s disp=%s\n", hex32(reg).c_str(),
                 hex32(disp).c_str());
    std::abort();
}

uint8_t* ngb_xslow(uint32_t va) {
    using ngb::kshim::kKernelAlias;
    using ngb::kshim::kKernelImage;
    using ngb::kshim::kKernelImageSize;
    if (va - kKernelImage < kKernelImageSize) return g_console_kimage + (va - kKernelImage);
    if (g_kernel) {
        ngb::kshim::GuestMemory& m = g_kernel->mem;
        if (va - kKernelAlias < m.ram()) {
            ++ngb_rt_console_alias;
            return m.host_base() + (va - kKernelAlias);
        }
        if (va < m.window()) return m.host_base() + va;
    }
    ++ngb_rt_console_stray;
    char msg[160];
    std::snprintf(msg, sizeof msg, "guest access at %s is outside the window and the RAM alias%s; served from a "
                  "scratch page", hex32(va).c_str(), (va - 0xFD000000u) < 0x02000000u ? " (device range)" : "");
    ngb_rt_log_once("console-mem", va >> 16, msg);
    std::memset(g_console_scratch, 0, 64);  // a read sees zeros (a write of up to 64 bytes lands here)
    return g_console_scratch + 16;
}
}  // extern "C"

void ngb_rt_attach_kernel(ngb::kshim::Kernel* k) {
    g_kernel = k;
    g_tsc_last = g_pm_last = 0;
    g_xbox_mem_offset = k ? reinterpret_cast<ptrdiff_t>(k->mem.host_base()) : 0;
}

ngb::kshim::Kernel* ngb_rt_kernel() { return g_kernel; }

extern "C" uint64_t ngb_rt_kernel_hits(uint32_t ordinal) {
    return ordinal <= ngb::kshim::kLastOrdinal ? g_hits[ordinal] : 0;  // plain: see g_hits
}

extern "C" void ngb_rt_set_code_range(uint32_t lo, uint32_t hi) {
    g_xbox_code_lo = lo;
    g_xbox_code_hi = hi;
}

int ngb_rt_bind_kernel_imports(uint32_t thunk_va) {
    if (!g_kernel) return -1;
    auto ords = ngb::kshim::read_thunk_table(g_kernel->mem, thunk_va);
    auto t = ngb::kshim::bind_imports(ords, thunk_va, g_kernel);
    for (const auto& p : t.problems) ngb_rt_log_once("bind", static_cast<uint32_t>(fnv(p.c_str())), p.c_str());
    if (!t.ok()) return -1;
    int n = 0;
    for (const auto& b : t.entries) {
        const bool fn = b.info && b.info->kind == ngb::kshim::ExpKind::FN;
        g_kernel->mem.wr32(b.slot_va, fn ? ngb_rt_kernel_va(b.ordinal) : b.value);
        ++n;
    }
    return n;
}

// ---- classified MMIO (ngb_rt.h; ADR 0021 PERF-11) ----
// One host thread runs guest code (ADR 0017/0023), so the counter is plain. The callbacks are the device bus's
// (rt_boot.cpp): the same read()/write() the fault handler calls, so device behaviour is identical on both paths.
uint8_t ngb_mmio_page[1u << 20];
uint64_t ngb_rt_mmio_direct = 0;
namespace {
ngb_rt_mmio_read_fn g_mmio_rd = nullptr;
ngb_rt_mmio_write_fn g_mmio_wr = nullptr;
void* g_mmio_user = nullptr;
}  // namespace

extern "C" void ngb_rt_set_mmio(ngb_rt_mmio_read_fn rd, ngb_rt_mmio_write_fn wr, void* user) {
    g_mmio_rd = rd;
    g_mmio_wr = wr;
    g_mmio_user = user;
}

extern "C" void ngb_rt_mmio_map(uint32_t base, uint32_t size) {
    if (size == 0) return;
    const uint64_t last = (uint64_t(base) + size - 1) >> 12;
    for (uint64_t p = base >> 12; p <= last && p < (1u << 20); ++p) ngb_mmio_page[p] = 1;
}

extern "C" void ngb_rt_mmio_unmap_all(void) { std::memset(ngb_mmio_page, 0, sizeof ngb_mmio_page); }

unsigned ngb_rt_mmio_depth = 0;
uint64_t ngb_rt_mmio_reg_uses = 0;
int ngb_rt_mmio_reg_use_fatal = 1;

extern "C" void ngb_rt_mmio_reg_use(const char* who) {
    ++ngb_rt_mmio_reg_uses;
    if (!ngb_rt_mmio_reg_use_fatal) return;
    std::fprintf(stderr, "ngb: %s touched the guest register block inside a device access; register promotion "
                         "(ADR 0030 item 5) assumes it never does. Rebuild with NGB_REGPROMOTE_MMIO_SYNC=all.\n", who);
    std::abort();
}

extern "C" int ngb_mmio_rd(uint32_t addr, unsigned size, uint64_t* value) {
    if (!g_mmio_rd) return 0;
    ++ngb_rt_mmio_depth;
    const int ok = g_mmio_rd(g_mmio_user, addr, size, value);
    --ngb_rt_mmio_depth;
    if (!ok) return 0;
    ++ngb_rt_mmio_direct;
    return 1;
}

extern "C" int ngb_mmio_wr(uint32_t addr, unsigned size, uint64_t value) {
    if (!g_mmio_wr) return 0;
    ++ngb_rt_mmio_depth;
    const int ok = g_mmio_wr(g_mmio_user, addr, size, value);
    --ngb_rt_mmio_depth;
    if (!ok) return 0;
    ++ngb_rt_mmio_direct;
    return 1;
}
