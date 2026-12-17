// SPDX-License-Identifier: GPL-3.0-or-later
// Movie kernels: motion-compensated prediction and block reconstruction (ADR 0037), as described in
// ngb_mv_kernels.h, and their hooks.
//
// The hooked functions' contracts (local behaviour notes, our own words). A macroblock's six 8x8 blocks (four luma,
// two chroma) go to six (destination, stride) pairs found at edx + 4. T is the game's byte lookup table that
// clamps a sum to a pixel (read from guest memory; the index is signed).
//   "MovieReconIntra"  registers: ecx six int16 blocks, esi T, edx the pairs. out = T[v]. Returns with eax = the
//       last block's destination + 8 strides, ecx past the blocks, edx = the last row's sixth sample sign-extended
//       with its low byte replaced by the eighth sample's pixel; ebx, ebp, edi as they were.
//   "MovieReconInter"  eax -> {T, residual blocks, prediction}, edx the pairs, one stack argument: the coded flags
//       (block i coded when bit 31 is set after i left shifts). Not coded: the prediction is copied; coded:
//       out = T[pred + res]. Returns with eax = 0, ecx past the predictions, edx past the pairs, and the flags
//       argument slot shifted left by 6.
//   "MovieReconBidir"  eax -> {T, residual, prediction A, prediction B}; as above with (A + B + 1) >> 1 as the
//       prediction; ecx past prediction A.
//   "MoviePredHalfHV"  cdecl, one argument -> {+0x18 destination (8x8 bytes), +0x20 source stride, +0x24 row,
//       +0x28 the row below}: dst = (a + b + c + d + 2) >> 2 of the four neighbours. Returns with eax and ecx past
//       the eight source rows and edx the last pixel.
// Each is one function entry with no calls.
#include "ngb_mv.hpp"
#include "ngb_mv_kernels.h"

#include <cstring>

#if (defined(__aarch64__) || defined(_M_ARM64)) && !defined(NGB_MV_NO_NEON)
#include <arm_neon.h>
#define NGB_MV_NEON 1
#endif

namespace {
// The clamp table's plain shape over the indices a pixel sum usually takes: tab[i] = 0 for i in -256..-1, i for
// 0..255, 255 for 256..511. When the game's table has it (compared on every call), a row whose eight indices all
// lie in -256..511 is the saturating narrow of the indices; any other row (or table) takes the lookups.
struct ClampShape {
    uint8_t b[768];
    ClampShape() {
        for (int i = 0; i < 768; ++i) b[i] = uint8_t(i < 256 ? 0 : i < 512 ? i - 256 : 255);
    }
};
bool clamp_shape(const uint8_t* tab) {
    static const ClampShape k;
    return std::memcmp(tab - 256, k.b, 768) == 0;
}
#if NGB_MV_NEON
inline bool in_shape(int16x8_t v) {
    return vminvq_s16(v) >= -256 && vmaxvq_s16(v) <= 511;
}
#endif
}  // namespace

extern "C" void ngb_mv_recon_intra(const int16_t* blocks, const uint8_t* tab, uint8_t* const* dst,
                                   const ptrdiff_t* stride) {
#if NGB_MV_NEON
    const bool shape = clamp_shape(tab);
#endif
    for (int b = 0; b < 6; ++b)
        for (int r = 0; r < 8; ++r) {
            const int16_t* s = blocks + 64 * b + 8 * r;
            uint8_t* o = dst[b] + r * stride[b];
#if NGB_MV_NEON
            if (shape) {
                const int16x8_t v = vld1q_s16(s);
                if (in_shape(v)) {
                    vst1_u8(o, vqmovun_s16(v));
                    continue;
                }
            }
#endif
            for (int x = 0; x < 8; ++x) o[x] = tab[s[x]];
        }
}

extern "C" void ngb_mv_recon_inter(const uint8_t* tab, const int16_t* res, const uint8_t* pa, const uint8_t* pb,
                                   uint32_t coded, uint8_t* const* dst, const ptrdiff_t* stride) {
#if NGB_MV_NEON
    const bool shape = clamp_shape(tab);
#endif
    for (int b = 0; b < 6; ++b, coded <<= 1) {
        const uint8_t* a = pa + 64 * b;
        const uint8_t* c = pb ? pb + 64 * b : nullptr;
        const int16_t* s = res + 64 * b;
        for (int r = 0; r < 8; ++r) {
            uint8_t* o = dst[b] + r * stride[b];
            uint8_t p[8];
#if NGB_MV_NEON
            const uint8x8_t va = vld1_u8(a + 8 * r);
            const uint8x8_t vp = c ? vrhadd_u8(va, vld1_u8(c + 8 * r)) : va;  // (a + b + 1) >> 1 without overflow
            vst1_u8(p, vp);
            if (shape && (coded & 0x80000000u)) {
                // p + res, saturated to 16 bits: a saturated sum is outside -256..511 and takes the lookups.
                const int16x8_t sum = vqaddq_s16(vreinterpretq_s16_u16(vmovl_u8(vp)), vld1q_s16(s + 8 * r));
                if (in_shape(sum)) {
                    vst1_u8(o, vqmovun_s16(sum));
                    continue;
                }
            }
#else
            for (int x = 0; x < 8; ++x) p[x] = c ? uint8_t((a[8 * r + x] + c[8 * r + x] + 1) >> 1) : a[8 * r + x];
#endif
            if (coded & 0x80000000u) {
                for (int x = 0; x < 8; ++x) o[x] = tab[p[x] + s[8 * r + x]];
            } else {
                std::memcpy(o, p, 8);
            }
        }
    }
}

extern "C" void ngb_mv_pred_hv(uint8_t* dst, const uint8_t* a, const uint8_t* b, ptrdiff_t stride) {
    for (int r = 0; r < 8; ++r, a += stride, b += stride) {
#if NGB_MV_NEON
        const uint16x8_t s0 = vaddl_u8(vld1_u8(a), vld1_u8(b));
        const uint16x8_t s1 = vaddl_u8(vld1_u8(a + 1), vld1_u8(b + 1));
        vst1_u8(dst + 8 * r, vrshrn_n_u16(vaddq_u16(s0, s1), 2));  // (sum + 2) >> 2
#else
        for (int x = 0; x < 8; ++x) dst[8 * r + x] = uint8_t((a[x] + a[x + 1] + b[x] + b[x + 1] + 2) >> 2);
#endif
    }
}

extern "C" void ngb_mv_pred_copy(uint8_t* dst, const uint8_t* src, ptrdiff_t stride) {
    for (int r = 0; r < 8; ++r) std::memcpy(dst + 8 * r, src + r * stride, 8);
}

extern "C" void ngb_mv_pred_h(uint8_t* dst, const uint8_t* src, ptrdiff_t stride) {
    for (int r = 0; r < 8; ++r, src += stride) {
#if NGB_MV_NEON
        vst1_u8(dst + 8 * r, vrhadd_u8(vld1_u8(src), vld1_u8(src + 1)));
#else
        for (int x = 0; x < 8; ++x) dst[8 * r + x] = uint8_t((src[x] + src[x + 1] + 1) >> 1);
#endif
    }
}

extern "C" void ngb_mv_pred_v(uint8_t* dst, const uint8_t* a, const uint8_t* b, ptrdiff_t stride) {
    for (int r = 0; r < 8; ++r, a += stride, b += stride) {
#if NGB_MV_NEON
        vst1_u8(dst + 8 * r, vrhadd_u8(vld1_u8(a), vld1_u8(b)));
#else
        for (int x = 0; x < 8; ++x) dst[8 * r + x] = uint8_t((a[x] + b[x] + 1) >> 1);
#endif
    }
}

#ifndef NGB_MV_KERNEL_ONLY  // unit tests (tests/recomp_rt/test_mv.cpp) build the stages alone
namespace {

using ngb::mv::Call;

int s_intra_reentry = 0, s_inter_reentry = 0, s_bidir_reentry = 0, s_hv_reentry = 0;

struct Span {
    uint32_t lo, hi;
    bool meets(const Span& o) const { return lo < o.hi && o.lo < hi; }
};
Span span(const Call& c, uint32_t va, uint32_t len) {
    uint32_t off = 0;
    c.canon(va, len, off);
    return Span{off, off + len};
}

// The six (destination, stride) pairs at edx + 4: every row plain RAM, strides of at least 8 (rows of one block
// never overlap), and no row meeting any of the inputs.
bool pairs(Call& c, uint32_t list, const Span* inputs, unsigned n, uint8_t** dst, ptrdiff_t* stride) {
    if (!c.ptr(list + 4, 48)) return false;
    const Span ls = span(c, list + 4, 48);
    for (int b = 0; b < 6; ++b) {
        const uint32_t d = c.rd32(list + 4 + 8 * b), s = c.rd32(list + 8 + 8 * b);
        const int32_t si = int32_t(s);
        if (si < 8 && si > -8) return false;
        // The block's rows as one hull first (one check); row by row only when the hull meets an input.
        const uint32_t lo = si > 0 ? d : d + 7 * s, hull = uint32_t(7 * (si > 0 ? si : -si)) + 8;
        bool rows = true;
        if (c.ptr(lo, hull)) {
            const Span hs = span(c, lo, hull);
            rows = hs.meets(ls);
            for (unsigned i = 0; i < n && !rows; ++i) rows = hs.meets(inputs[i]);
        }
        if (rows) {
            for (int r = 0; r < 8; ++r) {
                const uint32_t row = d + uint32_t(r) * s;
                if (!c.ptr(row, 8)) return false;
                const Span rs = span(c, row, 8);
                if (rs.meets(ls)) return false;
                for (unsigned i = 0; i < n; ++i)
                    if (rs.meets(inputs[i])) return false;
            }
        }
        dst[b] = c.ptr(d, 8);
        stride[b] = ptrdiff_t(si);
    }
    return true;
}

void announce(Call& c, uint32_t list) {
    for (int b = 0; b < 6; ++b) {
        const uint32_t d = c.rd32(list + 4 + 8 * b), s = c.rd32(list + 8 + 8 * b);
        for (int r = 0; r < 8; ++r) c.will_write(d + uint32_t(r) * s, 8);
    }
}

// The table reaches signed 16-bit offsets around its base (plus a pixel for the inter forms).
bool table(Call& c, uint32_t tab, uint32_t extra, Span& s) {
    if (!c.ptr(tab - 0x8000u, 0x10000u + extra)) return false;
    s = span(c, tab - 0x8000u, 0x10000u + extra);
    return true;
}

bool intra_try(Call& c) {
    const uint32_t blocks = c.gpr[Call::ECX], tab = c.gpr[Call::ESI], list = c.gpr[Call::EDX];
    if (!c.ptr(blocks, 768)) return c.no("range");
    Span in[2];
    if (!table(c, tab, 0, in[1])) return c.no("table");
    in[0] = span(c, blocks, 768);
    uint8_t* dst[6];
    ptrdiff_t stride[6];
    if (!pairs(c, list, in, 2, dst, stride)) return c.no("dst");
    const int16_t* src = reinterpret_cast<const int16_t*>(c.ptr(blocks, 768));
    int16_t s[384];
    std::memcpy(s, src, 768);
    const uint8_t* t = c.ptr(tab, 1);

    c.charge(1);
    announce(c, list);
    ngb_mv_recon_intra(s, t, dst, stride);
    const uint32_t last_d = c.rd32(list + 4 + 40), last_s = c.rd32(list + 8 + 40);
    c.gpr[Call::EAX] = last_d + 8 * last_s;
    c.gpr[Call::ECX] = blocks + 768;
    c.gpr[Call::EDX] = (uint32_t(int32_t(s[383 - 2])) & 0xFFFFFF00u) | t[s[383]];
    c.gpr[Call::ESP] += 4;
    return true;
}

bool recon_try(Call& c, bool bidir) {
    const uint32_t st = c.gpr[Call::EAX], list = c.gpr[Call::EDX];
    if (!c.ptr(st, bidir ? 16 : 12)) return c.no("args");
    uint32_t flags;
    if (!c.arg(0, flags)) return c.no("args");
    const uint32_t tab = c.rd32(st), res = c.rd32(st + 4), pa = c.rd32(st + 8), pb = bidir ? c.rd32(st + 12) : 0;
    if (!c.ptr(res, 768) || !c.ptr(pa, 384) || (bidir && !c.ptr(pb, 384))) return c.no("range");
    Span in[6];
    if (!table(c, tab, 256, in[0])) return c.no("table");
    in[1] = span(c, res, 768);
    in[2] = span(c, pa, 384);
    in[3] = bidir ? span(c, pb, 384) : in[2];
    in[4] = span(c, st, bidir ? 16 : 12);
    in[5] = span(c, c.gpr[Call::ESP] + 4, 4);
    uint8_t* dst[6];
    ptrdiff_t stride[6];
    if (!pairs(c, list, in, 6, dst, stride)) return c.no("dst");
    alignas(8) int16_t r[384];
    alignas(8) uint8_t a[384], b[384];
    std::memcpy(r, c.ptr(res, 768), 768);
    std::memcpy(a, c.ptr(pa, 384), 384);
    if (bidir) std::memcpy(b, c.ptr(pb, 384), 384);

    c.charge(1);
    announce(c, list);
    ngb_mv_recon_inter(c.ptr(tab, 1), r, a, bidir ? b : nullptr, flags, dst, stride);
    c.will_write(c.gpr[Call::ESP] + 4, 4);
    const uint32_t shifted = flags << 6;
    std::memcpy(c.ptr(c.gpr[Call::ESP] + 4, 4), &shifted, 4);
    c.gpr[Call::EAX] = 0;
    c.gpr[Call::ECX] = pa + 384;
    c.gpr[Call::EDX] = list + 52;
    c.gpr[Call::ESP] += 4;
    return true;
}

bool inter_try(Call& c) { return recon_try(c, false); }
bool bidir_try(Call& c) { return recon_try(c, true); }

bool hv_try(Call& c) {
    uint32_t st;
    if (!c.arg(0, st) || !c.ptr(st, 0x2C)) return c.no("args");
    const uint32_t dst = c.rd32(st + 0x18), stride = c.rd32(st + 0x20), a = c.rd32(st + 0x24),
                   b = c.rd32(st + 0x28);
    if (!c.ptr(dst, 64)) return c.no("range");
    const Span out = span(c, dst, 64);
    for (int r = 0; r < 8; ++r) {
        const uint32_t ra = a + uint32_t(r) * stride, rb = b + uint32_t(r) * stride;
        if (!c.ptr(ra, 9) || !c.ptr(rb, 9)) return c.no("range");
        if (out.meets(span(c, ra, 9)) || out.meets(span(c, rb, 9))) return c.no("overlap");
    }
    if (out.meets(span(c, st, 0x2C))) return c.no("overlap");
    c.charge(1);
    c.will_write(dst, 64);
    uint8_t* o = c.ptr(dst, 64);
    ngb_mv_pred_hv(o, c.ptr(a, 9), c.ptr(b, 9), ptrdiff_t(int32_t(stride)));
    c.gpr[Call::EAX] = a + 8 * stride;
    c.gpr[Call::ECX] = b + 8 * stride;
    c.gpr[Call::EDX] = o[63];
    c.gpr[Call::ESP] += 4;
    return true;
}

// The three small predictions take one argument -> {+0x18 destination (8x8 contiguous), +0x20 source stride,
// +0x24 source, +0x28 second source (vertical average only)}. Each leaves its argument slot and the scratch
// registers as the guest's code does: copy: slot = destination, eax = stride, ecx = source, edx = destination;
// horizontal: slot = stride, eax = source + 7 strides, ecx = destination, edx = stride; vertical: the same with the
// first source.
enum class Pred { copy, h, v };
template <Pred kKind>
bool pred_try(Call& c) {
    uint32_t st;
    if (!c.arg(0, st) || !c.ptr(st, 0x2C) || !c.ptr(c.gpr[Call::ESP] + 4, 4)) return c.no("args");
    const uint32_t dst = c.rd32(st + 0x18), stride = c.rd32(st + 0x20), a = c.rd32(st + 0x24),
                   b = kKind == Pred::v ? c.rd32(st + 0x28) : 0;
    const uint32_t w = kKind == Pred::h ? 9 : 8;
    if (!c.ptr(dst, 64)) return c.no("range");
    const Span out = span(c, dst, 64);
    for (int r = 0; r < 8; ++r) {
        const uint32_t ra = a + uint32_t(r) * stride;
        if (!c.ptr(ra, w) || out.meets(span(c, ra, w))) return c.no("range");
        if (kKind == Pred::v) {
            const uint32_t rb = b + uint32_t(r) * stride;
            if (!c.ptr(rb, 8) || out.meets(span(c, rb, 8))) return c.no("range");
        }
    }
    if (out.meets(span(c, st, 0x2C)) || out.meets(span(c, c.gpr[Call::ESP] + 4, 4))) return c.no("overlap");
    c.charge(1);
    c.will_write(dst, 64);
    c.will_write(c.gpr[Call::ESP] + 4, 4);
    uint8_t* o = c.ptr(dst, 64);
    const ptrdiff_t s = ptrdiff_t(int32_t(stride));
    if (kKind == Pred::copy) ngb_mv_pred_copy(o, c.ptr(a, 8), s);
    else if (kKind == Pred::h) ngb_mv_pred_h(o, c.ptr(a, 9), s);
    else ngb_mv_pred_v(o, c.ptr(a, 8), c.ptr(b, 8), s);
    const uint32_t slot = kKind == Pred::copy ? dst : stride;
    std::memcpy(c.ptr(c.gpr[Call::ESP] + 4, 4), &slot, 4);
    if (kKind == Pred::copy) {
        c.gpr[Call::EAX] = stride;
        c.gpr[Call::ECX] = a;
        c.gpr[Call::EDX] = dst;
    } else {
        c.gpr[Call::EAX] = a + 7 * stride;
        c.gpr[Call::ECX] = dst;
        c.gpr[Call::EDX] = stride;
    }
    c.gpr[Call::ESP] += 4;
    return true;
}

int s_copy_reentry = 0, s_h_reentry = 0, s_v_reentry = 0;

}  // namespace

extern "C" int ngb_mv_pred_copy_hook(void) {
    return ngb::mv::run<pred_try<Pred::copy>>(ngb::mv::kMcCopy, "MoviePredCopy", &s_copy_reentry);
}
extern "C" int ngb_mv_pred_h_hook(void) {
    return ngb::mv::run<pred_try<Pred::h>>(ngb::mv::kMcHalfH, "MoviePredHalfH", &s_h_reentry);
}
extern "C" int ngb_mv_pred_v_hook(void) {
    return ngb::mv::run<pred_try<Pred::v>>(ngb::mv::kMcHalfV, "MoviePredHalfV", &s_v_reentry);
}

extern "C" int ngb_mv_recon_intra_hook(void) {
    return ngb::mv::run<intra_try>(ngb::mv::kMcIntra, "MovieReconIntra", &s_intra_reentry);
}
extern "C" int ngb_mv_recon_inter_hook(void) {
    return ngb::mv::run<inter_try>(ngb::mv::kMcInter, "MovieReconInter", &s_inter_reentry);
}
extern "C" int ngb_mv_recon_bidir_hook(void) {
    return ngb::mv::run<bidir_try>(ngb::mv::kMcBidir, "MovieReconBidir", &s_bidir_reentry);
}
extern "C" int ngb_mv_pred_hv_hook(void) {
    return ngb::mv::run<hv_try>(ngb::mv::kMcHalfHV, "MoviePredHalfHV", &s_hv_reentry);
}
#endif
