// SPDX-License-Identifier: GPL-3.0-or-later
// Native hooks for the hottest self-contained routines of gameplay (docs/perf/FRAME_BUDGET.md, "Hot-function hooks"),
// on the movie kernels' contract and gates (ADR 0037; ngb_mv.hpp): a hook does the whole call bit for bit as the
// lifted function would, or declines before it changes anything and the lifted body runs. The binding (which guest
// function) is in the local annotation set's hooks.json; nothing game-derived is here. Written from behaviour notes in
// our own words (instruction semantics of x86/x87 and the C runtime's documented conventions), never from lifted C or
// disassembly (RECOMP-3).
//
// Switches: NGB_HOT_HOOKS=off (runtime, all of them), NGB_MV_OFF=ftol (one), -DNGB_HOT_HOOKS=0 (build). G2:
// NGB_MV_DIFF=1 compares every call with the lifted function, including the x87 slots (ngb_mv.cpp, other_regs).
#include "ngb_hk.h"

#include "ngb_mv.hpp"
#include "ngb_rt.h"

#include <cmath>
#include <cstring>

// ---------------------------------------------------------------- pure stage (tests/recomp_rt/test_hk.cpp, G1)

namespace {

uint32_t f32_bits(float f) {
    uint32_t b;
    std::memcpy(&b, &f, 4);
    return b;
}

}  // namespace

extern "C" double ngb_hk_round24(double x) {
    // x87 precision control "single": the significand rounded to 24 bits, the exponent range kept. Inside float's
    // normal range that is a float conversion; outside it (float subnormals, beyond float's largest) the significand
    // is rounded on its own and the exponent put back.
    const double ax = std::fabs(x);
    if ((ax >= 1.1754943508222875e-38 && ax <= 3.4028234663852886e38) || ax == 0.0 || x != x || ax == INFINITY)
        return static_cast<double>(static_cast<float>(x));
    int e;
    const double m = std::frexp(x, &e);
    return std::ldexp(static_cast<double>(static_cast<float>(m)), e);
}

namespace {
inline int64_t fist64(double x, uint16_t control) {
    // A 64-bit x87 integer store: round with the control word's rounding field, then the integer-indefinite value
    // for NaN, infinities and anything outside the signed 64-bit range.
    double r;
    switch ((control >> 10) & 3u) {
    case 0: r = std::nearbyint(x); break;  // to nearest, ties to even (the host's default mode)
    case 1: r = std::floor(x); break;
    case 2: r = std::ceil(x); break;
    default: r = std::trunc(x); break;
    }
    if (!(r >= -9223372036854775808.0 && r < 9223372036854775808.0)) return INT64_MIN;
    return static_cast<int64_t>(r);
}

inline void ftol(double x, uint16_t control, ngb_hk_ftol_out* o) {
    o->in_single = f32_bits(static_cast<float>(x));
    const int64_t rounded = fist64(x, control);
    o->rounded = rounded;
    o->rounded_d = static_cast<double>(rounded);
    const uint32_t lo = static_cast<uint32_t>(rounded), hi = static_cast<uint32_t>(static_cast<uint64_t>(rounded) >> 32);
    if (lo == 0 && (hi & 0x7FFFFFFFu) == 0) {
        // 0 or the integer-indefinite value: returned as rounded, no correction.
        o->corrected = false;
        o->result = rounded;
        return;
    }
    o->corrected = true;
    const uint32_t sign_word = lo != 0 ? o->in_single : hi;
    const double diff = (control & 0x300u) ? x - o->rounded_d : ngb_hk_round24(x - o->rounded_d);
    o->diff = diff;
    o->diff_single = f32_bits(static_cast<float>(diff));
    uint64_t r = static_cast<uint64_t>(rounded);
    if (sign_word & 0x80000000u) {
        // Negative input: the rounding went toward minus infinity when the difference is positive and non-zero.
        const uint32_t c = o->diff_single ^ 0x80000000u;
        o->ecx = c + 0x7FFFFFFFu;
        r += c > 0x80000000u ? 1u : 0u;  // the carry out of that 32-bit add
    } else {
        const uint32_t c = o->diff_single;
        o->ecx = c + 0x7FFFFFFFu;
        r -= c > 0x80000000u ? 1u : 0u;
    }
    o->result = static_cast<int64_t>(r);
}
}  // namespace

extern "C" int64_t ngb_hk_fist64(double x, uint16_t control) { return fist64(x, control); }
extern "C" void ngb_hk_ftol(double x, uint16_t control, ngb_hk_ftol_out* o) { ftol(x, control, o); }

// ---------------------------------------------------------------- the hook

#ifndef NGB_HK_STAGE_ONLY  // unit tests build the stage alone
namespace {

using ngb::mv::Call;

int s_reentry = 0;
ngb_rt_x87 s_x87;
int s_x87_ok = -1;

void put32(uint8_t* p, uint32_t v) { std::memcpy(p, &v, 4); }

// Does the call once the stack is known to be plain RAM: fp is the saved-ebp slot (esp0-4), sp the 16-aligned
// scratch below it; gpr in the lifter's order (eax ecx edx esp ebx esi edi ebp).
inline void ftol_apply(uint32_t* gpr, uint8_t* fp, uint8_t* sp, uint32_t frame) {
    const int top = *s_x87.top & 7;
    ngb_hk_ftol_out o;
    ftol(s_x87.stack[top], *s_x87.control, &o);
    put32(fp, gpr[Call::EBP]);
    std::memcpy(sp + 0x10, &o.rounded, 8);
    put32(sp + 0x18, o.in_single);  // special case: the rounded value's single, then the input's, in the same slot
    if (o.corrected) {
        put32(sp, o.diff_single);
        s_x87.stack[top] = o.diff;
        gpr[Call::ECX] = o.ecx;
    }
    s_x87.stack[(top + 7) & 7] = o.rounded_d;
    *s_x87.top = (top + 1) & 7;
    *s_x87.seh_ebp = frame;
    const uint64_t r = static_cast<uint64_t>(o.result);
    gpr[Call::EAX] = static_cast<uint32_t>(r);
    gpr[Call::EDX] = static_cast<uint32_t>(r >> 32);
    gpr[Call::EBP] = frame;
    gpr[Call::ESP] += 4;
}

bool ftol_try(Call& c) {
    if (__builtin_expect(s_x87_ok < 0, 0)) s_x87_ok = ngb_rt_x87_view(&s_x87);
    if (!s_x87_ok) return c.no("x87");
    const uint32_t esp0 = c.gpr[Call::ESP];
    // The frame: saved ebp at esp0-4, 0x20 bytes of scratch aligned down to 16 below it.
    const uint32_t frame = esp0 - 4u, s = (frame - 0x20u) & ~15u;
    uint8_t* ret = c.ptr(esp0, 4);
    uint8_t* fp = c.ptr(frame, 4);
    uint8_t* sp = c.ptr(s, 0x20);
    if (!ret || !fp || !sp) return c.no("stack");
    c.charge(1);
    c.will_write(frame, 4);
    c.will_write(s, 0x20);
    ftol_apply(c.gpr, fp, sp, frame);
    return true;
}

}  // namespace

extern "C" int ngb_hk_ftol_hook(void) {
    using namespace ngb::mv;
    // Inline path: the stack in the window (the usual case), no checkpoint due; anything else takes run() below.
    if (__builtin_expect(g_fast.ready && s_x87_ok == 1 && ngb_rt_entry_left > 1, 1)) {
        if (!g_fast.on[kHkFtol]) return 0;
        uint32_t* gpr = g_fast.gpr;
        const uint32_t esp0 = gpr[Call::ESP], frame = esp0 - 4u, s = (frame - 0x20u) & ~15u;
        if (__builtin_expect(s >= 0x10000u && s < esp0 && uint64_t(esp0) + 4 <= g_fast.window, 1)) {
            --ngb_rt_entry_left;  // the lifted body's one entry checkpoint
            ftol_apply(gpr, g_fast.base + frame, g_fast.base + s, frame);
            return 1;
        }
    }
    return run<ftol_try>(kHkFtol, "CrtFtol", &s_reentry);
}
#endif
