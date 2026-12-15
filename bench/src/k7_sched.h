/* K7: cooperative-scheduler checkpoints (NX ngb_reg_checkpoint idea, PERFORMANCE.md lever 10).
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Every 4th poll checks for a pending interrupt; every 256th yields to the next guest context
 * (modelled as a register-file save/restore plus a round-robin pick; K8 measures real fiber
 * switches). The checkpoint never changes guest results, so all K7 variants share a checksum. */
#ifndef NGB_K7_SCHED_H
#define NGB_K7_SCHED_H
#include <stdint.h>

extern uint32_t g_poll_ctr;
extern __thread uint32_t t_poll_ctr;
void k7_poll_slow(uint32_t p);

#define K7_POLL_GLOBAL()                              \
  do {                                                \
    uint32_t p_ = ++g_poll_ctr;                       \
    if (UNLIKELY((p_ & 3u) == 0)) k7_poll_slow(p_);   \
  } while (0)
#define K7_POLL_TLS()                                 \
  do {                                                \
    uint32_t p_ = ++t_poll_ctr;                       \
    if (UNLIKELY((p_ & 3u) == 0)) k7_poll_slow(p_);   \
  } while (0)
#endif
