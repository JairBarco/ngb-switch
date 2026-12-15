/* ngb-bench for Nintendo Switch homebrew (NRO). Runs the synthetic kernels and writes a CSV to
 * sdmc:/switch/ngb-bench/. It never changes clocks: it only reads them back, and the CSV marks
 * any non-stock run (clock_ok = 0), which the analysis rejects.
 * Optional config file sdmc:/switch/ngb-bench/config.txt, one "key=value" per line:
 *   reps=20  warmup=3  scale=0.5  seed=1  kernel=K1  autostart=1
 * autostart=1 starts without waiting for A and exits when done (unattended runs, e.g. scripts/emu-run.sh).
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <switch.h>
#include <time.h>

#include "bench.h"

#ifndef NGB_GIT_COMMIT
#define NGB_GIT_COMMIT "unknown"
#endif
#ifndef NGB_FLAGSET
#define NGB_FLAGSET "unnamed"
#endif
#define OUT_DIR "sdmc:/switch/ngb-bench"

void plat_shutdown(void);

static char g_kernel[16];
static int g_autostart;

static void read_config(BenchOpts *o) {
  FILE *f = fopen(OUT_DIR "/config.txt", "r");
  if (!f) return;
  char line[128];
  while (fgets(line, sizeof line, f)) {
    char *eq = strchr(line, '=');
    if (!eq) continue;
    *eq = 0;
    const char *k = line, *v = eq + 1;
    if (!strcmp(k, "reps")) o->reps = atoi(v);
    else if (!strcmp(k, "warmup")) o->warmup = atoi(v);
    else if (!strcmp(k, "scale")) o->scale = atof(v);
    else if (!strcmp(k, "autostart")) g_autostart = atoi(v);
    else if (!strcmp(k, "seed")) o->seed = (uint32_t)strtoul(v, NULL, 0);
    else if (!strcmp(k, "kernel")) {
      snprintf(g_kernel, sizeof g_kernel, "%s", v);
      g_kernel[strcspn(g_kernel, "\r\n")] = 0;
      o->only_kernel = g_kernel;
    }
  }
  fclose(f);
}

static int wait_buttons(PadState *pad, u64 mask) {
  while (appletMainLoop()) {
    padUpdate(pad);
    u64 d = padGetButtonsDown(pad);
    if (d & mask) return (int)(d & mask);
    consoleUpdate(NULL);
  }
  return 0;
}

int main(int argc, char **argv) {
  consoleInit(NULL);
  padConfigureInput(1, HidNpadStyleSet_NpadStandard);
  PadState pad;
  padInitializeDefault(&pad);

  BenchOpts o;
  memset(&o, 0, sizeof o);
  o.reps = 20;
  o.warmup = 3;
  o.scale = 0.5;
  o.seed = 1;
  o.flagset = NGB_FLAGSET;
  o.git_commit = NGB_GIT_COMMIT;
  o.binary_path = argc > 0 ? argv[0] : NULL;
  mkdir(OUT_DIR, 0777);
  read_config(&o);

  printf("ngb-bench %s  flag set: %s  commit: %s\n", NGB_BENCH_VER, NGB_FLAGSET, NGB_GIT_COMMIT);
  printf("Synthetic recompiled-code kernels; no game data. This app never changes clocks.\n");
  printf("Run at stock clocks; non-stock runs are flagged and rejected by the analysis.\n");
  printf("reps=%d warmup=%d scale=%.2f seed=%u kernel=%s\n\n", o.reps, o.warmup, o.scale, o.seed,
         o.only_kernel ? o.only_kernel : "all");
  printf("Press A to start (takes a few minutes), + to exit.\n");
  consoleUpdate(NULL);
  if (!g_autostart && wait_buttons(&pad, HidNpadButton_A | HidNpadButton_Plus) != HidNpadButton_A) {
    consoleExit(NULL);
    return 0;
  }

  char path[256];
  snprintf(path, sizeof path, OUT_DIR "/%s-%lld.csv", NGB_FLAGSET, (long long)time(NULL));
  o.out_path = path;
  appletSetMediaPlaybackState(true); /* keep the console awake while measuring */
  int rc = bench_run(&o);
  appletSetMediaPlaybackState(false);
  plat_shutdown();
  printf(rc == 0 ? "\nWrote %s\n" : "\nFailed (%s)\n", path);
  printf("Press + to exit.\n");
  consoleUpdate(NULL);
  if (!g_autostart) wait_buttons(&pad, HidNpadButton_Plus);
  consoleExit(NULL);
  return rc;
}
