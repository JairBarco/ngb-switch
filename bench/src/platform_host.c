/* Host platform layer (macOS / Linux, arm64 or x86-64).
 * SPDX-License-Identifier: GPL-3.0-or-later */
#if defined(__linux__)
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#include <sys/sysctl.h>
#endif

#include "bench.h"

static PlatformInfo g_pi;

static void read_cpu_model(char *out, size_t n) {
  snprintf(out, n, "unknown");
#if defined(__APPLE__)
  size_t len = n;
  if (sysctlbyname("machdep.cpu.brand_string", out, &len, NULL, 0) != 0) snprintf(out, n, "apple");
#elif defined(__linux__)
  FILE *f = fopen("/proc/cpuinfo", "r");
  if (!f) return;
  char line[256];
  unsigned part = 0;
  while (fgets(line, sizeof line, f)) {
    if (strncmp(line, "model name", 10) == 0) {
      char *c = strchr(line, ':');
      if (c) { snprintf(out, n, "%s", c + 2); out[strcspn(out, "\n")] = 0; fclose(f); return; }
    }
    if (strncmp(line, "CPU part", 8) == 0) {
      char *c = strchr(line, ':');
      if (c) part = (unsigned)strtoul(c + 1, NULL, 0);
    }
  }
  fclose(f);
  const char *name = NULL;
  switch (part) {
    case 0xd07: name = "Cortex-A57"; break;
    case 0xd08: name = "Cortex-A72"; break;
    case 0xd0b: name = "Cortex-A76"; break;
    case 0xd0c: name = "Neoverse-N1"; break;
    case 0xd40: name = "Neoverse-V1"; break;
    case 0xd49: name = "Neoverse-N2"; break;
    case 0xd4f: name = "Neoverse-V2"; break;
    default: break;
  }
  if (name) snprintf(out, n, "%s", name);
  else if (part) snprintf(out, n, "arm-part-0x%x", part);
#endif
}

void plat_init(void) {
  memset(&g_pi, 0, sizeof g_pi);
#if defined(__APPLE__) && defined(__aarch64__)
  snprintf(g_pi.platform, sizeof g_pi.platform, "macos-arm64");
#elif defined(__APPLE__)
  snprintf(g_pi.platform, sizeof g_pi.platform, "macos-x86_64");
#elif defined(__linux__) && defined(__aarch64__)
  snprintf(g_pi.platform, sizeof g_pi.platform, "linux-aarch64");
#elif defined(__linux__)
  snprintf(g_pi.platform, sizeof g_pi.platform, "linux-x86_64");
#else
  snprintf(g_pi.platform, sizeof g_pi.platform, "host");
#endif
  read_cpu_model(g_pi.cpu_model, sizeof g_pi.cpu_model);
  snprintf(g_pi.mode, sizeof g_pi.mode, "na");
  g_pi.clock_ok = 1; /* host clocks are not stock-checked; results are proxy-only */
  g_pi.core = -1;
}

void plat_pin_thread(void) {
#if defined(__APPLE__)
  /* macOS cannot pin to a core. The highest QoS class keeps the thread on performance cores. */
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#elif defined(__linux__)
  int cpu = sched_getcpu();
  if (cpu >= 0) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof set, &set);
  }
#endif
}

uint64_t plat_wall_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

uint64_t plat_thread_cpu_ns(void) {
  struct timespec ts;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int plat_current_core(void) {
#if defined(__linux__)
  return sched_getcpu();
#else
  return -1;
#endif
}

void plat_readback(PlatformInfo *pi) {
  g_pi.core = plat_current_core();
  *pi = g_pi;
}

void plat_progress(const char *msg) { fprintf(stderr, "%s\n", msg); }

uint64_t plat_tick_raw(void) {
#if defined(__aarch64__)
  uint64_t v;
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v));
  return v;
#else
  return plat_wall_ns();
#endif
}

void plat_yield(void) { sched_yield(); }

void *plat_alloc_window(size_t ram, int *is_window) {
  *is_window = 0;
#if UINTPTR_MAX > 0xFFFFFFFFu
  /* Reserve the whole 4 GB guest address space (plus a guard) and commit only the RAM, so a
   * 32-bit guest offset never needs a bounds check (PLAIN_WINDOW strategy). */
  size_t span = (size_t)1 << 32;
  void *p = mmap(NULL, span + (1u << 16), PROT_NONE, MAP_PRIVATE | MAP_ANON
#ifdef MAP_NORESERVE
                                                         | MAP_NORESERVE
#endif
                 , -1, 0);
  if (p != MAP_FAILED) {
    if (mprotect(p, ram, PROT_READ | PROT_WRITE) == 0) {
      *is_window = 1;
      return p;
    }
    munmap(p, span + (1u << 16));
  }
#endif
  return calloc(1, ram);
}
