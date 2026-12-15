/* Benchmark protocol and CSV writer, shared by the host and Switch builds.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Protocol (scripts/bench/README.md "Microbenchmark protocol"):
 *  - all variants of a kernel are in this one binary and run interleaved; repetition r runs
 *    them in forward order when r is even and in reverse order when r is odd (ABBA...);
 *  - the first `warmup` repetitions are written with warmup=1 and ignored by the analysis;
 *  - every variant's checksum (return value ^ hash of its guest output region) must equal the
 *    kernel baseline's in the same repetition, unless the variant is declared inexact;
 *  - an A' control (identical code, different symbol) measures the noise floor. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bench.h"

static const KernelDesc *const k_all[] = {&k1_desc, &k2_desc, &k3_desc, &k4_desc, &k5_desc,
                                          &k6_desc, &k6s_desc, &k7_desc, &mix_desc, &k8_desc};

static uint64_t fnv64(const uint8_t *p, size_t n) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
  return h;
}

/* ---- SHA-256 (FIPS 180-4), small and self-contained, for the binary_sha256 column ---- */
typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t n; } Sha;
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha_block(Sha *s, const uint8_t *p) {
  uint32_t w[64], a, b, c, d, e, f, g, h;
  for (int i = 0; i < 16; i++)
    w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
    uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}
static void sha_init(Sha *s) {
  static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  memcpy(s->h, iv, sizeof iv);
  s->len = 0;
  s->n = 0;
}
static void sha_update(Sha *s, const uint8_t *p, size_t n) {
  s->len += n;
  while (n) {
    size_t k = 64 - s->n < n ? 64 - s->n : n;
    memcpy(s->buf + s->n, p, k);
    s->n += k; p += k; n -= k;
    if (s->n == 64) { sha_block(s, s->buf); s->n = 0; }
  }
}
static void sha_final(Sha *s, uint8_t out[32]) {
  uint64_t bits = s->len * 8;
  uint8_t pad = 0x80, z = 0;
  sha_update(s, &pad, 1);
  while (s->n != 56) sha_update(s, &z, 1);
  uint8_t lb[8];
  for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - 8 * i));
  sha_update(s, lb, 8);
  for (int i = 0; i < 8; i++) {
    out[4 * i] = (uint8_t)(s->h[i] >> 24); out[4 * i + 1] = (uint8_t)(s->h[i] >> 16);
    out[4 * i + 2] = (uint8_t)(s->h[i] >> 8); out[4 * i + 3] = (uint8_t)s->h[i];
  }
}
void sha256_file_hex(const char *path, char out[65]) {
  strcpy(out, "unknown");
  if (!path) return;
  FILE *f = fopen(path, "rb");
  if (!f) return;
  Sha s;
  sha_init(&s);
  static uint8_t buf[1 << 16];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) sha_update(&s, buf, n);
  fclose(f);
  uint8_t d[32];
  sha_final(&s, d);
  for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

/* ---- run ---- */
typedef struct Row {
  uint64_t cpu_ns, wall_ns, cks;
  int order_slot, core;
} Row;

int bench_run(const BenchOpts *o) {
  const int nk = (int)(sizeof k_all / sizeof k_all[0]);
  if (o->list_only) {
    for (int k = 0; k < nk; k++) {
      printf("%s: %s\n", k_all[k]->kernel, k_all[k]->what);
      for (int i = 0; i < k_all[k]->n; i++)
        printf("  %-28s lever %-10s%s%s%s\n", k_all[k]->v[i].variant, k_all[k]->v[i].lever,
               k_all[k]->v[i].is_baseline ? " [baseline]" : "", k_all[k]->v[i].is_control ? " [control]" : "",
               (!k_all[k]->v[i].expect_exact && !k_all[k]->v[i].probe) ? " [inexact]" : "");
    }
    return 0;
  }
  plat_init();
  plat_pin_thread();
  plat_progress("ngb-bench: filling synthetic guest RAM");
  guest_init(o->seed);
  k3_init();
  k4_init(o->seed);
  k7_init();

  FILE *out = stdout;
  if (o->out_path && strcmp(o->out_path, "-") != 0) {
    out = fopen(o->out_path, "w");
    if (!out) { fprintf(stderr, "ngb-bench: cannot write %s\n", o->out_path); return 2; }
  }
  char sha[65];
  sha256_file_hex(o->binary_path, sha);
  PlatformInfo pi;
  plat_readback(&pi);
  fprintf(out, "# ngb-bench %s; synthetic kernels only, no game data; proxy results are relative only\n", NGB_BENCH_VER);
  fprintf(out, "# platform=%s cpu=%s flagset=%s commit=%s sha256=%s guest_window=%d\n", pi.platform,
          pi.cpu_model, o->flagset, o->git_commit, sha, g_mem_is_window);
  fprintf(out, "bench_ver,git_commit,binary_sha256,platform,cpu_model,cpu_mhz_readback,gpu_mhz_readback,"
               "emc_mhz_readback,mode,clock_ok,flagset,kernel,variant,lever,seed,rep,warmup,order_slot,"
               "core,iters,thread_cpu_ns,wall_ns,guest_insns_equiv,checksum,checksum_ok,exact_required,"
               "pmu_cycles,pmu_insns,pmu_l1d_miss,pmu_br_miss\n");

  int total_reps = o->warmup + o->reps;
  for (int k = 0; k < nk; k++) {
    const KernelDesc *kd = k_all[k];
    if (o->only_kernel && strcmp(o->only_kernel, kd->kernel) != 0) continue;
    char msg[160];
    snprintf(msg, sizeof msg, "ngb-bench: %s (%d variants x %d reps)", kd->kernel, kd->n, total_reps);
    plat_progress(msg);
    Row *rows = (Row *)calloc((size_t)kd->n, sizeof(Row));
    if (!rows) return 2;
    for (int r = 0; r < total_reps; r++) {
      plat_readback(&pi); /* clocks can change between repetitions; never set them */
      for (int slot = 0; slot < kd->n; slot++) {
        int i = (r % 2 == 0) ? slot : kd->n - 1 - slot;
        const Variant *v = &kd->v[i];
        uint32_t iters = (uint32_t)((double)v->iters * o->scale);
        if (iters < 1) iters = 1;
        rows[i].core = plat_current_core();
        uint64_t c0 = plat_thread_cpu_ns(), w0 = plat_wall_ns();
        uint64_t ret = v->fn(iters, o->seed);
        uint64_t w1 = plat_wall_ns(), c1 = plat_thread_cpu_ns();
        rows[i].cpu_ns = c1 - c0;
        rows[i].wall_ns = w1 - w0;
        rows[i].order_slot = slot;
        rows[i].cks = v->probe ? 0 : (ret ^ fnv64(g_mem_base + v->out_addr, v->out_len));
      }
      uint64_t base_cks = 0;
      for (int i = 0; i < kd->n; i++)
        if (kd->v[i].is_baseline) base_cks = rows[i].cks;
      for (int i = 0; i < kd->n; i++) {
        const Variant *v = &kd->v[i];
        uint32_t iters = (uint32_t)((double)v->iters * o->scale);
        if (iters < 1) iters = 1;
        int ok = v->probe ? 1 : (rows[i].cks == base_cks);
        fprintf(out,
                "%s,%s,%s,%s,\"%s\",%u,%u,%u,%s,%d,%s,%s,%s,\"%s\",%u,%d,%d,%d,%d,%u,%llu,%llu,%llu,"
                "%016llx,%d,%d,,,,\n",
                NGB_BENCH_VER, o->git_commit, sha, pi.platform, pi.cpu_model, pi.cpu_hz / 1000000u,
                pi.gpu_hz / 1000000u, pi.emc_hz / 1000000u, pi.mode, pi.clock_ok, o->flagset, kd->kernel,
                v->variant, v->lever, o->seed, r, r < o->warmup, rows[i].order_slot, rows[i].core, iters,
                (unsigned long long)rows[i].cpu_ns, (unsigned long long)rows[i].wall_ns,
                (unsigned long long)v->guest_insns_per_iter * iters, (unsigned long long)rows[i].cks,
                ok, (v->expect_exact && !v->probe) ? 1 : 0);
      }
      fflush(out);
    }
    free(rows);
  }
  if (out != stdout) fclose(out);
  plat_progress("ngb-bench: done");
  return 0;
}
