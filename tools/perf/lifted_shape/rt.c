/* SPDX-License-Identifier: GPL-3.0-or-later
 * Runtime side of the ADR 0026 microbenchmark: defines the globals and times run_all(). */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
__thread regs_t g_regs;
uintptr_t g_xbox_mem_offset;
int32_t ngb_rt_entry_left = 64;
static unsigned long slow;
void ngb_rt_entry_slow(uint32_t va) { slow += va; ngb_rt_entry_left = 64; }
void run_all(void);
int main(int argc, char** argv) {
  static uint8_t mem[1 << 16]; g_xbox_mem_offset = (uintptr_t)mem; g_regs.esp = 0x1000;
  int reps = argc > 1 ? atoi(argv[1]) : 2000;
  struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
  for (int r = 0; r < reps; r++) run_all();
  clock_gettime(CLOCK_MONOTONIC, &b);
  printf("%.3f ms check=%u/%lu\n", (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6, g_regs.eax, slow);
  return 0;
}
