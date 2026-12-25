// SPDX-License-Identifier: GPL-3.0-or-later
// XAPI fibers for lifted code (see rt_fibers.hpp).
#include "rt_fibers.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>

#include "fiber.hpp"
#include "kernel.hpp"
#include "ngb_rt.h"

namespace ngb::rt {

namespace {

constexpr std::size_t kHostStack = 4u << 20;  // lifted frames are large (as the guest threads' host stacks)

struct GuestFiber {
    uint32_t record = 0;
    sched::Fiber* host = nullptr;  // save slot (adopted context) or a fiber of our own
    bool started = false;
    bool running = false;   // some guest thread is executing this context (or is suspended inside it)
    bool owns_stack = false;  // host is a fiber with a stack of its own (not an adopted context)
    uint32_t parked_e = 0;  // the frame address we stored at record +0xC when this context last switched away
};

// NGB_SCHED_FAST=1 (RC13 C5, off by default): fiber_of answers repeated records from a small direct-mapped cache of
// the map's entries instead of a map search (three per SwitchToFiber). The cache only holds pointers the map owns and
// is cleared whenever an entry leaves the map, so every lookup returns the same object as before.
bool fiber_cache_on() {
    static const bool on = [] { const char* e = std::getenv("NGB_SCHED_FAST"); return e && e[0] == '1' && !e[1]; }();
    return on;
}
constexpr unsigned kFiberCache = 16;

struct State {
    std::unique_ptr<sched::FiberBackend> backend;
    std::map<uint32_t, std::unique_ptr<GuestFiber>> fibers;  // by fiber record VA
    GuestFiber* cache[kFiberCache] = {};                      // NGB_SCHED_FAST: entries of `fibers`, by (record >> 4)
    uint32_t tls_index_va = 0;                               // 0 = not resolved yet
    bool disabled = false;
    FiberStats stats;
    // At exit, release every host fiber except one that may be the current stack (a running fiber of our own).
    ~State() {
        for (auto& kv : fibers) {
            GuestFiber& f = *kv.second;
            if (f.host && backend && !(f.running && f.owns_stack)) backend->destroy(f.host);
        }
    }
};

State& st() {
    static State s;
    return s;
}

void log_line(const std::string& m) {
    if (ngb_rt_log_sink) ngb_rt_log_sink(m.c_str());
    else std::fprintf(stderr, "%s\n", m.c_str());
}

std::string hex(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08X", v);
    return b;
}

GuestFiber& fiber_of(uint32_t record) {
    State& s = st();
    GuestFiber** slot = fiber_cache_on() ? &s.cache[(record >> 4) % kFiberCache] : nullptr;
    if (slot && *slot && (*slot)->record == record) return **slot;
    auto& p = s.fibers[record];
    if (!p) {
        p.reset(new GuestFiber);
        p->record = record;
    }
    if (slot) *slot = p.get();
    return *p;
}

// First run of a fiber CreateFiber built: pop the frame SwitchToFiber would pop (fs:[0], ebx, edi, esi, ebp, then
// `ret 4` to the start thunk) and continue there. The thunk calls the fiber routine and must never return.
void fiber_main(void* arg) {
    auto* f = static_cast<GuestFiber*>(arg);
    kshim::Kernel& k = *ngb_rt_kernel();
    const uint32_t fs = ngb_rt_fs_base();
    const uint32_t e = k.mem.rd32(f->record + 0xC);
    k.mem.wr32(fs, k.mem.rd32(e));
    uint32_t gpr[8] = {};
    gpr[4] = k.mem.rd32(e + 4);   // ebx
    gpr[6] = k.mem.rd32(e + 8);   // edi
    gpr[5] = k.mem.rd32(e + 12);  // esi
    gpr[7] = k.mem.rd32(e + 16);  // ebp
    const uint32_t start = k.mem.rd32(e + 20);
    gpr[3] = e + 20 + 8;          // after `ret 4`
    ++st().stats.started;
    ngb_rt_jump(start, gpr, fs);
    log_line("[fibers] fiber " + hex(f->record) + " returned from its start routine; parking it");
    for (;;) ngb_rt_kernel()->sched.yield();  // never resumed by the guest again
}

// Resolves the fiber TLS index variable from the hooked function's first instruction, `mov edx, [disp32]`
// (8B 15 disp32), as XAPI's SwitchToFiber starts on the harness; anything else disables the hook (loud).
bool resolve(kshim::Kernel& k) {
    State& s = st();
    if (s.tls_index_va) return true;
    if (s.disabled) return false;
    uint32_t va = 0;
    for (unsigned i = 0; i < ngb_hook_count; ++i)
        if (ngb_hook_table[i].symbol && std::strcmp(ngb_hook_table[i].symbol, "SwitchToFiber") == 0) va = ngb_hook_table[i].va;
    if (!va || !k.mem.valid(va, 6) || k.mem.rd8(va) != 0x8B || k.mem.rd8(va + 1) != 0x15) {
        s.disabled = true;
        log_line("[fibers] SwitchToFiber hook: no hook-table entry named SwitchToFiber, or it does not start with "
                 "mov edx, [disp32]; falling back to the lifted body (fibers will not work)");
        return false;
    }
    s.tls_index_va = k.mem.rd32(va + 2);
    s.backend = sched::make_backend(sched::BackendKind::Asm);
    if (!s.backend) {
        s.disabled = true;
        log_line("[fibers] no asm fiber backend on this host; falling back to the lifted body");
        return false;
    }
    return true;
}

// Destroys a context's host fiber (never the running one) and leaves the record unstarted.
void release(GuestFiber& f) {
    State& s = st();
    if (f.host && s.backend) s.backend->destroy(f.host);
    if (f.owns_stack && s.stats.live) --s.stats.live;
    f.host = nullptr;
    f.started = false;
    f.owns_stack = false;
}

}  // namespace

FiberStats fiber_stats() { return st().stats; }

int fibers_stack_freed(uint32_t lo, uint32_t hi) {
    State& s = st();
    int n = 0;
    for (auto it = s.fibers.begin(); it != s.fibers.end();) {
        GuestFiber& f = *it->second;
        if (f.host && !f.running && f.parked_e >= lo && f.parked_e < hi) {
            release(f);
            ++s.stats.freed;
            ++n;
            it = s.fibers.erase(it);
            std::memset(s.cache, 0, sizeof s.cache);   // the cache never outlives a map entry
        } else {
            ++it;
        }
    }
    return n;
}

}  // namespace ngb::rt

using namespace ngb;

// hooks.json: {"symbol": "SwitchToFiber", "hook": "ngb_xapi_SwitchToFiber", "fallback": true}. Returns 1 when it
// performed the switch (the wrapper then returns to the caller), 0 to run the lifted body.
extern "C" int ngb_xapi_SwitchToFiber(void) {
    kshim::Kernel* kp = ngb_rt_kernel();
    if (!kp || !rt::resolve(*kp)) return 0;
    kshim::Kernel& k = *kp;
    rt::State& s = rt::st();
    uint32_t gpr[8];
    ngb_rt_gpr_get(gpr);
    const uint32_t esp = gpr[3], fs = ngb_rt_fs_base();
    const uint32_t target = k.mem.rd32(esp + 4);
    alignas(16) unsigned char saved[1024];
    if (ngb_rt_regs_size() > sizeof saved) return 0;  // before any guest-visible change: the lifted body runs clean

    // Guest-visible bookkeeping, as the lifted body does: push ebp, esi, edi, ebx, fs:[0]; current record +0xC =
    // esp; the thread's fiber data +8 (current fiber) = target.
    const uint32_t tls = k.mem.rd32(fs + 4), data = k.mem.rd32(tls + 4 * k.mem.rd32(s.tls_index_va));
    const uint32_t cur = k.mem.rd32(data + 8);
    const uint32_t e = esp - 20;
    k.mem.wr32(e, k.mem.rd32(fs));
    k.mem.wr32(e + 4, gpr[4]);
    k.mem.wr32(e + 8, gpr[6]);
    k.mem.wr32(e + 12, gpr[5]);
    k.mem.wr32(e + 16, gpr[7]);
    k.mem.wr32(cur + 0xC, e);
    k.mem.wr32(data + 8, target);
    rt::fiber_of(cur).parked_e = e;
    ++s.stats.switches;
    if (target == cur) {  // switching to yourself: the pops undo the pushes
        gpr[3] = esp + 8;
        ngb_rt_gpr_set(gpr);
        return 1;
    }

    rt::GuestFiber& c = rt::fiber_of(cur);
    if (!c.host) {
        // The running context (a guest thread's own stack) becomes this record's: the backend adopts it, no stack.
        c.host = s.backend->adopt();
        c.started = true;
        c.owns_stack = false;
        ++s.stats.adopted;
    }
    rt::GuestFiber& t = rt::fiber_of(target);
    if (t.started && !t.running && k.mem.rd32(target + 0xC) != t.parked_e) {
        // The record's saved frame is not the one we parked it with: the guest deleted that fiber and CreateFiber
        // built a new one at the same address. Drop the stale host context (never resumed) and start afresh.
        rt::release(t);
        ++s.stats.recycled;
    }
    if (!t.started) {
        t.host = s.backend->create(&rt::fiber_main, &t, rt::kHostStack);
        t.started = true;
        t.owns_stack = t.host != nullptr;
        if (t.owns_stack) ++s.stats.live;
    }
    if (!c.host || !t.host) {
        rt::log_line("[fibers] out of memory for a fiber host stack");
        return 0;
    }
    ngb_rt_regs_save(saved);
    c.running = false;
    t.running = true;
    s.backend->switch_to(c.host, t.host);
    // Someone switched back to `cur`: its frame on our stack is the one we pushed. Pop it and `ret 4`.
    ngb_rt_regs_load(saved);
    k.mem.wr32(fs, k.mem.rd32(e));
    gpr[3] = esp + 8;
    ngb_rt_gpr_set(gpr);
    return 1;
}
