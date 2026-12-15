// SPDX-License-Identifier: GPL-3.0-or-later
// Shared fixture for the kshim <-> scheduler integration tests: the REAL scheduler (src/sched) behind the glue
// adapter (src/glue), the kernel shim over an in-memory VFS and the platform path mapper, and a table of synthetic
// "recompiled" guest functions (C++ lambdas at fake guest addresses). All synthetic: no game bytes.
// Every behavioural test runs once per fiber backend; NGB_SCHED_BACKENDS ("asm", "threads") narrows the set.
#pragma once
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "../platform/check.hpp"
#include "guest_seh.h"
#include "sched_adapter.hpp"

namespace gt {
using namespace ngb::kshim;
using ngb::glue::SchedAdapter;
using ngb::sched::BackendKind;
using ngb::sched::RunResult;
using ngb::sched::Scheduler;

inline std::vector<BackendKind> backends() {
    std::vector<BackendKind> out;
    const char* env = std::getenv("NGB_SCHED_BACKENDS");
    for (BackendKind k : {BackendKind::Asm, BackendKind::Threads}) {
        if (!ngb::sched::backend_available(k)) continue;
        if (env && !std::strstr(env, ngb::sched::to_string(k))) continue;
        out.push_back(k);
    }
    return out;
}

// 100 ns units, NT style.
constexpr int64_t ms100(int64_t ms) { return ms * 10000; }

// The recompiler's side of IGuestCalls, synthetic: guest VA -> C++ function.
struct GuestTable : ngb::glue::IGuestCalls {
    using Fn = std::function<uint32_t(ngb_guest_ctx&, const uint32_t*, uint32_t)>;
    std::map<uint32_t, Fn> fns;
    uint32_t next = 0x00011000;
    uint32_t bad_calls = 0, ctx_mismatch = 0;
    uint32_t add(Fn f) {
        const uint32_t va = next;
        next += 0x40;
        fns[va] = std::move(f);
        return va;
    }
    uint32_t call(ngb_guest_ctx& ctx, uint32_t routine, const uint32_t* args, uint32_t n) override {
        if (&ctx != ngb_guest_cur) ++ctx_mismatch;
        auto it = fns.find(routine);
        if (it == fns.end()) { ++bad_calls; return 0; }
        return it->second(ctx, args, n);
    }
};

inline KernelConfig small_config() {
    KernelConfig c;
    c.window = 16u << 20;
    c.ram = 8u << 20;
    c.roots.root = "sd";
    c.roots.title_id = "4E470001";
    return c;
}

inline ngb::sched::Config sched_config(BackendKind b, bool trace = true) {
    ngb::sched::Config c;
    c.backend = b;
    c.trace = trace;
    c.time_limit_ns = 60'000'000'000;  // a runaway test stops instead of hanging
    return SchedAdapter::configure(c);
}

struct Env {
    MemVfs vfs;
    GuestTable g;
    Scheduler s;
    SchedAdapter a;
    Kernel k;
    std::vector<std::string> fatals, errors;
    uint32_t scratch = 0, used = 0;
    static constexpr uint32_t kScratch = 0x40000;
    std::vector<std::string> log;

    explicit Env(BackendKind b, const ngb::sched::Config* cfg = nullptr)
        : s(cfg ? *cfg : sched_config(b)), a(s, g), k(small_config(), vfs, a) {
        k.diag.sink = [this](Sev sev, const std::string& m) { if (sev >= Sev::Error) errors.push_back(m); };
        k.diag.min_sev = Sev::Debug;
        k.diag.keep = 4096;
        k.diag.on_fatal = [this](const std::string& m) { fatals.push_back(m); };
        a.attach(k);
        scratch = k.mm.alloc_pages(kScratch, MemKind::System, prot::READWRITE, "test scratch");
    }
    ~Env() {
        a.detach();
        if (scratch) k.mm.free_pages(scratch, MemKind::System, "test scratch");
    }

    uint32_t buf(uint32_t size) {
        used = (used + 15) & ~15u;
        const uint32_t va = scratch + used;
        used += size;
        if (used > kScratch) { std::printf("test scratch exhausted\n"); std::abort(); }
        k.mem.fill(va, 0, size);
        return va;
    }
    uint32_t ansi(const std::string& s0) {
        const uint32_t b = buf(static_cast<uint32_t>(s0.size() + 1));
        k.mem.write(b, s0.data(), static_cast<uint32_t>(s0.size()));
        const uint32_t va = buf(8);
        k.mem.wr16(va, static_cast<uint16_t>(s0.size()));
        k.mem.wr16(va + 2, static_cast<uint16_t>(s0.size() + 1));
        k.mem.wr32(va + 4, b);
        return va;
    }
    uint32_t oa(const std::string& name) {
        const uint32_t va = buf(12);
        k.mem.wr32(va, 0);
        k.mem.wr32(va + 4, ansi(name));
        k.mem.wr32(va + 8, 0x40);  // OBJ_CASE_INSENSITIVE
        return va;
    }
    uint32_t i64(int64_t v) {  // a LARGE_INTEGER in guest memory
        const uint32_t va = buf(8);
        k.mem.wr64(va, static_cast<uint64_t>(v));
        return va;
    }
    // Nt object creation helpers: return the handle.
    uint32_t event(uint32_t type, uint32_t initial) {
        const uint32_t ph = buf(4);
        CHECK(k.NtCreateEvent(ph, 0, type, initial) == st::SUCCESS);
        return k.mem.rd32(ph);
    }
    uint32_t semaphore(int32_t initial, int32_t max) {
        const uint32_t ph = buf(4);
        CHECK(k.NtCreateSemaphore(ph, 0, initial, max) == st::SUCCESS);
        return k.mem.rd32(ph);
    }
    uint32_t mutant(bool owned) {
        const uint32_t ph = buf(4);
        CHECK(k.NtCreateMutant(ph, 0, owned ? 1 : 0) == st::SUCCESS);
        return k.mem.rd32(ph);
    }
    // PsCreateSystemThreadEx with StartRoutine = fn (no SystemRoutine), StartContext = ctx.
    uint32_t thread(uint32_t fn, uint32_t ctx = 0, bool suspended = false, uint32_t* tid = nullptr) {
        const uint32_t ph = buf(4), pt = buf(4);
        CHECK(k.PsCreateSystemThreadEx(ph, 0, 0x4000, 0, pt, fn, ctx, suspended ? 1 : 0, 0, 0) == st::SUCCESS);
        if (tid) *tid = k.mem.rd32(pt);
        return k.mem.rd32(ph);
    }
    uint32_t body(uint32_t handle) {
        Object* o = k.ob.from_handle(handle);
        return o ? o->body : 0;
    }
    // Runs `main` as the first guest thread (the title's entry point) and the scheduler until every thread exited.
    RunResult boot(GuestTable::Fn main) {
        uint32_t h = 0;
        const uint32_t va = g.add(std::move(main));
        CHECK(a.start_thread(va, 0, h) == st::SUCCESS);
        const RunResult r = s.run();
        CHECK(k.NtClose(h) == st::SUCCESS);
        return r;
    }
    bool saw_error(const std::string& needle) const {
        for (const auto& m : errors)
            if (m.find(needle) != std::string::npos) return true;
        return false;
    }
    void note(const std::string& m) { log.push_back(std::to_string(a.interrupt_time()) + " " + m); }
    std::string joined() const {
        std::string o;
        for (const auto& l : log) o += l + "\n";
        return o;
    }

    // Leak-free check of every table the glue and the shim keep: handles, objects, pool blocks, guest stacks
    // (threads and DPC context excluded: the DPC stack lives until detach), glue records, scheduler wait lists.
    struct Tables {
        size_t handles, objects, pool_blocks, stacks, glue_threads, timers, dpcs, wait_lists;
    };
    Tables tables() {
        Tables t{};
        t.handles = k.ob.handle_count();
        t.objects = k.ob.object_count();
        auto saved = k.diag.sink;
        size_t pool = 0, stacks = 0;
        k.diag.sink = [&](Sev, const std::string& m) {
            if (m.find("leak: pool block") != std::string::npos) ++pool;
            if (m.find("MmCreateKernelStack") != std::string::npos) ++stacks;
        };
        k.pool.report_leaks(Sev::Info);
        k.mm.report_leaks(Sev::Info);
        k.diag.sink = saved;
        t.pool_blocks = pool;
        t.stacks = stacks;
        t.glue_threads = a.live_threads();
        t.timers = a.live_timers();
        t.dpcs = a.queued_dpcs();
        t.wait_lists = a.wait_lists();
        return t;
    }
};

inline bool same_tables(const Env::Tables& x, const Env::Tables& y) {
    return x.handles == y.handles && x.objects == y.objects && x.pool_blocks == y.pool_blocks && x.stacks == y.stacks &&
           x.glue_threads == y.glue_threads && x.timers == y.timers && x.dpcs == y.dpcs && x.wait_lists == y.wait_lists;
}

inline void print_tables(const char* what, const Env::Tables& t) {
    std::printf("  %s: handles %zu objects %zu pool %zu stacks %zu threads %zu timers %zu dpcs %zu lists %zu\n", what,
                t.handles, t.objects, t.pool_blocks, t.stacks, t.glue_threads, t.timers, t.dpcs, t.wait_lists);
}

}  // namespace gt

#define FOR_EACH_BACKEND(b) for (ngb::sched::BackendKind b : gt::backends())
