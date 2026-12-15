// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime bring-up for the game NRO, kept out of main.cpp because the kernel shim's NT names (INVALID_HANDLE and
// friends) collide with libnx macros from <switch.h>. M3 scope: construct the kernel shim and attach it to the
// lifted-code runtime; XBE load, thunk binding and entry are M4 (ADR 0022).
#include <cstdio>
#include <memory>

#include "boot_runtime.h"
#include "kernel.hpp"
#include "ngb_rt.h"
#include "sched_stub.hpp"
#include "vfs.hpp"

extern "C" {
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t va);  // generated dispatch (keeps every lifted function in the link)
}

namespace {
struct Runtime {
    ngb::kshim::KernelConfig cfg;
    ngb::kshim::MemVfs vfs;  // placeholder until the SD-card VFS backend lands (switch-platform-engineer)
    ngb::kshim::SchedStub sched;
    ngb::kshim::Kernel kernel{cfg, vfs, sched};
};
std::unique_ptr<Runtime> g_rt;
}  // namespace

int ngb_boot_runtime_init(char* status, size_t size) {
    g_rt.reset(new Runtime());
    ngb_rt_attach_kernel(&g_rt->kernel);
    // An address no title maps (the NULL guard): proves the dispatch is linked and callable.
    const bool hit = recomp_lookup(0x00001000u) != nullptr;
    std::snprintf(status, size, "Runtime linked: kernel shim window %u MB, dispatch probe %s.",
                  static_cast<unsigned>(g_rt->cfg.window >> 20), hit ? "unexpected hit" : "ok");
    return hit ? 1 : 0;
}

void ngb_boot_runtime_exit(void) {
    ngb_rt_attach_kernel(nullptr);
    g_rt.reset();
}
