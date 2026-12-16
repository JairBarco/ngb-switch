// SPDX-License-Identifier: GPL-3.0-or-later
// Runtime bring-up for the game NRO, kept out of main.cpp because the kernel shim's NT names (INVALID_HANDLE and
// friends) collide with libnx macros from <switch.h>. M4 (ADR 0023): the same boot sequence as the host harness
// (src/recomp_rt/rt_boot.cpp): XBE from <root>/game/default.xbe, D:\ = <root>/game on the SD card, kernel imports
// bound, entry point started as the first guest thread, run until it ends or hits the first unimplemented service.
// Horizon differences for now: no reserved 4 GiB guest space and no MMIO fault entry yet (open question MEM-1), so
// kernel-alias and MMIO accesses outside the RAM window are not caught.
#include <cstdio>
#include <string>

#include "boot_runtime.h"
#include "pause.hpp"
#include "path_map.hpp"
#include "rt_boot.hpp"

namespace {
std::string g_log_path;
ngb::overlay::PauseGate g_gate;   // the overlay's pause request; the glue's service point is the follow-up (F1)
}

int ngb_boot_runtime_init(const char* argv0, char* status, size_t size) {
    ngb::boot::BootOptions o;
    o.root = ngb::platform::root_from_argv0(argv0);
    o.xbe_path = o.root + "/game/default.xbe";
    o.time_limit_ns = 60'000'000'000ll;
    g_log_path = o.root + "/boot.log";
    static FILE* logf = nullptr;
    logf = std::fopen(g_log_path.c_str(), "w");
    o.log = [](const std::string& m) {
        if (logf) {
            std::fputs(m.c_str(), logf);
            std::fputc('\n', logf);
            std::fflush(logf);
        }
    };
    ngb::boot::BootReport r;
    const int rc = ngb::boot::run(o, r);
    std::snprintf(status, size, "%s\n(detailed log: %s)", ngb::boot::format_report(r).c_str(), g_log_path.c_str());
    return rc;
}

void ngb_boot_runtime_exit(void) {
    // The boot runtime stays in place (parked guest threads); the process exits after this.
}

void ngb_boot_pause(int paused) { g_gate.set_paused(paused != 0); }
int ngb_boot_parked(void) { return g_gate.parked() ? 1 : 0; }
unsigned long long ngb_boot_pause_parks(void) { return g_gate.parks(); }
