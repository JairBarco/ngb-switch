// SPDX-License-Identifier: GPL-3.0-or-later
// Game NRO runtime bring-up (boot_runtime.cpp). No libnx or kernel-shim types cross this header.
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Boots the title (ADR 0023) and returns when the run ends; status gets the shareable report. 0 = entry reached.
// Blocks: the game NRO runs it on its own thread while the main thread presents (src/switch/boot/main.cpp).
int ngb_boot_runtime_init(const char* argv0, char* status, size_t size);
void ngb_boot_runtime_exit(void);

// Pause hook for the settings overlay (M6, ADR 0002 section 3). ngb_boot_pause(1) asks the guest to stop at its next
// service point, ngb_boot_pause(0) releases it; ngb_boot_parked() is 1 once the guest has really stopped. The gate is
// ngb::overlay::PauseGate; the scheduler/glue call site that parks the guest (PauseGate::service_point) is not wired
// yet (OVERLAY_MENU.md section 9, follow-up F1), so until then parked stays 0 and the overlay says "requested" only.
void ngb_boot_pause(int paused);
int ngb_boot_parked(void);
unsigned long long ngb_boot_pause_parks(void);

#ifdef __cplusplus
}
#endif
