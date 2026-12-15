// SPDX-License-Identifier: GPL-3.0-or-later
// Entry point of the game NRO (Makefile: APP=ngb-switch with NGB_GEN_DIR). Built only on the player's machine from
// their own lift; this source holds no game data. M3 scope (ADR 0022): the lifted code, the lifted-code runtime and
// the kernel shim are linked and initialised; loading the XBE image into guest memory, binding its kernel thunks
// (ngb_rt_bind_kernel_imports) and running the entry point are M4 (boot) and not wired yet, which this screen says.
#include <switch.h>

#include <cstdio>

#include "boot_runtime.h"
#include "ngb/version.h"

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    char version[64];
    ngb_version_string(version, sizeof version);
    std::printf("%s (game build)\n\n", version);

    char status[160];
    ngb_boot_runtime_init(status, sizeof status);
    std::printf("%s\n", status);
    std::printf("Boot (M4) is not wired yet: XBE load, thunk binding and entry point come next.\n\nPress + to exit.\n");

    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        consoleUpdate(NULL);
    }
    ngb_boot_runtime_exit();
    consoleExit(NULL);
    return 0;
}
