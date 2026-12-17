// SPDX-License-Identifier: GPL-3.0-or-later
// Movie kernels one level up (ADR 0037): whole macroblocks. Each hook does, in one call, what the player's
// per-macroblock function does through about 6 to 16 calls of the block-level stages (ngb_mv_coeffs.cpp,
// ngb_mv_idct.cpp, ngb_mv_mc.cpp), and leaves the same guest memory and registers. When it declines, the lifted
// function runs and reaches the block-level hooks as before.
//
// The hooked functions' contracts (local behaviour notes, our own words). S is the player's decoder object; the
// block functions take (S, S + 0x44) as described in ngb_mv_coeffs.cpp. Field offsets name the player's layout.
//   "MovieMbIntra"  cdecl (S). Clears the six float blocks at S+0x6A0, decodes the six intra blocks (luma DC
//       predictor and size lookup for blocks 0-3, the chroma ones for 4 and 5), stores each block's flag byte (the
//       low byte of the block function's result) at S+0x78+i, then runs the IDCT stage on all six blocks.
//   "MovieMbInter"  cdecl (S). Decodes the coded non-intra blocks (pattern at S+0x34C, pre-shifted), stores their
//       flag bytes, writes the stage mask to S+0xA0 and runs the IDCT stage on the coded blocks. Its argument slot is
//       left at S+0xCA0.
//   IDCT stage, per block in the mask: flag byte nonzero: the IDCT (ngb_mv_idct) into the block's int16 output;
//       zero: every sample is the DC (ngb_mv_dc_value).
//   "MovieMbReconIntra"  cdecl (S). Computes the six destinations from the macroblock position and the current
//       picture's planes, then intra reconstruction (ngb_mv_recon_intra).
//   "MovieMbFwd" / "MovieMbBwd" / "MovieMbBidir"  cdecl (S). The motion-compensated prediction of one direction (or
//       both), six 8x8 predictions through the player's prediction job at S+0xCC (ngb_mv_mb_plan_of), the six
//       destinations, then reconstruction with one or two predictions (ngb_mv_recon_inter).
// Function pointers the player calls on the way (block functions, the IDCT stage, the prediction functions) must be
// the ones the local annotation set names; anything else declines, as does any range outside plain RAM, any
// overlap between what a call writes and what it reads, a stream the block decoder rejects, and float values the
// IDCT or the DC rounding would treat outside the plain case. Each call charges the function entries of the lifted
// path (ngb_mv.hpp).
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

#include "ngb_mv.hpp"
#include "ngb_mv_kernels.h"
#ifndef NGB_MV_KERNEL_ONLY
#include "ngb_rt.h"
#endif

#include <cmath>
#include <cstring>

// ---- pure stages (tests/recomp_rt/test_mv.cpp) ----

extern "C" int ngb_mv_mb_coeffs(ngb_mv_bits* bits, const ngb_mv_mb_coeffs_in* in, ngb_mv_mb_coeffs_out* out) {
    for (int c = 0; c < 3; ++c) out->pred[c] = in->pred[c];
    for (int i = 0; i < 6; ++i) {
        if (!in->intra && !((in->mask << i) & 0x80000000u)) continue;
        ngb_mv_block_in bi{};
        bi.scan = in->scan;
        bi.qmat = in->qmat;
        bi.qscale = in->qscale;
        bi.prescale = in->prescale;
        const int comp = i < 4 ? 0 : i - 3;
        if (in->intra) {
            bi.dc_size = in->dc_size[i < 4 ? 0 : 1];
            bi.pred = out->pred[comp];
            bi.dc_scale = in->dc_scale;
        }
        ngb_mv_block_out& o = out->blk[i];
        if (!(in->intra ? ngb_mv_intra_block(bits, &bi, &o) : ngb_mv_inter_block(bits, &bi, &o))) return 0;
        uint32_t ret;
        if (in->intra) {
            out->pred[comp] = o.pred;
            ret = uint32_t(-o.last);
        } else {
            ret = uint32_t(o.last) == o.first_n ? uint32_t(o.last) : uint32_t(-o.last);
        }
        out->flag[i] = uint8_t(ret);
        if (in->skip_coef) continue;
        float* f = out->coef[i];
        std::memset(f, 0, sizeof out->coef[i]);
        if (in->intra) f[0] = o.dc;
        for (uint32_t k = 0; k < o.count; ++k) f[o.n[k]] = o.v[k];
    }
    return 1;
}

extern "C" int16_t ngb_mv_dc_value(float f, double zero, float half) {
    const double d = f;
    // An unordered compare (NaN) takes the "add" side, as the player's status-word test does.
    const double v = (d >= zero || d != d) ? d + double(half) : d - double(half);
    return int16_t(uint16_t(uint32_t(int32_t(v))));
}

extern "C" void ngb_mv_mb_plan_of(int32_t row, int32_t col, int32_t cstride, int32_t lstride, int32_t vx, int32_t vy,
                                  uint32_t q, ngb_mv_mb_plan* out) {
    const uint32_t r = uint32_t(row), c = uint32_t(col);
    out->chroma_off = uint32_t(cstride) * (r * 8u) + c * 8u;
    out->luma_off = (r * 16u) * uint32_t(lstride) + c * 16u;
    out->luma_src = uint32_t(vx >> 1) + uint32_t(vy >> 1) * uint32_t(lstride) + out->luma_off;
    out->luma_fn = (uint32_t(vx) & 1u) + 2u * (uint32_t(vy) & 1u) + 4u * q;
    out->luma_extra = uint32_t(vx) & 1u & q;
    const int32_t cx = vx / 2, cy = vy / 2;  // toward zero
    out->chroma_src = uint32_t(cy >> 1) * uint32_t(cstride) + uint32_t(cx >> 1) + out->chroma_off;
    out->chroma_fn = (uint32_t(cx) & 1u) + 2u * (uint32_t(cy) & 1u) + 4u * q;
    out->chroma_extra = uint32_t(cx) & 1u & q;
}

#ifndef NGB_MV_KERNEL_ONLY  // unit tests build the stages alone
namespace {

using ngb::mv::Call;

// ---- ranges: everything a call writes must be disjoint from everything else it writes or reads ----
// A call's ranges split in two: the static ones, fixed by the player object's pointers (its fields, tables, buffers),
// checked all against all once per set of pointer values and remembered (Memo); and the per-call ones (the stream,
// the reference rows, the destinations), checked against the few static ones they could meet.
struct Span {
    uint32_t lo = 0, hi = 0;
    bool meets(const Span& o) const { return lo < o.hi && o.lo < hi; }
};
bool span_of(const Call& c, uint32_t va, uint32_t len, Span& s) {
    uint32_t off;
    if (!c.canon(va, len, off)) return false;
    s = Span{off, off + len};
    return true;
}
// Rows r = 0..7 at base + r * stride, `width` bytes each, as one hull (rows - 1 = 7).
bool hull_of(const Call& c, uint32_t base, int32_t stride, uint32_t width, Span& s, unsigned rows = 8) {
    const int64_t span = int64_t(stride) * (rows - 1);
    const uint32_t start = span < 0 ? uint32_t(int64_t(base) + span) : base;
    return span_of(c, start, uint32_t(span < 0 ? -span : span) + width, s);
}

struct Ranges {
    static constexpr unsigned kMax = 40;
    Span r[kMax];
    bool w[kMax];
    unsigned n = 0;
    bool bad = false;
    void add(const Call& c, uint32_t va, uint32_t len, bool write) {
        if (n == kMax || !span_of(c, va, len, r[n])) {
            bad = true;
            return;
        }
        w[n++] = write;
    }
    bool disjoint() const {
        if (bad) return false;
        for (unsigned i = 0; i < n; ++i)
            for (unsigned j = i + 1; j < n; ++j)
                if ((w[i] || w[j]) && r[i].meets(r[j])) return false;
        return true;
    }
};

// Validated static sets: the key (pointer values) and the spans the per-call ranges are checked against.
template <unsigned kKey, unsigned kSpans>
struct Memo {
    struct Entry {
        uint32_t key[kKey];
        Span span[kSpans];
        bool ok = false;
    };
    Entry e[4];
    unsigned next = 0;
    const Entry* find(const uint32_t* key) const {
        for (const Entry& x : e)
            if (x.ok && std::memcmp(x.key, key, sizeof x.key) == 0) return &x;
        return nullptr;
    }
    Entry& put(const uint32_t* key) {
        Entry& x = e[next++ & 3u];
        std::memcpy(x.key, key, sizeof x.key);
        x.ok = true;
        return x;
    }
};

inline uint32_t rd(const uint8_t* s, uint32_t off) {
    uint32_t v;
    std::memcpy(&v, s + off, 4);
    return v;
}
inline int32_t rd16s(const uint8_t* s, uint32_t off) {
    int16_t v;
    std::memcpy(&v, s + off, 2);
    return v;
}
inline void wr(uint8_t* s, uint32_t off, uint32_t v) { std::memcpy(s + off, &v, 4); }

// Player object layout (see the notes at the top).
enum : uint32_t {
    kSize = 0x1350,  // the part of S the macroblock functions touch
    kB = 0x44,       // block context
    kFlags = 0x78,
    kStageMask = 0xA0,
    kStageBlocks = 0xA4,
    kStageOuts = 0xA8,
    kStageScratch = 0xC0,
    kPredJob = 0xCC,
    kRecon = 0x110,
    kList = 0x120,
    kQ = 0x19C,
    kRefFwd = 0x264,
    kRefBwd = 0x274,
    kCurPlanes = 0x294,
    kCurCStride = 0x2A0,
    kCurLStride = 0x2A2,
    kStageAll = 0x2E4,
    kStageMasked = 0x2E8,
    kQScale = 0x2EC,
    kMotionFwd = 0x2F0,
    kMotionBwd = 0x314,
    kRow = 0x33C,
    kCol = 0x340,
    kPattern = 0x34C,
    kPred = 0x350,
    kRecIntraBlocks = 0x3A0,
    kBlocks = 0x6A0,
    kQmatIntra = 0xCA0,
    kQmatInter = 0xCE0,
    kIntraFn = 0x1338,
    kInterFn = 0x133C,
    kDcLuma = 0x1348,
    kDcChroma = 0x134C,
};

// Everything the binding gives: function addresses (hooks.json symbols, data.json names) and constants' addresses.
struct Binding {
    bool tried = false, ok = false;
    uint32_t intra_fn = 0, inter_fn = 0, stage_all = 0, stage_masked = 0;
    uint32_t pred_fn[4] = {};  // copy, horizontal, vertical, both (index bits: 1 horizontal, 2 vertical)
    uint32_t fn_table = 0, dc_zero = 0, dc_half = 0, dc_scale = 0, idct_consts = 0;
};
const Binding& binding() {
    static Binding b;
    if (b.tried) return b;
    b.tried = true;
    b.intra_fn = ngb::mv::hook_va("MovieIntraBlock");
    b.inter_fn = ngb::mv::hook_va("MovieInterBlock");
    b.pred_fn[0] = ngb::mv::hook_va("MoviePredCopy");
    b.pred_fn[1] = ngb::mv::hook_va("MoviePredHalfH");
    b.pred_fn[2] = ngb::mv::hook_va("MoviePredHalfV");
    b.pred_fn[3] = ngb::mv::hook_va("MoviePredHalfHV");
    b.ok = b.intra_fn && b.inter_fn && b.pred_fn[0] && b.pred_fn[1] && b.pred_fn[2] && b.pred_fn[3] &&
           Call::data("mv_idct_stage_all", b.stage_all) && Call::data("mv_idct_stage_masked", b.stage_masked) &&
           Call::data("mv_pred_fn_table", b.fn_table) && Call::data("mv_dc_round_zero", b.dc_zero) &&
           Call::data("mv_dc_round_half", b.dc_half) && Call::data("mv_intra_dc_scale", b.dc_scale) &&
           Call::data("mv_idct_consts_ptr", b.idct_consts);
    return b;
}

// NaN, infinities or magnitudes the plain paths do not cover (as ngb_mv_idct.cpp).
bool finite_small(const float* p, unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        if (!(std::fabs(p[i]) < 1e30f)) return false;
    return true;
}

// ---- coefficient macroblocks and the IDCT stage ----

// What both coefficient hooks share: the decode into host buffers (nothing written), then the guest writes.
struct CoeffJob {
    uint32_t S;
    uint8_t* s;
    bool intra;
    uint32_t mask;  // the blocks decoded (intra: all)
    uint32_t outs[6], scratch, consts_va, scan, pres, dct[2], wptr, words;
    const float* consts;
    double zero;
    float half;
    ngb_mv_bits bits;
    ngb_mv_mb_coeffs_out out;
};

// A decoded block's float at natural index 0, as the guest's block holds it after the decode: the last coefficient
// written there, else the DC (intra) or 0.
float block0(const ngb_mv_block_out& o, bool intra) {
    float f = intra ? o.dc : 0.0f;
    for (uint32_t k = 0; k < o.count; ++k)
        if (o.n[k] == 0) f = o.v[k];
    return f;
}

bool coeff_prepare(Call& c, CoeffJob& j) {
    const Binding& b = binding();
    if (!b.ok) return c.no("binding");
    if (!c.arg(0, j.S) || !(j.s = c.ptr(j.S, kSize))) return c.no("args");
    const uint8_t* s = j.s;
    if (j.intra ? (rd(s, kIntraFn) != b.intra_fn || rd(s, kStageAll) != b.stage_all)
                : (rd(s, kInterFn) != b.inter_fn || rd(s, kStageMasked) != b.stage_masked))
        return c.no("functions");
    if (rd(s, kStageBlocks) != j.S + kBlocks) return c.no("layout");
    const uint32_t pos = rd(s, 8);
    if (pos >= 32) return c.no("state");
    const uint32_t outs_va = rd(s, kStageOuts);
    uint32_t tab;
    if (!c.ptr(outs_va, 24) || !c.get32(b.idct_consts, tab) || !c.ptr(tab, 0x50) || !c.ptr(b.dc_zero, 8) ||
        !c.ptr(b.dc_half, 4) || !c.ptr(b.dc_scale, 4))
        return c.no("range");
    for (int i = 0; i < 6; ++i) j.outs[i] = c.rd32(outs_va + 4 * i);
    j.scratch = rd(s, kStageScratch);
    j.consts_va = tab;
    j.consts = reinterpret_cast<const float*>(c.ptr(tab, 0x50));
    if (!finite_small(j.consts, 20)) return c.no("values");
    std::memcpy(&j.zero, c.ptr(b.dc_zero, 8), 8);
    std::memcpy(&j.half, c.ptr(b.dc_half, 4), 4);
    if (j.half != 0.5f || !(std::fabs(j.zero) < 1e30)) return c.no("values");
    // The DC rounding truncates through the x87 with the current rounding mode corrected: plain only when rounding
    // to nearest.
    if (ngb_rt_fp_control_word() & 0x0C00u) return c.no("x87");
    j.scan = rd(s, 0x2C);
    j.pres = rd(s, 0x34);
    j.dct[0] = rd(s, kDcLuma);
    j.dct[1] = rd(s, kDcChroma);
    j.wptr = rd(s, 0xC);
    // The stream: up to 512 words ahead (six blocks take at most about 11 kbit); fewer near the end of RAM.
    j.words = 512;
    while (j.words && !c.ptr(j.wptr, 4 * j.words)) j.words /= 2;
    if (!j.words) return c.no("range");

    // Static ranges. Writes: the object's fields the call changes (reader, block context, flags, stage mask,
    // predictors, blocks), the six int16 outputs, the IDCT scratch, and (non-intra) the argument slot. Reads: the
    // object's fields it reads, the tables, the output table, the constants.
    constexpr unsigned kW = 13;
    static Memo<15, kW> memo[2];
    const uint32_t key[15] = {j.S, j.intra ? 0u : c.gpr[Call::ESP], outs_va, j.outs[0], j.outs[1], j.outs[2],
                              j.outs[3], j.outs[4], j.outs[5], j.scratch, j.scan, j.pres, j.dct[0], j.dct[1], tab};
    const auto* known = memo[j.intra].find(key);
    if (!known) {
        Ranges r;
        r.add(c, j.S, 0x10, true);
        r.add(c, j.S + kB, 0x34 + 6, true);  // B fields and the flag bytes (contiguous: 0x44..0x7E)
        r.add(c, j.S + kStageMask, 4, true);
        r.add(c, j.S + kPred, 12, true);
        r.add(c, j.S + kBlocks, 0x600, true);
        for (int i = 0; i < 6; ++i) r.add(c, j.outs[i], 128, true);
        r.add(c, j.scratch, 256, true);
        if (!j.intra) r.add(c, c.gpr[Call::ESP] + 4, 4, true);
        r.add(c, j.S + 0x2C, 4, false);
        r.add(c, j.S + 0x34, 4, false);
        r.add(c, j.S + kStageBlocks, 8, false);
        r.add(c, j.S + kStageScratch, 4, false);
        r.add(c, j.S + kStageAll, 12, false);
        r.add(c, j.S + kPattern, 4, false);
        r.add(c, j.S + kQmatIntra, 0x80, false);
        r.add(c, j.S + kIntraFn, 8, false);
        r.add(c, j.S + kDcLuma, 8, false);
        r.add(c, outs_va, 24, false);
        r.add(c, j.scan, 64, false);
        r.add(c, j.pres, 256, false);
        r.add(c, j.dct[0], 1024, false);
        r.add(c, j.dct[1], 1024, false);
        r.add(c, tab, 0x50, false);
        r.add(c, b.idct_consts, 4, false);
        r.add(c, b.dc_zero, 8, false);
        r.add(c, b.dc_half, 4, false);
        r.add(c, b.dc_scale, 4, false);
        if (!r.disjoint()) return c.no("overlap");
        auto& e = memo[j.intra].put(key);
        const unsigned nw = j.intra ? kW - 1 : kW;  // intra: no argument slot (an empty span meets nothing)
        for (unsigned i = 0; i < kW; ++i) e.span[i] = i < nw ? r.r[i] : Span{};
        known = &e;
    }
    // Per call: the stream against the writes.
    Span st;
    if (!span_of(c, j.wptr, 4 * j.words, st)) return c.no("range");
    for (unsigned i = 0; i < kW; ++i)
        if (st.meets(known->span[i])) return c.no("overlap");

    ngb_mv_mb_coeffs_in in{};
    in.skip_coef = 1;  // the blocks are built in guest memory at commit
    in.intra = j.intra;
    in.mask = j.mask;
    in.dc_size[0] = c.ptr(j.dct[0], 1024);
    in.dc_size[1] = c.ptr(j.dct[1], 1024);
    in.scan = reinterpret_cast<const int8_t*>(c.ptr(j.scan, 64));
    in.qmat = s + (j.intra ? kQmatIntra : kQmatInter);
    in.qscale = int32_t(rd(s, kQScale));
    in.prescale = c.ptr(j.pres, 256);
    std::memcpy(&in.dc_scale, c.ptr(b.dc_scale, 4), 4);
    for (int k = 0; k < 3; ++k) in.pred[k] = int32_t(rd(s, kPred + 4 * k));
    const uint8_t* wbase = c.ptr(j.wptr, 4 * j.words);
    j.bits = ngb_mv_bits{rd(s, 0), rd(s, 4), pos, wbase, wbase + 4 * j.words};
    if (!ngb_mv_mb_coeffs(&j.bits, &in, &j.out)) return c.no("stream");
    // The IDCT stage's inputs: plain floats for the IDCT (the decoded values; the rest of a block is zero), small
    // finite DCs for the rounding.
    for (int i = 0; i < 6; ++i) {
        if (!((j.mask << i) & 0x80000000u)) continue;
        const ngb_mv_block_out& o = j.out.blk[i];
        if (j.out.flag[i]) {
            if (!finite_small(o.v, o.count) || (j.intra && !(std::fabs(o.dc) < 1e30f))) return c.no("values");
        } else if (!(std::fabs(block0(o, j.intra)) < 1048576.0f)) {
            return c.no("values");
        }
    }
    return true;
}

// The guest writes; returns ecx and edx as the IDCT stage leaves them (from the values they had before it), and
// `last_idct` = whether the last block the stage handled went through the IDCT (1), the DC fill (0) or none (-1):
// each leaves the published frame pointer at its own frame.
void coeff_commit(Call& c, CoeffJob& j, uint32_t& ecx, uint32_t& edx, int& last_idct) {
    uint8_t* s = j.s;
    c.will_write(j.S, 0x10);
    c.will_write(j.S + kB, 0x34 + 6);
    c.will_write(j.S + kStageMask, 4);
    c.will_write(j.S + kPred, 12);
    c.will_write(j.S + kBlocks, 0x600);
    for (int i = 0; i < 6; ++i) c.will_write(j.outs[i], 128);
    c.will_write(j.scratch, 256);
    const uint8_t* wbase = c.ptr(j.wptr, 4);
    const uint32_t st[4] = {j.bits.cur, j.bits.next, j.bits.pos, j.wptr + uint32_t(j.bits.ptr - wbase)};
    std::memcpy(s, st, 16);
    uint8_t* bf = s + kB;
    int last = -1;
    for (int i = 0; i < 6; ++i) {
        if (!((j.mask << i) & 0x80000000u)) continue;
        const ngb_mv_block_out& o = j.out.blk[i];
        last = i;
        if (j.intra) {
            if (o.has_long) {
                const uint32_t l[4] = {o.long_run, o.long_level, o.long_sign, o.long_len};
                std::memcpy(bf, l, 16);
            }
        } else {
            const uint32_t ret = uint32_t(o.last) == o.first_n ? uint32_t(o.last) : uint32_t(-o.last);
            const uint32_t f[6] = {o.long_run, o.long_level, o.long_sign, o.long_len, o.first_n, ret};
            std::memcpy(bf, f, 24);
        }
        s[kFlags + i] = j.out.flag[i];
        float* f = reinterpret_cast<float*>(s + kBlocks + 0x100 * i);  // checked not to meet anything else
        std::memset(f, 0, 256);
        if (j.intra) f[0] = o.dc;
        for (uint32_t k = 0; k < o.count; ++k) f[o.n[k]] = o.v[k];
    }
    if (j.intra) {
        const ngb_mv_block_out& o = j.out.blk[5];
        wr(bf, 0x10, 0);
        wr(bf, 0x14, uint32_t(-o.last));
        wr(bf, 0x1C, j.S + kBlocks + 0x500);
        wr(bf, 0x20, j.S + kQmatIntra);
        wr(bf, 0x28, j.S + kPred + 8);
        wr(bf, 0x2C, j.dct[1]);
        wr(bf, 0x30, 0);
        for (int k = 0; k < 3; ++k) wr(s, kPred + 4 * k, uint32_t(j.out.pred[k]));
    } else {
        if (last >= 0) wr(bf, 0x1C, j.S + kBlocks + 0x100 * uint32_t(last));
        wr(bf, 0x20, j.S + kQmatInter);
        wr(bf, 0x30, 1);
        wr(s, kStageMask, j.mask);
    }
    wr(bf, 0x24, rd(s, kQScale));

    // The IDCT stage.
    // Each IDCT rewrites the whole scratch: only the last block's first pass is left there, so only it is stored.
    float* scratch = reinterpret_cast<float*>(c.ptr(j.scratch, 256));
    int last_idct_block = -1;
    for (int i = 0; i < 6; ++i)
        if (((j.mask << i) & 0x80000000u) && j.out.flag[i]) last_idct_block = i;
    for (int i = 0; i < 6; ++i) {
        if (!((j.mask << i) & 0x80000000u)) continue;
        int16_t* o = reinterpret_cast<int16_t*>(c.ptr(j.outs[i], 128));
        last_idct = j.out.flag[i] ? 1 : 0;
        const float* f = reinterpret_cast<const float*>(s + kBlocks + 0x100 * i);
        if (j.out.flag[i]) {
            ngb_mv_idct(f, o, i == last_idct_block ? scratch : nullptr, j.consts);
            ecx = 0;
        } else {
            const int16_t v = ngb_mv_dc_value(f[0], j.zero, j.half);
            for (int k = 0; k < 64; ++k) std::memcpy(o + k, &v, 2);
            const uint32_t w = uint16_t(v);
            ecx = w << 16 | w;
            edx = w;
        }
    }
}

bool mb_intra_try(Call& c) {
    CoeffJob j;
    j.intra = true;
    j.mask = 0xFC000000u;
    if (!coeff_prepare(c, j)) return false;
    // 1 + six block functions + the stage wrapper and the stage + one IDCT or float-to-int helper per block.
    c.charge(15);
    uint32_t ecx = 0, edx = j.bits.pos;  // edx: the last block function's (its bit position)
    int last_idct = -1;
    coeff_commit(c, j, ecx, edx, last_idct);
    c.gpr[Call::EAX] = 0;
    c.gpr[Call::ECX] = 0xFFFFFFC0u;  // the stage wrapper's mask, shifted six times
    c.gpr[Call::EDX] = edx;
    // The published frame of the last block's helper: the IDCT's 120 bytes below the entry esp, the float-to-int
    // helper's 108 (this function's saves and stacked arguments, the stage wrapper, the stage's frame).
    c.gpr[Call::EBP] = c.gpr[Call::ESP] - (last_idct ? 120u : 108u);
    c.gpr[Call::ESP] += 4;
    return true;
}

bool mb_inter_try(Call& c) {
    CoeffJob j;
    j.intra = false;
    uint32_t pattern;
    if (!c.arg(0, j.S) || !c.get32(j.S + kPattern, pattern)) return c.no("args");
    j.mask = pattern << 2;
    if (!coeff_prepare(c, j)) return false;
    unsigned coded = 0;
    for (int i = 0; i < 6; ++i) coded += (j.mask << i) >> 31;
    c.charge(3 + 2 * coded);
    uint32_t ecx = j.scratch, edx = j.S + kFlags;
    int last_idct = -1;
    coeff_commit(c, j, ecx, edx, last_idct);
    if (last_idct >= 0) c.gpr[Call::EBP] = c.gpr[Call::ESP] - (last_idct ? 68u : 56u);  // as above, one level up
    c.will_write(c.gpr[Call::ESP] + 4, 4);
    const uint32_t slot = j.S + kQmatIntra;  // the block pointer it walks in its argument slot, after six blocks
    std::memcpy(c.ptr(c.gpr[Call::ESP] + 4, 4), &slot, 4);
    c.gpr[Call::EAX] = 0;
    c.gpr[Call::ECX] = ecx;
    c.gpr[Call::EDX] = edx;
    c.gpr[Call::ESP] += 4;
    return true;
}

// ---- reconstruction ----

// The six destinations from the current picture's planes and two offsets (first chroma, second chroma, luma TL, TR,
// BL, BR).
void destinations(const uint8_t* s, uint32_t coff, uint32_t loff, uint32_t dst[6]) {
    dst[0] = rd(s, kCurPlanes) + coff;
    dst[1] = rd(s, kCurPlanes + 4) + coff;
    dst[2] = rd(s, kCurPlanes + 8) + loff;
    dst[3] = dst[2] + 8;
    dst[4] = dst[2] + uint32_t(rd16s(s, kCurLStride)) * 8u;
    dst[5] = dst[4] + 8;
}

// The destination rows (writes): host pointers and strides, and three hulls. The two chroma blocks are one 8x8
// hull each; the four luma blocks tile one 16x16 area (destinations() puts them at +0, +8, +8 rows, +8 rows + 8),
// so with all four at the picture's luma stride, at least 16, their rows are disjoint and the area is one hull. The
// hulls must not meet one another or `others` (what the reconstruction reads or writes while it stores rows). Any
// other layout declines.
bool dest_rows(Call& c, const uint8_t* s, const uint32_t dst[6], const Span* others, unsigned n, uint8_t** p,
               ptrdiff_t* stride) {
    const int32_t ls = rd16s(s, kCurLStride);
    for (int b = 0; b < 6; ++b) {
        const int32_t st = int32_t(rd(s, kList + 8 + 8 * b));
        if (st < 8 && st > -8) return false;
        if (b >= 2 && (st != ls || (st < 16 && st > -16))) return false;
        stride[b] = st;
    }
    Span h[3];
    if (!hull_of(c, dst[0], int32_t(stride[0]), 8, h[0]) || !hull_of(c, dst[1], int32_t(stride[1]), 8, h[1]) ||
        !hull_of(c, dst[2], ls, 16, h[2], 16))
        return false;
    if (h[0].meets(h[1]) || h[0].meets(h[2]) || h[1].meets(h[2])) return false;
    for (const Span& x : h)
        for (unsigned i = 0; i < n; ++i)
            if (x.meets(others[i])) return false;
    for (int b = 0; b < 6; ++b) p[b] = c.ptr(dst[b], 8);
    return true;
}

bool mb_recon_intra_try(Call& c) {
    uint32_t S;
    const uint8_t* s;
    if (!c.arg(0, S) || !(s = c.ptr(S, kSize))) return c.no("args");
    const uint32_t tab = rd(s, 0x40);
    // Static: the int16 blocks, the clamp table and the object's fields it reads; the list it writes.
    static Memo<2, 3> memo;
    const uint32_t key[2] = {S, tab};
    const auto* known = memo.find(key);
    if (!known) {
        Ranges r;
        r.add(c, S + kRecIntraBlocks, 768, false);
        r.add(c, tab - 0x8000u, 0x10000u, false);
        r.add(c, S + kList + 4, 48, true);
        r.add(c, S + 0x40, 4, false);
        r.add(c, S + kCurPlanes, 0x10, false);
        r.add(c, S + kRow, 8, false);
        if (!r.disjoint()) return c.no("overlap");
        auto& e = memo.put(key);
        for (unsigned i = 0; i < 3; ++i) e.span[i] = r.r[i];
        known = &e;
    }
    const int32_t cs = rd16s(s, kCurCStride), ls = rd16s(s, kCurLStride);
    const uint32_t row = rd(s, kRow), col = rd(s, kCol);
    const uint32_t coff = uint32_t(cs) * (row * 8u) + col * 8u, loff = (row * 16u) * uint32_t(ls) + col * 16u;
    uint32_t dst[6];
    destinations(s, coff, loff, dst);
    uint8_t* p[6];
    ptrdiff_t stride[6];
    if (!dest_rows(c, s, dst, known->span, 3, p, stride)) return c.no("dst");
    alignas(8) int16_t blocks[384];
    std::memcpy(blocks, s + kRecIntraBlocks, 768);
    const uint8_t* t = c.ptr(tab, 1);

    c.charge(2);
    for (int b = 0; b < 6; ++b) {
        c.will_write(S + kList + 4 + 8 * b, 4);
        for (int y = 0; y < 8; ++y) c.will_write(dst[b] + uint32_t(y) * uint32_t(stride[b]), 8);
    }
    uint8_t* sw = c.ptr(S, kSize);
    for (int b = 0; b < 6; ++b) wr(sw, kList + 4 + 8 * b, dst[b]);
    ngb_mv_recon_intra(blocks, t, p, stride);
    c.gpr[Call::EAX] = dst[5] + 8u * uint32_t(stride[5]);
    c.gpr[Call::ECX] = S + kRecIntraBlocks + 768;
    c.gpr[Call::EDX] = (uint32_t(int32_t(blocks[381])) & 0xFFFFFF00u) | t[blocks[383]];
    c.gpr[Call::ESP] += 4;
    return true;
}

// One direction's prediction: the plan, the source areas, the six predictions into a host buffer.
struct Dir {
    uint32_t ref;     // reference descriptor (S+0x264 or S+0x274)
    uint32_t motion;  // motion record (S+0x2F0 or S+0x314)
    uint32_t pb;      // the guest prediction buffer it fills
    ngb_mv_mb_plan plan;
    int kind_c, kind_l;  // 0 copy, 1 horizontal, 2 vertical, 3 both
    uint32_t src[6], src2[6];
    int32_t cs, ls;
    alignas(8) uint8_t pred[384];
};

// The plan and the sources. Every source row a prediction reads lies in one of three areas: each chroma block's 9
// rows of 10 bytes from its first source, the luma macroblock's 17 rows of 18 bytes (a second source is one row and
// at most one byte further). Each area must be plain RAM and must not meet `writes` (what the call writes before or
// while it reads them).
bool dir_prepare(Call& c, const uint8_t* s, Dir& d, const Span* writes, unsigned nw) {
    const Binding& b = binding();
    const uint8_t* m = c.ptr(d.ref, 0x10);
    const uint8_t* mo = c.ptr(d.motion + 0x18, 8);
    if (!m || !mo) return false;
    d.cs = rd16s(m, 0xC);
    d.ls = rd16s(m, 0xE);
    const int32_t vx = int32_t(rd(mo, 0)), vy = int32_t(rd(mo, 4));
    const uint32_t q = rd(s, kQ);
    if (q > 1) return false;
    ngb_mv_mb_plan_of(int32_t(rd(s, kRow)), int32_t(rd(s, kCol)), d.cs, d.ls, vx, vy, q, &d.plan);
    const uint8_t* tab = c.ptr(b.fn_table, 32);
    int kind[2] = {-1, -1};
    const uint32_t idx[2] = {d.plan.chroma_fn, d.plan.luma_fn};
    for (int k = 0; k < 2; ++k) {
        const uint32_t fn = rd(tab, 4 * idx[k]);
        for (int f = 0; f < 4; ++f)
            if (fn == b.pred_fn[f]) kind[k] = f;
        if (kind[k] < 0) return false;
    }
    d.kind_c = kind[0];
    d.kind_l = kind[1];
    // Sources: first chroma, second chroma (stride cs), then the luma quarters (stride ls).
    for (int k = 0; k < 2; ++k) {
        d.src[k] = rd(m, 4 * k) + d.plan.chroma_src;
        d.src2[k] = d.src[k] + uint32_t(d.cs) + d.plan.chroma_extra;
    }
    d.src[2] = rd(m, 8) + d.plan.luma_src;
    d.src2[2] = d.src[2] + uint32_t(d.ls) + d.plan.luma_extra;
    d.src[3] = d.src[2] + 8;
    d.src2[3] = d.src2[2] + 8;
    d.src[4] = d.src[3] + uint32_t(d.ls) * 8u - 8u;
    d.src2[4] = d.src2[3] + uint32_t(d.ls) * 8u - 8u;
    d.src[5] = d.src[4] + 8;
    d.src2[5] = d.src2[4] + 8;
    if ((d.cs < 8 && d.cs > -8) || (d.ls < 16 && d.ls > -16)) return false;
    Span a[3];
    if (!hull_of(c, d.src[0], d.cs, 10, a[0], 9) || !hull_of(c, d.src[1], d.cs, 10, a[1], 9) ||
        !hull_of(c, d.src[2], d.ls, 18, a[2], 17))
        return false;
    for (const Span& x : a)
        for (unsigned i = 0; i < nw; ++i)
            if (x.meets(writes[i])) return false;
    return true;
}

void dir_run(Call& c, Dir& d) {
    for (int blk = 0; blk < 6; ++blk) {
        const int kd = blk < 2 ? d.kind_c : d.kind_l;
        const ptrdiff_t st = blk < 2 ? d.cs : d.ls;
        uint8_t* o = d.pred + 64 * blk;
        // The first row's host pointer; the other rows follow at the stride (their area was checked as plain RAM).
        const uint8_t* a = c.ptr(d.src[blk], 1);
        switch (kd) {
            case 0: ngb_mv_pred_copy(o, a, st); break;
            case 1: ngb_mv_pred_h(o, a, st); break;
            case 2: ngb_mv_pred_v(o, a, c.ptr(d.src2[blk], 1), st); break;
            default: ngb_mv_pred_hv(o, a, c.ptr(d.src2[blk], 1), st); break;
        }
    }
}

// The prediction job's fields after a direction's six predictions (+0x18 destination, +0x20 stride, +0x24 and +0x28
// sources, as the last (luma bottom-right) prediction left them).
void job_fields(uint8_t* s, const Dir& d) {
    wr(s, kPredJob + 0x18, d.pb + 0x140);
    wr(s, kPredJob + 0x20, uint32_t(d.ls));
    wr(s, kPredJob + 0x24, d.src[5]);
    wr(s, kPredJob + 0x28, d.src2[5]);
}

template <int kKind>  // 0 forward, 1 backward, 2 both
bool mb_inter_recon_try(Call& c) {
    const Binding& bd = binding();
    if (!bd.ok) return c.no("binding");
    uint32_t S;
    const uint8_t* s;
    if (!c.arg(0, S) || !(s = c.ptr(S, kSize))) return c.no("args");
    Dir d[2];
    constexpr int nd = kKind == 2 ? 2 : 1;
    d[0].ref = S + (kKind == 1 ? kRefBwd : kRefFwd);
    d[0].motion = S + (kKind == 1 ? kMotionBwd : kMotionFwd);
    d[0].pb = rd(s, kRecon + 8);
    if (kKind == 2) {
        d[1].ref = S + kRefBwd;
        d[1].motion = S + kMotionBwd;
        d[1].pb = rd(s, kRecon + 12);
    }
    const uint32_t tab = rd(s, kRecon), res = rd(s, kRecon + 4), coded = rd(s, kPattern);
    // Static: the object's fields read, the function table, the clamp table, the residual; the prediction
    // buffer(s), the prediction job's fields and the list written. Kept: what the per-call areas are checked against
    // (writes for the sources; the reconstruction's inputs and the list for the destinations).
    static Memo<5, 7> memo;
    const uint32_t key[5] = {S, d[0].pb, kKind == 2 ? d[1].pb : 0u, tab, res};
    const auto* known = memo.find(key);
    if (!known) {
        Ranges r;
        r.add(c, d[0].pb, 384, true);
        if (kKind == 2) r.add(c, d[1].pb, 384, true);
        r.add(c, S + kPredJob + 0x18, 4, true);
        r.add(c, S + kPredJob + 0x20, 12, true);
        r.add(c, S + kList + 4, 48, true);
        r.add(c, res, 768, false);
        r.add(c, tab - 0x8000u, 0x10000u + 256, false);
        r.add(c, S + kRecon, 0x10, false);
        r.add(c, S + kQ, 4, false);
        r.add(c, S + kRefFwd, 0x20, false);
        r.add(c, S + kCurPlanes, 0x10, false);
        r.add(c, S + kMotionFwd + 0x18, 8, false);
        r.add(c, S + kMotionBwd + 0x18, 8, false);
        r.add(c, S + kRow, 8, false);
        r.add(c, S + kPattern, 4, false);
        r.add(c, bd.fn_table, 32, false);
        if (!r.disjoint()) return c.no("overlap");
        auto& e = memo.put(key);
        const unsigned w = kKind == 2 ? 5 : 4;  // the written ranges come first
        for (unsigned i = 0; i < 7; ++i) e.span[i] = i < w ? r.r[i] : i < 5 ? Span{} : r.r[w + i - 5];
        known = &e;
    }
    // known->span: [0..4] the writes (second buffer empty for one direction), [5] residual, [6] clamp table.
    for (int k = 0; k < nd; ++k)
        if (!dir_prepare(c, s, d[k], known->span, 5)) return c.no("prediction");
    const Dir& last = d[nd - 1];
    uint32_t dst[6];
    destinations(s, last.plan.chroma_off, last.plan.luma_off, dst);
    uint8_t* p[6];
    ptrdiff_t stride[6];
    if (!dest_rows(c, s, dst, known->span, 7, p, stride)) return c.no("dst");

    c.charge(kKind == 2 ? 16 : 9);
    for (int k = 0; k < nd; ++k) {
        dir_run(c, d[k]);
        c.will_write(d[k].pb, 384);
        std::memcpy(c.ptr(d[k].pb, 384), d[k].pred, 384);
    }
    uint8_t* sw = c.ptr(S, kSize);
    c.will_write(S + kPredJob + 0x18, 4);
    c.will_write(S + kPredJob + 0x20, 12);
    job_fields(sw, last);
    for (int b = 0; b < 6; ++b) {
        c.will_write(S + kList + 4 + 8 * b, 4);
        for (int y = 0; y < 8; ++y) c.will_write(dst[b] + uint32_t(y) * uint32_t(stride[b]), 8);
    }
    for (int b = 0; b < 6; ++b) wr(sw, kList + 4 + 8 * b, dst[b]);
    alignas(8) int16_t rs[384];
    std::memcpy(rs, c.ptr(res, 768), 768);
    ngb_mv_recon_inter(c.ptr(tab, 1), rs, d[0].pred, kKind == 2 ? d[1].pred : nullptr, coded, p, stride);
    c.gpr[Call::EAX] = 0;
    c.gpr[Call::ECX] = d[0].pb + 384;
    c.gpr[Call::EDX] = S + kList + 52;
    c.gpr[Call::ESP] += 4;
    return true;
}

int s_intra_re = 0, s_inter_re = 0, s_rintra_re = 0, s_fwd_re = 0, s_bwd_re = 0, s_bidir_re = 0;

}  // namespace

extern "C" int ngb_mv_mb_intra_hook(void) {
    return ngb::mv::run<mb_intra_try>(ngb::mv::kMbIntra, "MovieMbIntra", &s_intra_re);
}
extern "C" int ngb_mv_mb_inter_hook(void) {
    return ngb::mv::run<mb_inter_try>(ngb::mv::kMbInter, "MovieMbInter", &s_inter_re);
}
extern "C" int ngb_mv_mb_recon_intra_hook(void) {
    return ngb::mv::run<mb_recon_intra_try>(ngb::mv::kMbReconIntra, "MovieMbReconIntra", &s_rintra_re);
}
extern "C" int ngb_mv_mb_fwd_hook(void) {
    return ngb::mv::run<mb_inter_recon_try<0>>(ngb::mv::kMbFwd, "MovieMbFwd", &s_fwd_re);
}
extern "C" int ngb_mv_mb_bwd_hook(void) {
    return ngb::mv::run<mb_inter_recon_try<1>>(ngb::mv::kMbBwd, "MovieMbBwd", &s_bwd_re);
}
extern "C" int ngb_mv_mb_bidir_hook(void) {
    return ngb::mv::run<mb_inter_recon_try<2>>(ngb::mv::kMbBidir, "MovieMbBidir", &s_bidir_re);
}
#endif
