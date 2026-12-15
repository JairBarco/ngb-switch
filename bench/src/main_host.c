/* ngb-bench host entry point.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bench.h"

#ifndef NGB_GIT_COMMIT
#define NGB_GIT_COMMIT "unknown"
#endif
#ifndef NGB_FLAGSET
#define NGB_FLAGSET "unnamed"
#endif

static void usage(void) {
  fprintf(stderr,
          "usage: ngb-bench [--reps N] [--warmup N] [--scale X] [--seed N] [--kernel K]\n"
          "                 [--out file.csv|-] [--list]\n"
          "Synthetic recompiled-code kernels; results are relative (A/B) only.\n");
}

int main(int argc, char **argv) {
  BenchOpts o;
  memset(&o, 0, sizeof o);
  o.reps = 30;
  o.warmup = 3;
  o.scale = 1.0;
  o.seed = 1;
  o.flagset = NGB_FLAGSET;
  o.git_commit = NGB_GIT_COMMIT;
  o.binary_path = argv[0];
  o.out_path = "-";
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    const char *v = i + 1 < argc ? argv[i + 1] : NULL;
    if (!strcmp(a, "--reps") && v) { o.reps = atoi(v); i++; }
    else if (!strcmp(a, "--warmup") && v) { o.warmup = atoi(v); i++; }
    else if (!strcmp(a, "--scale") && v) { o.scale = atof(v); i++; }
    else if (!strcmp(a, "--seed") && v) { o.seed = (uint32_t)strtoul(v, NULL, 0); i++; }
    else if (!strcmp(a, "--kernel") && v) { o.only_kernel = v; i++; }
    else if (!strcmp(a, "--out") && v) { o.out_path = v; i++; }
    else if (!strcmp(a, "--list")) { o.list_only = 1; }
    else { usage(); return 1; }
  }
  return bench_run(&o);
}
