// SPDX-License-Identifier: GPL-3.0-or-later
#include "rt_boot.hpp"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>

#include "exports.hpp"
#include "guest_space.hpp"
#include "kernel.hpp"
#include "mmio_fault.hpp"
#include "ngb_rt.h"
#include "posix_fault_host.hpp"
#include "posix_vfs.hpp"
#include "sched_adapter.hpp"
#include "scheduler.hpp"
#include "xbe_image.hpp"
#include "xbox_devices.hpp"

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
    mem::GuestSpace space;
    kshim::KernelConfig cfg;
    kshim::PosixVfs vfs;
    std::unique_ptr<sched::Scheduler> sched;
    LiftedCalls calls;
    std::unique_ptr<glue::SchedAdapter> adapter;
    std::unique_ptr<kshim::Kernel> kernel;
    mem::MmioBus bus;
    dev::XboxDevices devices;
    std::unique_ptr<mem::ExceptionSlotPool> pool;
    mem::FaultLog fault_log;
    std::vector<uint8_t> xbe;
    BootReport* rep = nullptr;
    std::function<void(const std::string&)> log;
    bool stopping = false;
};

Runtime* g = nullptr;  // one boot per process

void on_kernel_call(uint32_t ordinal, const ngb_rt_kregs*, const ngb_rt_kregs*) {
    if (!g) return;
    BootReport& r = *g->rep;
    ++r.kernel_calls;
    if (ngb_rt_kernel_hits(ordinal) == 1) {
        r.exports_reached.push_back(kshim::export_name(ordinal));
        ++r.distinct_exports;
        g->log(std::string("[boot] first call: xboxkrnl!") + kshim::export_name(ordinal));
    }
}

// Busy-wait back edge in lifted code: give other guest threads (and simulated time) a chance.
void on_spin(uint32_t) {
    if (g && g->kernel) g->kernel->sched.delay(-1000, false);  // 100 us, relative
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

}  // namespace

int run(const BootOptions& opt, BootReport& rep) {
    rep = BootReport{};
    auto rt = new Runtime();  // deliberately leaked: stopped fibers may still reference it
    g = rt;
    rt->rep = &rep;
    rt->log = opt.log ? opt.log : [](const std::string& m) { std::fprintf(stderr, "%s\n", m.c_str()); };
    ngb_rt_log_sink = [](const char* l) { g->log(l); };

    // 1. Guest space, kernel, scheduler.
    rep.stage = "reserve";
    rt->cfg.window = opt.window;
    rt->cfg.roots.root = opt.root;
    if (mem::GuestSpace::supported() && rt->space.reserve(rt->cfg.window, rt->cfg.ram)) {
        rt->cfg.host_window = rt->space.base();
        rep.guest_space = true;
    } else {
        rt->log(std::string("[boot] no reserved 4 GiB guest space (") + rt->space.error() +
                "); out-of-window accesses are not caught");
    }
    rt->vfs.read_only_prefixes.push_back(opt.root + "/game");
    sched::Config sc = glue::SchedAdapter::configure(sched::Config());
    sc.default_stack = 4u << 20;  // host stack per guest thread: lifted frames are large
    sc.time_limit_ns = opt.time_limit_ns;
    rt->sched.reset(new sched::Scheduler(sc));
    rt->adapter.reset(new glue::SchedAdapter(*rt->sched, rt->calls));
    rt->kernel.reset(new kshim::Kernel(rt->cfg, rt->vfs, *rt->adapter));
    kshim::Kernel& k = *rt->kernel;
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
    if (!rt->adapter->attach(k)) {
        rt->log("[boot] scheduler glue failed to attach");
        return 1;
    }
    ngb_rt_attach_kernel(&k);
    ngb_rt_kernel_hook = on_kernel_call;
    ngb_rt_spin_hook = on_spin;

    // 2. Devices and the MMIO fault path.
    if (!rt->devices.attach(rt->bus)) rt->log("[boot] device bus attach failed");
    rt->devices.register_with(k.mm);
    if (opt.fault_handler && rep.guest_space && mem::posix::supported()) {
        rt->pool.reset(new mem::ExceptionSlotPool(8, 16 * 1024));
        mem::GuestWindow w;
        w.host_base = reinterpret_cast<uint64_t>(rt->space.base());
        if (!mem::posix::install(&rt->bus, w, rt->pool.get(), &rt->fault_log))
            rt->log("[boot] MMIO fault handler not installed");
    }

    // 3. XBE.
    rep.stage = "load";
    {
        std::ifstream f(opt.xbe_path, std::ios::binary);
        if (!f) {
            rt->log("[boot] cannot read the XBE");
            return 2;
        }
        rt->xbe.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    kshim::XbeInfo info;
    std::string err;
    if (!kshim::load_xbe(k, rt->xbe, info, err)) {
        rt->log("[boot] XBE load failed: " + err);
        return 3;
    }
    ngb_rt_set_code_range(info.code_lo, info.code_hi);
    rep.stage = "bind";
    rep.bound_slots = ngb_rt_bind_kernel_imports(info.thunk);
    if (rep.bound_slots < 0) {
        rt->log("[boot] kernel import binding failed");
        return 4;
    }

    // 4. Entry point as the first guest thread.
    rep.stage = "entry";
    uint32_t handle = 0;
    if (rt->adapter->start_thread(info.entry, 0, handle) != 0) {
        rt->log("[boot] could not start the entry thread");
        return 5;
    }
    rep.stage = "run";
    const sched::RunResult rr = rt->sched->run();
    rep.stage = "stopped";
    if (rep.end.empty()) rep.end = end_name(rr);
    const glue::GlueStats& gs = rt->adapter->stats();
    rep.threads_created = gs.threads_created;
    rep.threads_exited = gs.threads_exited;
    rep.files_opened = rt->vfs.opens();
    rep.nv2a_kicks = rt->devices.nv2a.stats().kicks;
    rep.mmio_faults = rt->fault_log.total();
    ngb_rt_stats st;
    ngb_rt_get_stats(&st);
    rep.icall_misses = st.icall_fail + st.icall_not_code;
    rep.untranslated = st.unimpl;
    rep.debug_prints = st.debug_prints;
    rep.guest_ns = rt->sched->now_ns();
    return 0;
}

std::string format_report(const BootReport& r) {
    char b[512];
    std::snprintf(b, sizeof b,
                  "stage=%s end=%s first_unimplemented=%s guest_space=%d bound_slots=%d kernel_calls=%llu "
                  "distinct_exports=%u threads=%llu/%llu exited files_opened=%llu nv2a_kicks=%llu mmio_faults=%llu "
                  "icall_misses=%llu untranslated=%llu debug_prints=%llu guest_ms=%lld",
                  r.stage.c_str(), r.end.c_str(), r.first_unimplemented.empty() ? "-" : r.first_unimplemented.c_str(),
                  r.guest_space ? 1 : 0, r.bound_slots, (unsigned long long)r.kernel_calls, r.distinct_exports,
                  (unsigned long long)r.threads_created, (unsigned long long)r.threads_exited,
                  (unsigned long long)r.files_opened, (unsigned long long)r.nv2a_kicks,
                  (unsigned long long)r.mmio_faults, (unsigned long long)r.icall_misses,
                  (unsigned long long)r.untranslated, (unsigned long long)r.debug_prints,
                  (long long)(r.guest_ns / 1000000));
    std::string s = b;
    s += "\nexports reached:";
    for (const auto& n : r.exports_reached) s += " " + n;
    return s;
}

}  // namespace ngb::boot
