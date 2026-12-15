// SPDX-License-Identifier: GPL-3.0-or-later
// Game NRO runtime bring-up (boot_runtime.cpp). No libnx or kernel-shim types cross this header.
#pragma once
#include <stddef.h>

int ngb_boot_runtime_init(char* status, size_t size);  // 0 on success; status gets a one-line summary
void ngb_boot_runtime_exit(void);
