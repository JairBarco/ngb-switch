/* Synthetic guest RAM: allocation and deterministic fill. No game data.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdlib.h>
#include <stdio.h>

#include "bench.h"

uint8_t *g_mem_base;
uintptr_t g_mem_base_u;
uint32_t *g_pagetab;
int g_mem_is_window;
volatile uint32_t g_mmio_hits;

uint32_t guest_mmio_slow_read(uint32_t addr) {
  /* A real runtime would decode NV2A/APU registers here. The kernels never get here; if one
   * does, the counter makes it visible and the checksum changes. */
  g_mmio_hits++;
  return addr ^ 0xDEADBEEFu;
}

void guest_mmio_slow_write(uint32_t addr, uint32_t v) {
  (void)addr;
  (void)v;
  g_mmio_hits++;
}

static void fill_u32(uint32_t ga, uint32_t bytes, uint64_t *s) {
  for (uint32_t off = 0; off < bytes; off += 8) {
    uint64_t r = splitmix64(s);
    memcpy(g_mem_base + ga + off, &r, 8);
  }
}

static void fill_f32(uint32_t ga, uint32_t count, float lo, float hi, uint64_t *s) {
  for (uint32_t i = 0; i < count; i++) {
    double u = (double)(splitmix64(s) >> 11) * (1.0 / 9007199254740992.0);
    float f = (float)(lo + (hi - lo) * u);
    uint32_t b = f2u(f);
    memcpy(g_mem_base + ga + i * 4, &b, 4);
  }
}

static void wr(uint32_t ga, uint32_t v) { memcpy(g_mem_base + ga, &v, 4); }

void guest_init(uint32_t seed) {
  if (!g_mem_base) {
    g_mem_base = (uint8_t *)plat_alloc_window(GUEST_RAM_SIZE, &g_mem_is_window);
    if (!g_mem_base) {
      fprintf(stderr, "ngb-bench: cannot allocate guest RAM\n");
      exit(2);
    }
    g_mem_base_u = (uintptr_t)g_mem_base;
    g_pagetab = (uint32_t *)calloc(PT_ENTRIES, sizeof(uint32_t));
    if (!g_pagetab) {
      fprintf(stderr, "ngb-bench: cannot allocate page table\n");
      exit(2);
    }
    /* Mark a synthetic MMIO window (NV2A-like 0xFD000000, masked to 31 bits) so the NX-style
     * check has something to test against. */
    for (uint32_t a = 0x7D000000u; a < 0x7E000000u; a += 1u << GUEST_PAGE_SHIFT)
      g_pagetab[a >> GUEST_PAGE_SHIFT] = PT_MMIO;
  }
  uint64_t s = 0xC0FFEE00ull ^ ((uint64_t)seed << 32) ^ seed;
  memset(g_mem_base, 0, GA_HEAP);

  /* K1: 8192 objects of 128 bytes, linked in a random order (render-list style). */
  enum { NOBJ = 8192 };
  static uint32_t perm[NOBJ];
  for (uint32_t i = 0; i < NOBJ; i++) perm[i] = i;
  for (uint32_t i = NOBJ - 1; i > 0; i--) {
    uint32_t j = (uint32_t)(splitmix64(&s) % (i + 1));
    uint32_t t = perm[i];
    perm[i] = perm[j];
    perm[j] = t;
  }
  for (uint32_t i = 0; i < NOBJ; i++) {
    uint32_t o = GA_OBJECTS + perm[i] * 128u;
    uint32_t next = GA_OBJECTS + perm[(i + 1) % NOBJ] * 128u;
    uint64_t r = splitmix64(&s);
    wr(o + 0x00, next);
    wr(o + 0x04, (uint32_t)r);
    wr(o + 0x08, ((r >> 8) % 10) < 7 ? 1u | ((uint32_t)(r >> 16) & 0xF0u) : 0u);
    wr(o + 0x0c, (uint32_t)(r >> 20) & 0xFFFFu);
    wr(o + 0x10, (uint32_t)(r >> 36) & 0xFFFFu);
    wr(o + 0x18, (uint32_t)(r >> 52) & 0xFFu);
    wr(o + 0x1c, GA_HEAP + ((uint32_t)splitmix64(&s) % (GA_HEAP_SIZE / 4u)) * 4u);
    fill_f32(o + 0x20, 4, -100.f, 100.f, &s); /* position + radius */
  }
  wr(GA_OBJECTS - 4, GA_OBJECTS + perm[0] * 128u); /* list head lives just below */

  fill_f32(GA_MATS, 256 * 16, -1.f, 1.f, &s);
  fill_f32(GA_VIN, 64 * 1024 * 4, -50.f, 50.f, &s);
  fill_u32(GA_WORK_IN, 1u << 20, &s);
  fill_f32(GA_FIN, 256 * 1024, -100.f, 100.f, &s);
  fill_u32(GA_HEAP, GA_HEAP_SIZE, &s);
}
