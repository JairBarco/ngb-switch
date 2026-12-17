// SPDX-License-Identifier: GPL-3.0-or-later
// Movie kernel: colour conversion (ADR 0037). Table-driven YCbCr 4:2:0 to 32-bit pixels, as described in
// ngb_mv_kernels.h, and its hook (hooks.json symbol "MovieColourConvert", hook ngb_mv_colour_hook).
//
// The hooked function's contract (cdecl, five dword arguments; local behaviour notes, our own words):
//   a0  plane descriptor: +0 luma, +4 first chroma, +8 second chroma (bases), +0xC luma row stride,
//       +0x10 and +0x14 the two chroma advances per row pair
//   a1  {output base, width, height}; it converts width/2 x height/2 chroma samples (signed halves)
//   a2  the three tables (luma, first chroma, second chroma), 0x800 bytes each
//   a3  offset of a pair's second output row; a4  output advance per row pair
// It first records a tag object in a game variable (data.json names "mv_colour_tag_slot" and "mv_colour_tag"),
// through one nested call (two function entries in all). It leaves its own argument slots holding its final
// cursors: a0 = last pair's second row + a4, a1 = last pair's first row + a4, a2 = 0, a3 = a4. On return eax = 0,
// ecx = the chroma index it stopped at (8 per group), edx = 0xFF, and the published frame pointer left at its own
// frame (entry esp - 4), as a lifted function with a standard frame leaves it.
#include "ngb_mv.hpp"
#include "ngb_mv_kernels.h"

#include <cstring>

#if (defined(__aarch64__) || defined(_M_ARM64)) && !defined(NGB_MV_NO_NEON)
#include <arm_neon.h>
#define NGB_MV_NEON 1
#endif

namespace {

#if NGB_MV_NEON
// Lanes are added as unsigned 16-bit (wrapping; GCC's signed vector add is C signed arithmetic, so UBSan would
// flag the wraps the guest relies on) and read back as signed for the shift.
inline uint16x4_t entry(const uint8_t* tab, unsigned i) { return vld1_u16(reinterpret_cast<const uint16_t*>(tab + 8u * i)); }
// Two pixels (luma l0, l1) sharing one chroma sum: 8 output bytes.
inline uint8x8_t two_pixels(uint16x4_t base, const uint8_t* tab, uint8_t l0, uint8_t l1) {
    const uint16x8_t p = vcombine_u16(vadd_u16(base, entry(tab, l0)), vadd_u16(base, entry(tab, l1)));
    return vqshrun_n_s16(vreinterpretq_s16_u16(p), 6);
}
#else
inline int16_t lane(const uint8_t* e, unsigned i) {
    return int16_t(uint16_t(e[2 * i] | (e[2 * i + 1] << 8)));
}
inline void pixel(uint8_t* out, const uint8_t* t1, const uint8_t* t2, const uint8_t* t0) {
    for (unsigned i = 0; i < 4; ++i) {
        const int16_t s = int16_t(uint16_t(lane(t1, i) + lane(t2, i) + lane(t0, i)));
        const int v = s >> 6;
        out[i] = uint8_t(v < 0 ? 0 : v > 255 ? 255 : v);
    }
}
#endif

}  // namespace

extern "C" void ngb_mv_colour(const ngb_mv_colour_job* j) {
    const uint8_t* t0 = j->tab;
    const uint8_t* t1 = j->tab + 0x800;
    const uint8_t* t2 = j->tab + 0x1000;
    const uint32_t n = j->groups * 8u;
    for (uint32_t p = 0; p < j->pairs; ++p) {
        const uint8_t* y0 = j->luma + ptrdiff_t(p) * 2 * j->luma_stride;
        const uint8_t* y1 = y0 + j->luma_stride;
        const uint8_t* ca = j->ca + ptrdiff_t(p) * j->ca_adv;
        const uint8_t* cb = j->cb + ptrdiff_t(p) * j->cb_adv;
        uint8_t* d0 = j->dst + ptrdiff_t(p) * j->dst_adv;
        uint8_t* d1 = d0 + j->dst_row1;
        for (uint32_t c = 0; c < n; ++c) {
#if NGB_MV_NEON
            const uint16x4_t base = vadd_u16(entry(t1, ca[c]), entry(t2, cb[c]));
            vst1_u8(d0 + 8 * c, two_pixels(base, t0, y0[2 * c], y0[2 * c + 1]));
            vst1_u8(d1 + 8 * c, two_pixels(base, t0, y1[2 * c], y1[2 * c + 1]));
#else
            const uint8_t* e1 = t1 + 8u * ca[c];
            const uint8_t* e2 = t2 + 8u * cb[c];
            pixel(d0 + 8 * c, e1, e2, t0 + 8u * y0[2 * c]);
            pixel(d0 + 8 * c + 4, e1, e2, t0 + 8u * y0[2 * c + 1]);
            pixel(d1 + 8 * c, e1, e2, t0 + 8u * y1[2 * c]);
            pixel(d1 + 8 * c + 4, e1, e2, t0 + 8u * y1[2 * c + 1]);
#endif
        }
    }
}

#ifndef NGB_MV_KERNEL_ONLY  // unit tests (tests/recomp_rt/test_mv.cpp) build the stage alone
namespace {

using ngb::mv::Call;

int s_reentry = 0;

// [lo, hi) spans of guest ranges by canonical offset, for the overlap check.
struct Span {
    uint32_t lo = 0xFFFFFFFFu, hi = 0;
    // va must have passed Call::ptr: its canonical offset is the one compared.
    void add(const Call& c, uint32_t va, uint32_t len) {
        uint32_t off = 0;
        c.canon(va, len, off);
        if (off < lo) lo = off;
        if (off + len > hi) hi = off + len;
    }
    bool meets(const Span& o) const { return lo < o.hi && o.lo < hi; }
};

bool colour_try(Call& c) {
    uint32_t a[5];
    for (unsigned i = 0; i < 5; ++i)
        if (!c.arg(i, a[i])) return c.no("args");
    uint32_t slot = 0, tag = 0;
    if (!Call::data("mv_colour_tag_slot", slot) || !Call::data("mv_colour_tag", tag) || !c.ptr(slot, 4))
        return c.no("binding");
    if (!c.ptr(a[0], 0x18) || !c.ptr(a[1], 12) || !c.ptr(a[2], 0x1800)) return c.no("args");
    const uint32_t luma = c.rd32(a[0]), ca = c.rd32(a[0] + 4), cb = c.rd32(a[0] + 8);
    const uint32_t stride = c.rd32(a[0] + 0xC), ca_adv = c.rd32(a[0] + 0x10), cb_adv = c.rd32(a[0] + 0x14);
    const uint32_t dst = c.rd32(a[1]);
    const int32_t hw = int32_t(c.rd32(a[1] + 4)) / 2, hh = int32_t(c.rd32(a[1] + 8)) / 2;
    if (hw < 1 || hh < 1) return c.no("size");  // the guest's loops are do-while: a count below one is not ours to model
    const uint32_t groups = (uint32_t(hw) + 7u) / 8u, pairs = uint32_t(hh);
    const uint32_t row1 = a[3], adv = a[4];
    // The output rows must not overlap one another (the guest writes them in an order we do not reproduce).
    if (int32_t(row1) < int32_t(64 * groups) || int32_t(adv) < int32_t(row1 + 64 * groups)) return c.no("rows");
    // Each buffer as one span (its rows can interleave with another buffer's; spans only decline more often):
    // the output must not meet any input, the tag slot (written first) no input or output, the argument slots
    // (rewritten as the guest's loop goes) not the output.
    Span tab, sl, sa, sb, out, tagspan, args;
    tab.add(c, a[2], 0x1800);
    for (uint32_t p = 0; p < pairs; ++p) {
        const uint32_t y0 = luma + 2 * p * stride, y1 = y0 + stride;
        const uint32_t pa = ca + p * ca_adv, pb = cb + p * cb_adv;
        const uint32_t d0 = dst + p * adv, d1 = d0 + row1;
        if (!c.ptr(y0, 16 * groups) || !c.ptr(y1, 16 * groups) || !c.ptr(pa, 8 * groups) || !c.ptr(pb, 8 * groups) ||
            !c.ptr(d0, 64 * groups) || !c.ptr(d1, 64 * groups))
            return c.no("range");
        sl.add(c, y0, 16 * groups);
        sl.add(c, y1, 16 * groups);
        sa.add(c, pa, 8 * groups);
        sb.add(c, pb, 8 * groups);
        out.add(c, d0, 64 * groups);
        out.add(c, d1, 64 * groups);
    }
    tagspan.add(c, slot, 4);
    if (!c.ptr(c.gpr[Call::ESP] + 4, 16)) return c.no("args");
    args.add(c, c.gpr[Call::ESP] + 4, 16);
    const Span* inputs[4] = {&tab, &sl, &sa, &sb};
    for (const Span* in : inputs)
        if (out.meets(*in) || tagspan.meets(*in)) return c.no("overlap");
    if (out.meets(tagspan) || out.meets(args)) return c.no("overlap");

    c.charge(2);
    c.will_write(slot, 4);
    std::memcpy(c.ptr(slot, 4), &tag, 4);
    for (uint32_t p = 0; p < pairs; ++p) {
        c.will_write(dst + p * adv, 64 * groups);
        c.will_write(dst + p * adv + row1, 64 * groups);
    }
    ngb_mv_colour_job j;
    j.tab = c.ptr(a[2], 0x1800);
    j.luma = c.ptr(luma, 1);
    j.luma_stride = ptrdiff_t(int32_t(stride));
    j.ca = c.ptr(ca, 1);
    j.ca_adv = ptrdiff_t(int32_t(ca_adv));
    j.cb = c.ptr(cb, 1);
    j.cb_adv = ptrdiff_t(int32_t(cb_adv));
    j.dst = c.ptr(dst, 1);
    j.dst_row1 = ptrdiff_t(int32_t(row1));
    j.dst_adv = ptrdiff_t(int32_t(adv));
    j.groups = groups;
    j.pairs = pairs;
    ngb_mv_colour(&j);

    const uint32_t end0 = dst + pairs * adv;
    const uint32_t slots[4] = {end0 + row1, end0, 0u, adv};
    c.will_write(c.gpr[Call::ESP] + 4, 16);
    std::memcpy(c.ptr(c.gpr[Call::ESP] + 4, 16), slots, 16);
    c.gpr[Call::EAX] = 0;
    c.gpr[Call::ECX] = 8 * groups;
    c.gpr[Call::EDX] = 0xFF;
    c.gpr[Call::EBP] = c.gpr[Call::ESP] - 4;  // the published frame pointer is left at the callee's frame, as lifted
    c.gpr[Call::ESP] += 4;
    return true;
}

}  // namespace

extern "C" int ngb_mv_colour_hook(void) {
    return ngb::mv::run(ngb::mv::kColour, "MovieColourConvert", colour_try, &s_reentry);
}
#endif
