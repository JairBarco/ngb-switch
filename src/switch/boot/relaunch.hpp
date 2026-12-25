// SPDX-License-Identifier: GPL-3.0-or-later
// Same-title relaunch of the game NRO (first boot on a fresh root): XAPI sets up the title's cache partition, writes
// the cache table to the config area and quick-reboots into the same title (HalReturnToFirmware with an empty launch
// path, KERNEL_SHIM.md section 6). One boot per process (rt_boot.cpp), so the NRO asks the homebrew loader to start
// it again (libnx envSetNextLoad) and exits. The count travels in argv and stops at kMaxRelaunch, as the host harness
// (tools/host-boot) does. Pure functions, no libnx: tests/boot/test_relaunch.cpp checks them on the host.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../../present/game_profile.hpp"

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

// What a finished guest run that asked for the first-boot restart does. Relaunch when the loader can chain (hbmenu
// envSetNextLoad). Otherwise (a forwarder, an emulator, the relaunch limit) it must never sit on the boot screen forever:
// show kSetupDoneMessage for kSetupDoneShowMs, then exit to the launcher. There is no in-process restart: the runtime
// boots one guest per process (rt_boot.cpp).
enum class RelaunchAction { None, Relaunch, ExitWithMessage };
constexpr const char* kSetupDoneMessage = ngb::profile::kSetupDoneMessage;   // game_profile.hpp
constexpr unsigned kSetupDoneShowMs = 6000;
// rc10 (founder rc9 boot-ui.log: the installed title ended its first start on "The game could not start"): the setup-finished
// exit is not a failure. The splash shows kSetupDoneMessage as its notice; no "could not start" heading and no BOOT_FAIL line.
inline bool splash_failed(bool run_failed, bool stage_failed, bool setup_done) { return !setup_done && (run_failed || stage_failed); }
inline RelaunchAction relaunch_action(bool restart_requested, bool can_relaunch) {
    if (!restart_requested) return RelaunchAction::None;
    return can_relaunch ? RelaunchAction::Relaunch : RelaunchAction::ExitWithMessage;
}

// The restart notice and the pending marker. Before chaining, the process shows kRelaunchMessage for kRelaunchShowMs (on the
// black boot screen too) and writes kRelaunchMarkerName in the app folder. The next process removes the marker when it was
// started with the relaunch argument (the chain worked). When it starts WITHOUT the argument and the marker is there, the
// loader dropped the chain (a launcher that ignores next-load, a manual start): RELAUNCH_CHAIN_FAILED, show the existing
// setup-finished message and exit; the marker is removed then, so starting the game again boots normally.
// The message is UTF-8: an em dash and an ellipsis (the overlay font has both).
constexpr const char kRelaunchMessage[] = "First-time setup complete \xE2\x80\x94 restarting\xE2\x80\xA6";
constexpr unsigned kRelaunchShowMs = 3000;
constexpr const char kRelaunchMarkerName[] = "relaunch-pending";
enum class StartCheck { Normal, ChainOk, ChainFailed };
inline StartCheck start_check(int relaunch_count, bool marker_exists) {
    if (!marker_exists) return StartCheck::Normal;
    return relaunch_count > 0 ? StartCheck::ChainOk : StartCheck::ChainFailed;
}
inline std::string relaunch_marker_path(const std::string& app_dir) { return app_dir + "/" + kRelaunchMarkerName; }
inline bool relaunch_marker_exists(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}
// The marker holds the count the chained start must carry; false when it cannot be written (the restart still happens).
inline bool write_relaunch_marker(const std::string& path, int next_count) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fprintf(f, "count=%d\n", next_count) > 0;
    return std::fclose(f) == 0 && ok;
}
inline void remove_relaunch_marker(const std::string& path) { std::remove(path.c_str()); }

// Whether the GPU-load meter (ioctl on /dev/nvhost-ctrl-gpu) stays off. Emulators without that ioctl end the whole process
// on it, so a failed first read cannot be probed. Off when the flag file `no-gpu-load` exists, or when the reported HOS
// major version is below 6: libnx reports 3.0.0 under an emulator with no firmware, and the game needs a newer console.
inline bool gpu_load_meter_off(bool flag_file, int hos_major) { return flag_file || hos_major < 6; }

}  // namespace ngb::boot
