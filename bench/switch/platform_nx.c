/* Switch (libnx) platform layer for ngb-bench. Reads clocks back; NEVER sets them.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Clock read-back follows PERFORMANCE.md section 2.1: clkrst (8.0.0+) for CpuBus/GPU/EMC,
 * pcv on older firmware. Timing: armGetSystemTick (19.2 MHz) for wall time, svcGetInfo
 * ThreadTickCount for thread CPU time (13.0.0+, deprecated id before). */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <switch.h>

#include "bench.h"

static PlatformInfo g_pi;
static ClkrstSession s_cpu, s_gpu, s_emc;
static int have_clkrst, have_pcv;

void plat_init(void) {
  memset(&g_pi, 0, sizeof g_pi);
  snprintf(g_pi.platform, sizeof g_pi.platform, "nx");
  snprintf(g_pi.cpu_model, sizeof g_pi.cpu_model, "Tegra X1 Cortex-A57");
  if (hosversionAtLeast(8, 0, 0) && R_SUCCEEDED(clkrstInitialize())) {
    have_clkrst = R_SUCCEEDED(clkrstOpenSession(&s_cpu, PcvModuleId_CpuBus, 3)) &&
                  R_SUCCEEDED(clkrstOpenSession(&s_gpu, PcvModuleId_GPU, 3)) &&
                  R_SUCCEEDED(clkrstOpenSession(&s_emc, PcvModuleId_EMC, 3));
  } else if (R_SUCCEEDED(pcvInitialize())) {
    have_pcv = 1;
  }
}

void plat_shutdown(void) {
  if (have_clkrst) {
    clkrstCloseSession(&s_cpu);
    clkrstCloseSession(&s_gpu);
    clkrstCloseSession(&s_emc);
    clkrstExit();
  }
  if (have_pcv) pcvExit();
}

void plat_pin_thread(void) {
  /* Pin the benchmark thread to the core it starts on, for repeatable numbers. (In the game we
   * will not do this blindly: MW saw worse worst-case frames with an exclusive mask.) */
  u32 core = svcGetCurrentProcessorNumber();
  svcSetThreadCoreMask(CUR_THREAD_HANDLE, (s32)core, 1u << core);
}

uint64_t plat_wall_ns(void) { return armTicksToNs(armGetSystemTick()); }

uint64_t plat_thread_cpu_ns(void) {
  u64 t = 0;
  if (R_FAILED(svcGetInfo(&t, InfoType_ThreadTickCount, threadGetCurHandle(), UINT64_MAX)))
    if (R_FAILED(svcGetInfo(&t, InfoType_ThreadTickCountDeprecated, CUR_THREAD_HANDLE, UINT64_MAX)))
      return 0;
  return armTicksToNs(t);
}

int plat_current_core(void) { return (int)svcGetCurrentProcessorNumber(); }

void plat_readback(PlatformInfo *pi) {
  u32 cpu = 0, gpu = 0, emc = 0;
  if (have_clkrst) {
    clkrstGetClockRate(&s_cpu, &cpu);
    clkrstGetClockRate(&s_gpu, &gpu);
    clkrstGetClockRate(&s_emc, &emc);
  } else if (have_pcv) {
    pcvGetClockRate(PcvModule_CpuBus, &cpu);
    pcvGetClockRate(PcvModule_GPU, &gpu);
    pcvGetClockRate(PcvModule_EMC, &emc);
  }
  g_pi.cpu_hz = cpu;
  g_pi.gpu_hz = gpu;
  g_pi.emc_hz = emc;
  /* Stock: CPU 1020 MHz in every mode; GPU at most 768 MHz; EMC at most 1600 MHz. */
  g_pi.clock_ok = cpu == 1020000000u && gpu != 0 && gpu <= 768000000u && emc != 0 && emc <= 1600000000u;
  snprintf(g_pi.mode, sizeof g_pi.mode, "%s",
           appletGetOperationMode() == AppletOperationMode_Handheld ? "handheld" : "docked");
  g_pi.core = plat_current_core();
  *pi = g_pi;
}

void plat_progress(const char *msg) {
  printf("%s\n", msg);
  consoleUpdate(NULL);
}

uint64_t plat_tick_raw(void) { return armGetSystemTick(); }

void plat_yield(void) { svcSleepThread(YieldType_WithoutCoreMigration); }

void *plat_alloc_window(size_t ram, int *is_window) {
  /* No 4 GB reservation on Horizon yet (unverified whether a homebrew process can reserve it);
   * the kernels only use in-range addresses, so the window variant runs on a plain arena. */
  *is_window = 0;
  void *p = aligned_alloc(0x1000, ram);
  if (p) memset(p, 0, ram);
  return p;
}
