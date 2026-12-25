// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-dkreplay (make APP=ngb-dkreplay NGB_DKSH_DIR=<dir>): replays frame captures on the deko3d backend on the console
// (RC13 deko3d plan, Phase 0 P5; compile-only until a console visit). Every <root>/captures/*.ngbcap (frames the Vulkan
// reference mode captured on this console; they hold game data and never leave the SD card) is replayed through
// sw::DkNvRenderer and its first flip judged against <capture>.ngbcap.ref.pam (or <capture>.ref.pam) beside it when there is one, by the same rule as
// the Mac's ngb-dk-replay (src/gfx/capture_check.hpp). Numbers only go to <root>/logs/dkreplay.log:
//   DKREPLAY open=ok|fail error="..." version=... build=...
//   DKREPLAY capture=<file> flips=N draws=N ref=pam|none read=ok|fail max_delta=N over=N result=PASS|FAIL
//   DKREPLAY result=PASS|FAIL captures=N passed=N fatal=0|1
// <root> is the folder of this NRO when it holds captures/, else sdmc:/switch/ngb-switch. Plus exits after the run.
#include <switch.h>

#include <sys/stat.h>

#include <cstdio>
#include <string>

#include "../dktest/dk_selftest.hpp"

namespace {

bool is_dir(const std::string& p) {
    struct stat sb;
    return stat(p.c_str(), &sb) == 0 && S_ISDIR(sb.st_mode);
}

std::string pick_root(int argc, char** argv) {
    if (argc > 0 && argv[0]) {
        std::string a = argv[0];
        const std::size_t slash = a.rfind('/');
        if (slash != std::string::npos && is_dir(a.substr(0, slash) + "/captures")) return a.substr(0, slash);
    }
    return "sdmc:/switch/ngb-switch";
}

}  // namespace

// The run itself is ngb::sw::dktest::run_replay (src/switch/dktest), which the game's Lab also calls.
int main(int argc, char** argv) {
    consoleInit(nullptr);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    const std::string root = pick_root(argc, argv);
    std::printf("DKREPLAY root=%s\n", root.c_str());
    ngb::sw::dktest::run_replay(root + "/captures", root + "/logs/dkreplay.log", root + "/ngb/combiner-pack-dk.bin",
                                [](const std::string& line) {
                                    std::printf("%s\n", line.c_str());
                                    consoleUpdate(nullptr);
                                });
    std::printf("Press + to exit.\n");
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        consoleUpdate(nullptr);
    }
    consoleExit(nullptr);
    return 0;
}
