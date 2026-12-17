/* SPDX-License-Identifier: GPL-3.0-or-later
 * Native movie decoder kernels (ADR 0037): the pure stages, on host memory, with no guest or game knowledge.
 * The hooks (ngb_mv_*.cpp) check the guest's arguments, point these at guest memory and write back the guest state;
 * tests/recomp_rt/test_mv_*.c check them against independent references with synthetic inputs (gate G1).
 * Each stage has a NEON body on arm64 and a portable one elsewhere; both give the same bytes. */
#ifndef NGB_MV_KERNELS_H
#define NGB_MV_KERNELS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Colour conversion: table-driven YCbCr 4:2:0 to 32-bit pixels ----
 * tab holds three tables of 256 entries, each entry four signed 16-bit lanes (little-endian): luma at tab,
 * first chroma at tab + 0x800, second chroma at tab + 0x1000. For a chroma sample pair (a, b) and each of the four
 * luma samples l it covers (two in each of two rows), lane i of the pixel is
 *     saturate_u8( (int16_t)(T1[a].i + T2[b].i + T0[l].i) >> 6 )        (16-bit wrapping sums)
 * stored as four bytes. Work proceeds in groups of 8 chroma samples (16 luma, 64 output bytes per row). */
typedef struct ngb_mv_colour_job {
    const uint8_t *tab;
    const uint8_t *luma;   /* first luma row of the first row pair */
    ptrdiff_t luma_stride; /* to the second luma row; a row pair advances by twice this */
    const uint8_t *ca;     /* first chroma plane, its advance per row pair */
    ptrdiff_t ca_adv;
    const uint8_t *cb;     /* second chroma plane, its advance per row pair */
    ptrdiff_t cb_adv;
    uint8_t *dst;          /* first output row of the first pair */
    ptrdiff_t dst_row1;    /* second output row of a pair, from the first */
    ptrdiff_t dst_adv;     /* output advance per row pair */
    uint32_t groups;       /* groups of 8 chroma samples per row */
    uint32_t pairs;        /* row pairs */
} ngb_mv_colour_job;
void ngb_mv_colour(const ngb_mv_colour_job *j);

#ifdef __cplusplus
}
#endif

#endif
