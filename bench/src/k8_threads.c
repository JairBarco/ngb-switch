/* K8: threading and timing facts (PERFORMANCE.md lever 11, TIMING_AND_THREADS options C/D).
 * Latency probes, not A/B variants: each reports ns per operation.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <pthread.h>
#include <stdlib.h>

#include "bench.h"

int fiber_supported(void) {
#if defined(__aarch64__)
  return 1;
#else
  return 0;
#endif
}

#if !defined(__aarch64__)
void fiber_switch(Fiber *from, Fiber *to) { (void)from; (void)to; }
#endif

void fiber_make(Fiber *f, void *stack, size_t size, void (*entry)(void)) {
  uintptr_t top = ((uintptr_t)stack + size) & ~(uintptr_t)15;
  uint64_t *frame = (uint64_t *)(top - 160);
  memset(frame, 0, 160);
  frame[10] = 0;                         /* x29 */
  frame[11] = (uint64_t)(uintptr_t)entry; /* x30: fiber_switch "returns" into entry */
  f->sp = frame;
}

static NOINLINE uint64_t k8_tick_read(uint32_t iters, uint32_t seed) {
  uint64_t acc = seed;
  for (uint32_t i = 0; i < iters; i++) acc += plat_tick_raw();
  return acc;
}

static NOINLINE uint64_t k8_thread_cpu_read(uint32_t iters, uint32_t seed) {
  uint64_t acc = seed;
  for (uint32_t i = 0; i < iters; i++) acc += plat_thread_cpu_ns();
  return acc;
}

static NOINLINE uint64_t k8_yield(uint32_t iters, uint32_t seed) {
  for (uint32_t i = 0; i < iters; i++) plat_yield();
  return seed;
}

/* Two threads hand a token back and forth (guest-CPU thread <-> renderer style handoff). */
static pthread_mutex_t pp_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pp_cv = PTHREAD_COND_INITIALIZER;
static uint32_t pp_turn, pp_left;
static void *pp_partner(void *arg) {
  (void)arg;
  pthread_mutex_lock(&pp_mu);
  for (;;) {
    while (pp_turn != 1) pthread_cond_wait(&pp_cv, &pp_mu);
    if (pp_left == 0) break;
    pp_turn = 0;
    pthread_cond_broadcast(&pp_cv);
  }
  pthread_mutex_unlock(&pp_mu);
  return NULL;
}
static NOINLINE uint64_t k8_thread_pingpong(uint32_t iters, uint32_t seed) {
  pthread_t th;
  pp_turn = 0;
  pp_left = iters;
  if (pthread_create(&th, NULL, pp_partner, NULL) != 0) return 0;
  pthread_mutex_lock(&pp_mu);
  for (uint32_t i = 0; i < iters; i++) {
    pp_left = iters - i; /* nonzero while running; 0 tells the partner to exit */
    pp_turn = 1;
    pthread_cond_broadcast(&pp_cv);
    while (pp_turn != 0) pthread_cond_wait(&pp_cv, &pp_mu);
  }
  pp_left = 0;
  pp_turn = 1;
  pthread_cond_broadcast(&pp_cv);
  pthread_mutex_unlock(&pp_mu);
  pthread_join(th, NULL);
  return seed;
}

static Fiber f_main, f_co;
static volatile uint32_t f_count;
static void co_entry(void) {
  for (;;) {
    f_count++;
    fiber_switch(&f_co, &f_main);
  }
}
static NOINLINE uint64_t k8_fiber_pingpong(uint32_t iters, uint32_t seed) {
  if (!fiber_supported()) return 0;
  static uint8_t *stack;
  if (!stack) stack = (uint8_t *)malloc(64 * 1024);
  if (!stack) return 0;
  fiber_make(&f_co, stack, 64 * 1024, co_entry);
  for (uint32_t i = 0; i < iters; i++) fiber_switch(&f_main, &f_co);
  return seed + f_count;
}

#define K8V(name, fn, iters) { "K8", name, "11", fn, iters, 0, 0, 1, 0, 0, 0, 1 }
static const Variant k8_v[] = {
    K8V("tick_read", k8_tick_read, 200000),
    K8V("thread_cpu_read", k8_thread_cpu_read, 50000),
    K8V("yield", k8_yield, 20000),
    K8V("thread_pingpong_roundtrip", k8_thread_pingpong, 5000),
    K8V("fiber_pingpong_roundtrip", k8_fiber_pingpong, 200000),
};
const KernelDesc k8_desc = {"K8", "latency probes: timer reads, yield, thread vs fiber round trip (ns/op)",
                            k8_v, (int)(sizeof k8_v / sizeof k8_v[0])};
