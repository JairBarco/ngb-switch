// SPDX-License-Identifier: GPL-3.0-or-later
// Game NRO runtime bring-up (boot_runtime.cpp). No libnx or kernel-shim types cross this header.
#pragma once
#include <stddef.h>

// Boots the title (ADR 0023) and returns when the run ends; status gets the shareable report. 0 = entry reached.
int ngb_boot_runtime_init(const char* argv0, char* status, size_t size);
void ngb_boot_runtime_exit(void);
