// SPDX-License-Identifier: GPL-3.0-or-later
// The deko3d probe's console-only checks (RC13 D-render handoff gap 8): what the host stand-in cannot prove because
// it interprets the flags itself. Each check draws synthetic data only (tests/gfx/nv_streams.hpp scenes and a few
// hand-made triangles) through sw::DkNvRenderer and judges it on the console against the CPU reference
// (gfx::NvCpuRenderer, the goldens' renderer) or the CPU clock. One line per check, for the visit kit's parser:
//   DKPROBE check name=<winding|depth_tex|no_vb|ts_unit> ok=0|1 <key=value numbers>
// No libnx here: the clock is the caller's (the probe passes armGetSystemTick / svcSleepThread; the host stand-in test
// std::chrono), so the image checks also run on the stand-in (tests/pgraph/test_dk_shim.cpp).
#pragma once
#include <cstdint>
#include <cstdio>

namespace ngb::sw {
class DkNvRenderer;

struct ProbeClock {
    std::uint64_t (*now_ns)() = nullptr;
    void (*sleep_ns)(std::uint64_t) = nullptr;
};
struct ProbeChecks {
    bool winding = false, depth_tex = false, no_vb = false, ts_unit = false;
    bool all() const { return winding && depth_tex && no_vb && ts_unit; }
};

// Runs every check once (the renderer is open; its device is used for the timestamp check). Lines go to `log` (may be
// null).
ProbeChecks run_probe_checks(DkNvRenderer& dk, std::FILE* log, const ProbeClock& clock);

}  // namespace ngb::sw
