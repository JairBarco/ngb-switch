// SPDX-License-Identifier: GPL-3.0-or-later
// Native movie decoder kernels (ADR 0037): switches, guest memory, entry charges, statistics and the local
// differential mode (G2) every kernel hook shares. See ngb_mv.hpp.
#include "ngb_mv.hpp"

#include "kernel.hpp"
#include "ngb_rt.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifndef NGB_MOVIE_KERNELS
#define NGB_MOVIE_KERNELS 1
#endif
#ifndef NGB_HOT_HOOKS
#define NGB_HOT_HOOKS 1
#endif
#ifndef NGB_MV_INLINE_HOOKS
#define NGB_MV_INLINE_HOOKS 1
#endif

extern "C" ptrdiff_t g_xbox_mem_offset;

namespace ngb::mv {

Fast g_fast;

namespace {

constexpr const char* kNames[kKernelCount] = {"colour", "coeff_intra", "coeff_inter", "idct",
                                              "mc_intra", "mc_inter", "mc_bidir", "mc_hv", "mc_copy", "mc_h",
                                              "mc_v", "mb_intra", "mb_inter", "mb_recon_intra", "mb_fwd", "mb_bwd",
                                              "mb_bidir", "ftol"};
constexpr unsigned kFirstHot = kHkFtol;  // kernels from here on are the gameplay hooks (NGB_HOT_HOOKS)

constexpr unsigned kSeconds = 4096;  // guest seconds tracked for the "active" ranges in the statistics

struct Stats {
    uint8_t active[kSeconds / 8] = {};  // guest seconds with at least one call
    uint64_t calls = 0, done = 0, declined = 0;
    const char* why[4] = {};  // the first distinct decline reasons, and how often each came up
    uint64_t why_n[4] = {};
    uint64_t diff_calls = 0, diff_full = 0, diff_mem = 0, diff_regs = 0, diff_outside = 0, diff_entries = 0;
    uint64_t diff_preempted = 0;  // the lifted run reached a checkpoint: other guest threads' entries count too
    uint64_t diff_ext = 0;        // the rest of the register block (x87, SSE, MMX, frame bridges) differs: reported
};

struct Global {
    bool init = false;
    bool on[kKernelCount] = {};
    bool diff = false;
    bool stats = false;
    uint32_t full_every = 0;
    uint32_t window = 0, ram = 0;
    // Differential mode: inside the lifted run of an outer kernel's comparison, inner hooks decline (the outer
    // kernel is compared against the plain lifted code, and the comparison's buffers are not shared).
    unsigned lifted_depth = 0;
    Stats st[kKernelCount];
};
Global g;

bool list_has(const char* list, const char* name) {
    if (!list) return false;
    const size_t n = std::strlen(name);
    for (const char* p = list; *p;) {
        const char* e = std::strchr(p, ',');
        const size_t len = e ? size_t(e - p) : std::strlen(p);
        if (len == n && std::strncmp(p, name, n) == 0) return true;
        if (len == 3 && std::strncmp(p, "all", 3) == 0) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

void print_stats() {
    if (!g.stats && !g.diff) return;
    std::FILE* out = stdout;
    for (unsigned k = 0; k < kKernelCount; ++k) {
        const Stats& s = g.st[k];
        if (!s.calls) continue;
        std::fprintf(out, "[mv] %s: calls=%llu done=%llu declined=%llu", kNames[k], (unsigned long long)s.calls,
                     (unsigned long long)s.done, (unsigned long long)s.declined);
        std::fprintf(out, " active_guest_s=");
        bool first = true;
        for (unsigned t = 0; t < kSeconds; ++t) {
            if (!(s.active[t / 8] & (1u << (t % 8))) || (t && (s.active[(t - 1) / 8] & (1u << ((t - 1) % 8)))))
                continue;
            unsigned e = t;
            while (e + 1 < kSeconds && (s.active[(e + 1) / 8] & (1u << ((e + 1) % 8)))) ++e;
            std::fprintf(out, "%s%u-%u", first ? "" : ",", t, e + 1);
            first = false;
        }
        for (int w = 0; w < 4 && s.why[w]; ++w) std::fprintf(out, " declined_%s=%llu", s.why[w], (unsigned long long)s.why_n[w]);
        if (g.diff)
            std::fprintf(out, " diff: compared=%llu full_ram=%llu mem_mismatch=%llu reg_mismatch=%llu "
                                 "outside_mismatch=%llu entry_mismatch=%llu preempted=%llu other_regs=%llu",
                         (unsigned long long)s.diff_calls, (unsigned long long)s.diff_full,
                         (unsigned long long)s.diff_mem, (unsigned long long)s.diff_regs,
                         (unsigned long long)s.diff_outside, (unsigned long long)s.diff_entries,
                         (unsigned long long)s.diff_preempted, (unsigned long long)s.diff_ext);
        std::fputc('\n', out);
    }
    std::fflush(out);
}

void init_slow() {
    g.init = true;
    const char* all = std::getenv("NGB_MOVIE_KERNELS");
    const bool off_all = !NGB_MOVIE_KERNELS || (all && (std::strcmp(all, "off") == 0 || std::strcmp(all, "0") == 0));
    const char* hot = std::getenv("NGB_HOT_HOOKS");
    const bool off_hot = !NGB_HOT_HOOKS || (hot && (std::strcmp(hot, "off") == 0 || std::strcmp(hot, "0") == 0));
    const char* off = std::getenv("NGB_MV_OFF");
    for (unsigned k = 0; k < kKernelCount; ++k) {
        const bool is_hot = k >= kFirstHot;
        const bool group = (std::strncmp(kNames[k], "coeff_", 6) == 0 && list_has(off, "coeff")) ||
                           (std::strncmp(kNames[k], "mc_", 3) == 0 && list_has(off, "mc")) ||
                           (std::strncmp(kNames[k], "mb_", 3) == 0 && list_has(off, "mb")) ||
                           (is_hot && list_has(off, "hot"));
        g.on[k] = !(is_hot ? off_hot : off_all) && !group && !list_has(off, kNames[k]);
    }
    const char* d = std::getenv("NGB_MV_DIFF");
    g.diff = d && *d && *d != '0';
    const char* f = std::getenv("NGB_MV_DIFF_FULL");
    g.full_every = f ? uint32_t(std::strtoul(f, nullptr, 10)) : 0;
    const char* s = std::getenv("NGB_MV_STATS");
    g.stats = s && *s && *s != '0';
    std::atexit(print_stats);  // hosts that exit normally; the boot harness calls report() before _Exit
}

inline void init_once() {
    if (__builtin_expect(!g.init, 0)) init_slow();
}

inline uint32_t window() {
    if (__builtin_expect(!g.window, 0)) {
        kshim::Kernel* k = ngb_rt_kernel();
        g.window = k ? k->mem.window() : 0;
        g.ram = k ? k->mem.ram() : 0;
    }
    return g.window;
}

inline uint8_t* host(uint32_t va) { return reinterpret_cast<uint8_t*>(g_xbox_mem_offset) + va; }

// The differential mode's journal: old bytes of every range the kernel announced, in order.
struct Journal {
    struct Range {
        uint32_t va, len;
        size_t at;
    };
    std::vector<Range> ranges;
    std::vector<uint8_t> bytes;
    void save(uint32_t va, uint32_t len) {
        ranges.push_back({va, len, bytes.size()});
        bytes.insert(bytes.end(), host(va), host(va) + len);
    }
    void undo() {
        for (size_t i = ranges.size(); i-- > 0;) std::memcpy(host(ranges[i].va), &bytes[ranges[i].at], ranges[i].len);
    }
};

const ngb_hook_entry* find_hook(const char* symbol) {
    for (unsigned i = 0; i < ngb_hook_count; ++i)
        if (ngb_hook_table[i].symbol && std::strcmp(ngb_hook_table[i].symbol, symbol) == 0) return &ngb_hook_table[i];
    return nullptr;
}

int log_budget = 64;

}  // namespace

void report() {
    if (g.init) print_stats();
}

const char* kernel_name(Kernel k) { return k < kKernelCount ? kNames[k] : "?"; }

bool enabled(Kernel k) {
    init_once();
    return k < kKernelCount && g.on[k];
}

uint32_t hook_va(const char* symbol) {
    const ngb_hook_entry* h = find_hook(symbol);
    return h ? h->va : 0;
}

void Call::charge_slow(uint32_t entries) {
    for (uint32_t i = 0; i < entries; ++i)
        if (--ngb_rt_entry_left <= 0) ngb_rt_entry_slow(0);
}

void Call::save(uint32_t va, uint32_t len) {
    uint32_t off;
    if (canon(va, len, off)) static_cast<Journal*>(journal_)->save(off, len);
}

bool Call::no(const char* why) {
    Stats& s = g.st[kernel_];
    for (int w = 0; w < 4; ++w) {
        if (!s.why[w]) s.why[w] = why;
        if (s.why[w] == why || std::strcmp(s.why[w], why) == 0) {
            ++s.why_n[w];
            break;
        }
    }
    return false;
}

bool Call::data(const char* name, uint32_t& va) {
    // Kernels pass string literals: the pointer is the key (one guest thread runs guest code, ADR 0009 B4).
    static const char* keys[16];
    static uint32_t vals[16];
    static bool found[16];
    static unsigned n = 0;
    for (unsigned i = 0; i < n; ++i)
        if (keys[i] == name) {
            va = vals[i];
            return found[i];
        }
    uint32_t v = 0;
    const bool f = ngb_rt_data_va(name, &v) != 0;
    if (n < 16) {
        keys[n] = name;
        vals[n] = v;
        found[n] = f;
        ++n;
    }
    va = v;
    return f;
}

int run_slow(Kernel k, const char* symbol, bool (*fn)(Call&), int* reentry) {
    init_once();
    // -DNGB_MV_INLINE_HOOKS=0 (local A/B builds) keeps every call on this path, as before the inline path.
    if (NGB_MV_INLINE_HOOKS && !g_fast.ready && !g.diff && !g.stats && window()) {
        // From now on hooks take the inline path (ngb_mv.hpp): the registers in place when the block allows it.
        int stable = 0;
        uint32_t* regs = ngb_rt_gpr_block(&stable);
        if (regs && stable) {
            for (unsigned i = 0; i < kKernelCount; ++i) g_fast.on[i] = g.on[i];
            g_fast.base = host(0);
            g_fast.window = g.window;
            g_fast.ram = g.ram;
            g_fast.gpr = regs;
            g_fast.ready = true;
        }
    }
    if (*reentry || !g.on[k] || g.lifted_depth) return 0;
    Stats& st = g.st[k];
    ++st.calls;
    if (kshim::Kernel* kp = (g.stats || g.diff) ? ngb_rt_kernel() : nullptr) {
        const uint64_t t = kp->sched.interrupt_time() / 10000000u;
        if (t < kSeconds) st.active[t / 8] |= uint8_t(1u << (t % 8));
    }
    Call c;
    c.kernel_ = k;
    c.base_ = host(0);
    c.window_ = window();
    c.ram_ = g.ram;
    ngb_rt_gpr_get(c.gpr);
    if (!g.diff) {
        if (!fn(c)) {
            ++st.declined;
            return 0;
        }
        ngb_rt_gpr_set(c.gpr);
        ++st.done;
        return 1;
    }

    // ---- differential (G2): kernel, undo, lifted on the same state, compare. The lifted results stay. ----
    const ngb_hook_entry* h = find_hook(symbol);
    if (!h || !h->fn) return 0;
    alignas(16) static unsigned char regs0[1024];
    if (ngb_rt_regs_size() > sizeof regs0) return 0;
    ngb_rt_regs_save(regs0);
    const uint32_t esp0 = c.gpr[Call::ESP];
    const uint32_t win = window();
    const bool full = g.full_every && (st.diff_calls < 4 || st.diff_calls % g.full_every == 0);
    static std::vector<uint8_t> ram0, ramk;
    if (full) ram0.assign(host(0), host(0) + win);
    Journal j;
    c.diff_ = true;
    c.journal_ = &j;
    const bool ok = fn(c);
    uint32_t gk[8];
    std::memcpy(gk, c.gpr, sizeof gk);
    std::vector<uint8_t> kbytes;
    if (ok) {
        for (const auto& r : j.ranges) kbytes.insert(kbytes.end(), host(r.va), host(r.va) + r.len);
        if (full) ramk.assign(host(0), host(0) + win);
        j.undo();
        if (full) std::memcpy(host(0), ram0.data(), win);
    }
    // The whole register block the kernel leaves (its general registers over the block as the kernel left it: a
    // kernel may change the x87 state in place), for the report.
    alignas(16) static unsigned char regsk[1024], regsl[1024];
    const size_t rsz = ngb_rt_regs_size();
    if (ok) {
        ngb_rt_gpr_set(gk);
        ngb_rt_regs_save(regsk);
    }
    ngb_rt_regs_load(regs0);
    *reentry = 1;
    ++g.lifted_depth;
    ngb_rt_stats rs0, rs1;
    ngb_rt_get_stats(&rs0);
    const uint64_t e0 = ngb_rt_entry_count();
    h->fn();
    const uint64_t lifted_entries = ngb_rt_entry_count() - e0;
    ngb_rt_get_stats(&rs1);
    --g.lifted_depth;
    // A checkpoint inside the lifted run may switch guest threads, whose entries then count as well: such a call
    // is not an entry mismatch (counted apart; memory and registers are still compared).
    const bool preempted = rs1.entry_checkpoints != rs0.entry_checkpoints;
    *reentry = 0;
    if (!ok) {
        ++st.declined;
        return 1;
    }
    ++st.done;
    ++st.diff_calls;
    if (preempted) ++st.diff_preempted;
    if (c.entries_ != lifted_entries && !preempted) {
        ++st.diff_entries;
        if (log_budget > 0) {
            --log_budget;
            std::fprintf(stderr, "[mv-diff] %s call %llu: kernel charged %u entries, the lifted path passed %llu\n",
                         kNames[k], (unsigned long long)st.diff_calls, c.entries_, (unsigned long long)lifted_entries);
        }
    }
    uint32_t gl[8];
    ngb_rt_gpr_get(gl);
    ngb_rt_regs_save(regsl);
    if (std::memcmp(regsk, regsl, rsz) != 0) {
        // Reported apart (three lines per kernel): the eight general registers are the gate, the rest of the block
        // (frame bridges, x87, SSE, MMX) is informative.
        if (st.diff_ext++ < 3) {
            size_t o = 0;
            while (o < rsz && regsk[o] == regsl[o]) ++o;
            std::fprintf(stderr, "[mv-diff] %s call %llu: register block differs from byte %zu (kernel %02x, lifted %02x)\n",
                         kNames[k], (unsigned long long)st.diff_calls, o, regsk[o], regsl[o]);
        }
    }
    // Registers: all eight (the callers are compiled code, but the kernels match the scratch registers too).
    bool regs_bad = false;
    for (int i = 0; i < 8; ++i) regs_bad |= gl[i] != gk[i];
    if (regs_bad) {
        ++st.diff_regs;
        if (log_budget > 0) {
            --log_budget;
            std::fprintf(stderr, "[mv-diff] %s call %llu: registers differ (kernel/lifted):", kNames[k],
                         (unsigned long long)st.diff_calls);
            for (int i = 0; i < 8; ++i)
                if (gl[i] != gk[i]) std::fprintf(stderr, " r%d %08x/%08x", i, gk[i], gl[i]);
            std::fputc('\n', stderr);
        }
    }
    size_t at = 0;
    for (const auto& r : j.ranges) {
        if (std::memcmp(host(r.va), &kbytes[at], r.len) != 0) {
            ++st.diff_mem;
            if (log_budget > 0) {
                --log_budget;
                uint32_t o = 0;
                while (o < r.len && host(r.va)[o] == kbytes[at + o]) ++o;
                std::fprintf(stderr, "[mv-diff] %s call %llu: range of %u bytes differs from byte %u "
                                     "(kernel %02x, lifted %02x)\n",
                             kNames[k], (unsigned long long)st.diff_calls, r.len, o, kbytes[at + o], host(r.va)[o]);
            }
        }
        at += r.len;
    }
    if (full) {
        ++st.diff_full;
        // The lifted body's own stack frame below the entry esp is scratch (dead after the return): not compared.
        const uint32_t lo = esp0 > 0x1000 ? esp0 - 0x1000 : 0;
        for (uint32_t a = 0; a < win;) {
            uint32_t n = win - a < 0x10000 ? win - a : 0x10000;
            if (std::memcmp(host(a), &ramk[a], n) != 0) {
                for (uint32_t b = a; b < a + n; ++b) {
                    if (host(b)[0] == ramk[b] || (b >= lo && b < esp0)) continue;
                    ++st.diff_outside;
                    if (log_budget > 0) {
                        --log_budget;
                        std::fprintf(stderr, "[mv-diff] %s call %llu: RAM differs at window offset %08x "
                                             "(kernel %02x, lifted %02x; entry esp %08x)\n",
                                     kNames[k], (unsigned long long)st.diff_calls, b, ramk[b], host(b)[0], esp0);
                    }
                    break;  // one report per 64 KiB block
                }
            }
            a += n;
        }
    }
    return 1;
}

}  // namespace ngb::mv
