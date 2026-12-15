// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-diag probes. Every probe is READ-ONLY with respect to console state: no clock is ever set, no performance
// profile is requested (scripts/check-diag-readonly.sh greps for the forbidden calls). Compiled by ./Makefile only.
#pragma once
#include <stdint.h>

#include "diag_report.hpp"

namespace ngb::diag {

void probe_system(platform::DiagReport& r);   // firmware, applet type, operation + performance mode, hos version
void probe_clocks(platform::DiagReport& r);   // reads CPU/GPU/EMC clock rates (clkrst on 8.0.0+, pcv before)
void probe_cpu(platform::DiagReport& r);      // core mask/count, priority mask/range, tick frequency
void probe_memory(platform::DiagReport& r);   // svcGetInfo memory figures
// Is executable memory mapping possible (docs/architecture/PLATFORM_CODE.md). `before_exec(ctx)` is called right
// before the generated 2-instruction function runs so the caller can persist the report first (a crash there would
// otherwise lose it).
void probe_jit(platform::DiagReport& r, void (*before_exec)(void*), void* ctx);
// Fixed-length CPU spin, `repeats` runs of `iterations` each; fills r.spin. Returns false when the tick source failed.
bool run_spin(platform::DiagReport& r, uint64_t iterations, int repeats);

}  // namespace ngb::diag
