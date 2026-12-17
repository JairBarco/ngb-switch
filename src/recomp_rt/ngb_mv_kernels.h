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

/* ---- Coefficient decode: one MPEG-1 block's VLC decode, dequantisation and prescale ----
 * The bit reader is the guest's: `cur` holds the current word with its consumed bits shifted out, `pos` (0..31)
 * counts them, `next` is the following word and `ptr` the word after it (big-endian in memory). Peeking 32 bits
 * gives cur | next >> (32 - pos) (cur when pos is 0); consuming n bits adds n to pos and, at 32 or more, moves to
 * the next word (pos -= 32, cur = next << pos, next = the word at ptr, ptr += 4), else shifts cur left by n.
 * Codes: ISO/IEC 11172-2 Annex B (end of block '10', escape '000001' + 6-bit run + 8-bit level, or 16-bit level
 * when the first level byte is 0x00 or 0x80). Each coefficient at zigzag position z (advanced by run + 1) lands at
 * natural index n = scan[z], with
 *     v = (int32)(2 * |level| * qmat[n] * qscale) >> 4  (32-bit wrap, arithmetic shift),  v = (v - 1) | 1,
 *     negated for a negative level,  value = (float)((double)v * prescale[n]).
 * Returns 0 (nothing usable in *bits or *out) on a code outside the table, a zigzag position past 63, a scan
 * entry outside 0..63, or a read past `end`. */
typedef struct ngb_mv_bits {
    uint32_t cur, next, pos;
    const uint8_t *ptr, *end;
} ngb_mv_bits;
typedef struct ngb_mv_block_in {
    const uint8_t *dc_size;  /* intra: dct_dc_size lookup by the window's top 10 bits (size << 4 | code length) */
    const int8_t *scan;      /* zigzag position to natural index */
    const uint8_t *qmat;     /* quantiser matrix by natural index */
    int32_t qscale;
    const uint8_t *prescale; /* 64 floats by natural index (any alignment) */
    int32_t pred;            /* intra: DC predictor before the block */
    float dc_scale;          /* intra: block[0] = (float)((double)predictor * dc_scale) */
} ngb_mv_block_in;
typedef struct ngb_mv_block_out {
    int32_t pred;            /* intra: predictor after the block */
    float dc;                /* intra: block[0] */
    uint32_t count;          /* coefficients after the DC, in stream order */
    uint8_t n[64];
    float v[64];
    int32_t last;            /* natural index of the last one (0 when none) */
    int32_t last_v;          /* its signed dequantised value */
    uint32_t first_n;        /* inter: natural index of the first coefficient */
    /* What the guest leaves in a scratch argument slot. Intra: the predictor, the last short code's signed v, or
     * the last long code's n. Inter: the last coefficient's signed v when it is the only coefficient in the 9-bit
     * window that ends the block, else the bit window (cur) at the start of that window. */
    int32_t scratch;
    uint32_t has_long;       /* a long code or an escape was decoded: the last one's fields */
    uint32_t long_run, long_level, long_sign, long_len;
} ngb_mv_block_out;
int ngb_mv_intra_block(ngb_mv_bits *bits, const ngb_mv_block_in *in, ngb_mv_block_out *out);
/* Non-intra block: no DC; the first code from dct_coeff_first ('1s' = run 0, level 1) at zigzag position `run`; its
 * run, level, sign and length are always recorded (has_long = 1); factor 2 * |level| + 1 in place of 2 * |level|. */
int ngb_mv_inter_block(ngb_mv_bits *bits, const ngb_mv_block_in *in, ngb_mv_block_out *out);

/* ---- IDCT: the player's single-precision 8x8 butterfly ----
 * in: 64 floats seen as 16 four-lane vectors; consts: K0 at +0, K1 at +4, K3 at +12, K4 at +16 floats (four lanes
 * each). One 8-point butterfly on vectors x0..x7, lane by lane, single precision, in this order:
 *   s26 = x6 + x2; e = (x2 - x6) * K0 - s26; s04 = x4 + x0; d04 = x0 - x4;
 *   a = s04 - s26; b = s26 + s04; c = d04 - e; d = e + d04;
 *   s35 = x3 + x5; d53 = x5 - x3; s17 = x7 + x1; d17 = x1 - x7; q = s35 + s17; m = (d53 - d17) * K4;
 *   u = (d17 * K3 - m) - q; w = (s17 - s35) * K0 - u; z = (d53 * K1 - m) - w;
 *   y0 = q + b; y7 = b - q; y1 = u + d; y6 = d - u; y2 = w + c; y5 = c - w; y3 = z + a; y4 = a - z.
 * Pass 1 (i = 0, 1): x_k = in[32i + 4k .. +3]; lane j of y_m -> tmp[32i + 8j + m].
 * Pass 2 (i = 0, 1): x_k = tmp[4i + 8k .. +3]; lane j of y_m -> out[8m + 4i + j] as int32 by round to nearest even
 * (NaN or outside the int32 range: 0x80000000, as x86 converts), saturated to int16. */
void ngb_mv_idct(const float *in, int16_t *out, float *tmp, const float *consts);
/* tmp may be NULL: the first pass is then not stored. */

/* ---- Motion compensation and block reconstruction: six 8x8 blocks of a macroblock ----
 * tab is a byte table addressed with signed offsets (tab[i] for i in -32768..32767 + 255); dst[b] / stride[b] the
 * six destinations. Intra: out = tab[block[b][r][x]] (int16 samples). Inter: p = pa (one prediction) or
 * (pa + pb + 1) >> 1 (two); block b is coded when bit 31 of (coded << b) is set: out = tab[p + res], else out = p.
 * Predictions are 64 bytes per block, residuals 64 int16 per block, all contiguous. */
void ngb_mv_recon_intra(const int16_t *blocks, const uint8_t *tab, uint8_t *const *dst, const ptrdiff_t *stride);
void ngb_mv_recon_inter(const uint8_t *tab, const int16_t *res, const uint8_t *pa, const uint8_t *pb, uint32_t coded,
                        uint8_t *const *dst, const ptrdiff_t *stride);
/* Half-pel prediction in both directions, 8x8: dst[8r + x] = (a[x] + a[x+1] + b[x] + b[x+1] + 2) >> 2 with the rows
 * of a and b advancing by stride. */
void ngb_mv_pred_hv(uint8_t *dst, const uint8_t *a, const uint8_t *b, ptrdiff_t stride);
/* 8x8 predictions into 64 contiguous bytes, source rows advancing by stride: a copy; the rounded-up average of each
 * pixel and its right neighbour ((p + q + 1) >> 1); the rounded-up average of two sources a and b. */
void ngb_mv_pred_copy(uint8_t *dst, const uint8_t *src, ptrdiff_t stride);
void ngb_mv_pred_h(uint8_t *dst, const uint8_t *src, ptrdiff_t stride);
void ngb_mv_pred_v(uint8_t *dst, const uint8_t *a, const uint8_t *b, ptrdiff_t stride);

/* ---- Macroblock level: the stages above for a whole macroblock (six 8x8 blocks) ---- */

/* Coefficients of one macroblock, in stream order (four luma blocks, then the two chroma blocks).
 * Intra: all six blocks, the DC predictor chained per component (pred[0] luma, pred[1] and pred[2] chroma), the
 * dct_dc_size lookup dc_size[0] for luma and dc_size[1] for chroma. Non-intra: block i only when bit 31 of
 * (mask << i) is set. Every decoded block's float block is cleared and gets its coefficients (coef), and its flag
 * byte is the low byte of the block function's result (intra: minus the last natural index; non-intra: the last
 * natural index, negated unless it is the first coefficient's), so 0 exactly when the last coefficient written is
 * at natural index 0 (an intra block with only its DC). Returns 0, with nothing usable, when a block's stream is
 * not decodable (as the block functions). */
typedef struct ngb_mv_mb_coeffs_in {
    int intra;
    uint32_t mask;
    const uint8_t *dc_size[2];
    const int8_t *scan;
    const uint8_t *qmat;
    int32_t qscale;
    const uint8_t *prescale;
    float dc_scale;
    int32_t pred[3];
    int skip_coef;            /* nonzero: coef is not filled (the caller builds the blocks from blk) */
} ngb_mv_mb_coeffs_in;
typedef struct ngb_mv_mb_coeffs_out {
    ngb_mv_block_out blk[6]; /* decoded blocks only */
    float coef[6][64];       /* decoded blocks only */
    uint8_t flag[6];         /* decoded blocks only */
    int32_t pred[3];         /* intra: the predictors after the macroblock */
} ngb_mv_mb_coeffs_out;
int ngb_mv_mb_coeffs(ngb_mv_bits *bits, const ngb_mv_mb_coeffs_in *in, ngb_mv_mb_coeffs_out *out);

/* A block whose only coefficient is the DC: every sample is the DC rounded half away from zero (the float plus or
 * minus `half` chosen by comparing it with `zero`, then truncated toward zero), as a 16-bit value (low 16 bits of
 * the 32-bit integer). Valid for finite |f| < 2^20 with half = 0.5, where the sum is exact in single and double
 * precision; the caller checks that. */
int16_t ngb_mv_dc_value(float f, double zero, float half);

/* The player's motion compensation plan for one direction (ISO/IEC 11172-2 2.4.4.2 and 2.4.4.3, in this player's
 * arithmetic): the macroblock at (row, col), the reference picture's strides, the luma vector (vx, vy) in half-pel
 * units and the player's flag q.
 *   chroma_off = cstride * (row * 8) + col * 8,  luma_off = (row * 16) * lstride + col * 16   (32-bit wrap)
 *   luma source = (vx >> 1) + (vy >> 1) * lstride + luma_off   (arithmetic shifts: floor)
 *   luma function index = (vx & 1) + 2 (vy & 1) + 4 q; the second source adds lstride + ((vx & 1) & q)
 *   chroma vector = (vx / 2, vy / 2) truncated toward zero, then the same with cstride and chroma_off.
 * Function index bit 0: horizontal half-pel, bit 1: vertical half-pel. */
typedef struct ngb_mv_mb_plan {
    uint32_t chroma_off, luma_off;     /* the macroblock's offsets in the reference planes */
    uint32_t chroma_src, luma_src;     /* first source, relative to the plane base */
    uint32_t chroma_extra, luma_extra; /* second source = first + stride + extra */
    uint32_t chroma_fn, luma_fn;       /* 0..7 */
} ngb_mv_mb_plan;
void ngb_mv_mb_plan_of(int32_t row, int32_t col, int32_t cstride, int32_t lstride, int32_t vx, int32_t vy, uint32_t q,
                       ngb_mv_mb_plan *out);

#ifdef __cplusplus
}
#endif

#endif
