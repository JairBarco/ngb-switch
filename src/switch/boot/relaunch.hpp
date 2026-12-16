// SPDX-License-Identifier: GPL-3.0-or-later
// Same-title relaunch of the game NRO (first boot on a fresh root): XAPI sets up the title's cache partition, writes
// the cache table to the config area and quick-reboots into the same title (HalReturnToFirmware with an empty launch
// path, KERNEL_SHIM.md section 6). One boot per process (rt_boot.cpp), so the NRO asks the homebrew loader to start
// it again (libnx envSetNextLoad) and exits. The count travels in argv and stops at kMaxRelaunch, as the host harness
// (tools/host-boot) does. Pure functions, no libnx: tests/boot/test_relaunch.cpp checks them on the host.
#pragma once
#include <cstdlib>
#include <cstring>
#include <string>

namespace ngb::boot {

constexpr int kMaxRelaunch = 3;
constexpr const char kRelaunchArg[] = "--ngb-relaunch=";

// The relaunch count from argv (0 when absent or malformed; clamped to kMaxRelaunch).
inline int relaunch_count(int argc, char** argv) {
    const size_t n = sizeof kRelaunchArg - 1;
    for (int i = 1; i < argc; ++i) {
        if (!argv[i] || std::strncmp(argv[i], kRelaunchArg, n) != 0) continue;
        const char* v = argv[i] + n;
        if (*v < '0' || *v > '9' || v[1] != '\0') return 0;
        const int c = *v - '0';
        return c > kMaxRelaunch ? kMaxRelaunch : c;
    }
    return 0;
}

// Whether a run that ended with a same-title relaunch request starts the NRO again.
inline bool should_relaunch(bool same_title_requested, int count) { return same_title_requested && count < kMaxRelaunch; }

// The argv string for envSetNextLoad: the NRO path (quoted; libnx splits on spaces outside quotes) then the next count.
// Empty when the path cannot be quoted (it holds a quote).
inline std::string next_load_argv(const std::string& nro_path, int count) {
    if (nro_path.empty() || nro_path.find('"') != std::string::npos) return std::string();
    return "\"" + nro_path + "\" " + kRelaunchArg + std::to_string(count + 1);
}

}  // namespace ngb::boot
