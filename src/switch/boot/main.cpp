// SPDX-License-Identifier: GPL-3.0-or-later
// Entry point of the game NRO (Makefile: APP=ngb-switch with NGB_GEN_DIR). Built only on the player's machine from
// their own lift; this source holds no game data. M4 (ADR 0023): boots the title from <root>/game/default.xbe and runs
// it until it ends or stops at the first unimplemented kernel service, then shows the report on the console.
#include <switch.h>

#include <cstdio>

#include "boot_runtime.h"
#include "ngb/version.h"

int main(int argc, char** argv) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    char version[64];
    ngb_version_string(version, sizeof version);
    std::printf("%s (game build)\n\n", version);

    std::printf("Booting...\n");
    consoleUpdate(NULL);
    char status[1024];
    ngb_boot_runtime_init(argc > 0 ? argv[0] : "", status, sizeof status);
    std::printf("%s\n\nPress + to exit.\n", status);

    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        consoleUpdate(NULL);
    }
    ngb_boot_runtime_exit();
    consoleExit(NULL);
    return 0;
}
