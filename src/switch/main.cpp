// Hello-world homebrew: proves the toolchain, the NRO packaging and the CI. Contains no game data.
#include <switch.h>

#include <stdio.h>

#include "ngb/version.h"

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

    char version[64];
    ngb_version_string(version, sizeof version);
    printf("%s\n\nHello from the Switch.\nNo game data is bundled with this build.\n\nPress + to exit.\n", version);

    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
        consoleUpdate(NULL);
    }

    consoleExit(NULL);
    return 0;
}
