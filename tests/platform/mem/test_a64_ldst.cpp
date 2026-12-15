// SPDX-License-Identifier: GPL-3.0-or-later
// Decoder tests. Every instruction word below was produced by the LLVM assembler (clang -target
// arm64-apple-macos -march=armv8.3-a) from the source line in the comment; they are our own synthetic
// instructions, not bytes from any game or binary. The few hand-built words are derived in the comment.
#include "a64_ldst.hpp"

#include <cstring>

#include "../check.hpp"

using namespace ngb::mem;

namespace {

struct Want {
    uint32_t insn;
    const char* src;
    bool load, simd, sext, dest64;
    uint8_t size, count, rt, rt2, rn;
    AddrMode mode;
    int64_t imm;
};

constexpr AddrMode O = AddrMode::Offset, PRE = AddrMode::PreIndex, POST = AddrMode::PostIndex;

const Want kImm[] = {
    // insn        source                          load  simd  sext  d64   sz cnt rt rt2 rn  mode  imm
    {0xb9400020, "ldr w0, [x1]",                    true, false, false, false, 4, 1, 0, 0, 1, O, 0},
    {0xf9400483, "ldr x3, [x4, #8]",                true, false, false, true, 8, 1, 3, 0, 4, O, 8},
    {0xb90ffcc5, "str w5, [x6, #4092]",             false, false, false, false, 4, 1, 5, 0, 6, O, 4092},
    {0x39000507, "strb w7, [x8, #1]",               false, false, false, false, 1, 1, 7, 0, 8, O, 1},
    {0x79000549, "strh w9, [x10, #2]",              false, false, false, false, 2, 1, 9, 0, 10, O, 2},
    {0x397ffd8b, "ldrb w11, [x12, #4095]",          true, false, false, false, 1, 1, 11, 0, 12, O, 4095},
    {0x794007ed, "ldrh w13, [sp, #2]",              true, false, false, false, 2, 1, 13, 0, 31, O, 2},
    {0x39c001ee, "ldrsb w14, [x15]",                true, false, true, false, 1, 1, 14, 0, 15, O, 0},
    {0x39800230, "ldrsb x16, [x17]",                true, false, true, true, 1, 1, 16, 0, 17, O, 0},
    {0x79c00272, "ldrsh w18, [x19]",                true, false, true, false, 2, 1, 18, 0, 19, O, 0},
    {0x798002b4, "ldrsh x20, [x21]",                true, false, true, true, 2, 1, 20, 0, 21, O, 0},
    {0xb98006f6, "ldrsw x22, [x23, #4]",            true, false, true, true, 4, 1, 22, 0, 23, O, 4},
    {0xb85fd020, "ldur w0, [x1, #-3]",              true, false, false, false, 4, 1, 0, 0, 1, O, -3},
    {0xf80ff062, "stur x2, [x3, #255]",             false, false, false, false, 8, 1, 2, 0, 3, O, 255},
    {0xb8404420, "ldr w0, [x1], #4",                true, false, false, false, 4, 1, 0, 0, 1, POST, 4},
    {0x385ff462, "ldrb w2, [x3], #-1",              true, false, false, false, 1, 1, 2, 0, 3, POST, -1},
    {0xf85f0ca4, "ldr x4, [x5, #-16]!",             true, false, false, true, 8, 1, 4, 0, 5, PRE, -16},
    {0xb81f8fe6, "str w6, [sp, #-8]!",              false, false, false, false, 4, 1, 6, 0, 31, PRE, -8},
    {0xb8401907, "ldtr w7, [x8, #1]",               true, false, false, false, 4, 1, 7, 0, 8, O, 1},
    {0xb900003f, "str wzr, [x1]",                   false, false, false, false, 4, 1, 31, 0, 1, O, 0},
    {0x29400440, "ldp w0, w1, [x2]",                true, false, false, false, 4, 2, 0, 1, 2, O, 0},
    {0xa9c10440, "ldp x0, x1, [x2, #16]!",          true, false, false, true, 8, 2, 0, 1, 2, PRE, 16},
    {0xa9be13e3, "stp x3, x4, [sp, #-32]!",         false, false, false, false, 8, 2, 3, 4, 31, PRE, -32},
    {0x28c118e5, "ldp w5, w6, [x7], #8",            true, false, false, false, 4, 2, 5, 6, 7, POST, 8},
    {0x697f2548, "ldpsw x8, x9, [x10, #-8]",        true, false, true, true, 4, 2, 8, 9, 10, O, -8},
    {0x291ffd8b, "stp w11, wzr, [x12, #252]",       false, false, false, false, 4, 2, 11, 31, 12, O, 252},
    {0xa8410440, "ldnp x0, x1, [x2, #16]",          true, false, false, true, 8, 2, 0, 1, 2, O, 16},
    {0xbd400020, "ldr s0, [x1]",                    true, true, false, false, 4, 1, 0, 0, 1, O, 0},
    {0xfd000462, "str d2, [x3, #8]",                false, true, false, false, 8, 1, 2, 0, 3, O, 8},
    {0x3dc008a4, "ldr q4, [x5, #32]",               true, true, false, false, 16, 1, 4, 0, 5, O, 32},
    {0x3c8104e6, "str q6, [x7], #16",               false, true, false, false, 16, 1, 6, 0, 7, POST, 16},
    {0x3d400528, "ldr b8, [x9, #1]",                true, true, false, false, 1, 1, 8, 0, 9, O, 1},
    {0x7d40056a, "ldr h10, [x11, #2]",              true, true, false, false, 2, 1, 10, 0, 11, O, 2},
    {0xfc5f81ac, "ldur d12, [x13, #-8]",            true, true, false, false, 8, 1, 12, 0, 13, O, -8},
    {0x2d400440, "ldp s0, s1, [x2]",                true, true, false, false, 4, 2, 0, 1, 2, O, 0},
    {0x6dbf10a3, "stp d3, d4, [x5, #-16]!",         false, true, false, false, 8, 2, 3, 4, 5, PRE, -16},
    {0xad411d06, "ldp q6, q7, [x8, #32]",           true, true, false, false, 16, 2, 6, 7, 8, O, 32},
};

bool matches(const Want& w, const LdSt& d) {
    return d.load == w.load && d.simd == w.simd && d.sign_extend == w.sext && (!w.load || d.simd || d.dest64 == w.dest64) &&
           d.size == w.size && d.count == w.count && d.rt == w.rt && (w.count == 1 || d.rt2 == w.rt2) &&
           d.rn == w.rn && d.mode == w.mode && d.imm == w.imm && !d.reg_offset && !d.acquire && !d.release;
}

}  // namespace

TEST(immediate_and_pair_forms) {
    for (const Want& w : kImm) {
        LdSt d;
        const bool ok = decode_ldst(w.insn, d);
        CHECK(ok);
        if (!ok || !matches(w, d)) std::printf("  mismatch: %08x %s\n", unsigned(w.insn), w.src);
        else CHECK(true);
    }
}

TEST(register_offset_forms) {
    struct R { uint32_t insn; const char* src; uint8_t size; bool load; uint8_t rt, rn, rm; Extend ext; uint8_t shift; };
    const R rs[] = {
        {0xb8624820, "ldr w0, [x1, w2, uxtw]", 4, true, 0, 1, 2, Extend::Uxtw, 0},
        {0xb8625820, "ldr w0, [x1, w2, uxtw #2]", 4, true, 0, 1, 2, Extend::Uxtw, 2},
        {0xf8626820, "ldr x0, [x1, x2]", 8, true, 0, 1, 2, Extend::Lsl, 0},
        {0xf8627820, "ldr x0, [x1, x2, lsl #3]", 8, true, 0, 1, 2, Extend::Lsl, 3},
        {0x7862d820, "ldrh w0, [x1, w2, sxtw #1]", 2, true, 0, 1, 2, Extend::Sxtw, 1},
        {0x3822e820, "strb w0, [x1, x2, sxtx]", 1, false, 0, 1, 2, Extend::Sxtx, 0},
        {0xbc7059ee, "ldr s14, [x15, w16, uxtw #2]", 4, true, 14, 15, 16, Extend::Uxtw, 2},
    };
    for (const R& r : rs) {
        LdSt d;
        CHECK(decode_ldst(r.insn, d));
        const bool ok = d.reg_offset && d.size == r.size && d.load == r.load && d.rt == r.rt && d.rn == r.rn &&
                        d.rm == r.rm && d.extend == r.ext && d.shift == r.shift && d.mode == AddrMode::Offset;
        CHECK(ok);
        if (!ok) std::printf("  mismatch: %08x %s\n", unsigned(r.insn), r.src);
    }
}

TEST(acquire_release_forms) {
    struct A { uint32_t insn; const char* src; bool load; uint8_t size; uint8_t rt, rn; bool d64; };
    const A as[] = {
        {0x88dffc20, "ldar w0, [x1]", true, 4, 0, 1, false},
        {0xc8dffc62, "ldar x2, [x3]", true, 8, 2, 3, true},
        {0x08dffca4, "ldarb w4, [x5]", true, 1, 4, 5, false},
        {0x48dffce6, "ldarh w6, [x7]", true, 2, 6, 7, false},
        {0x889ffd28, "stlr w8, [x9]", false, 4, 8, 9, false},
        {0xc89fffea, "stlr x10, [sp]", false, 8, 10, 31, false},
        {0x089ffd8b, "stlrb w11, [x12]", false, 1, 11, 12, false},
        {0x489ffdcd, "stlrh w13, [x14]", false, 2, 13, 14, false},
        {0xb8bfc020, "ldapr w0, [x1]", true, 4, 0, 1, false},
    };
    for (const A& a : as) {
        LdSt d;
        CHECK(decode_ldst(a.insn, d));
        const bool ok = d.load == a.load && d.size == a.size && d.rt == a.rt && d.rn == a.rn && d.imm == 0 &&
                        d.acquire == a.load && d.release == !a.load && (!a.load || d.dest64 == a.d64);
        CHECK(ok);
        if (!ok) std::printf("  mismatch: %08x %s\n", unsigned(a.insn), a.src);
    }
}

TEST(refused_encodings) {
    const struct { uint32_t insn; const char* why; } no[] = {
        {0xf9800000, "prfm pldl1keep, [x0] (never faults)"},
        {0x885f7c20, "ldxr w0, [x1] (exclusive)"},
        {0x88027c83, "stxr w2, w3, [x4] (exclusive)"},
        {0x58000040, "ldr x0, literal (PC-relative)"},
        {0x8b020020, "add x0, x1, x2 (not a load/store)"},
        // ldr x1, [x1], #8: size=11 111 0 00 opc=01 0 imm9=8 op2=01 Rn=1 Rt=1 (writeback base == Rt)
        {0xF8408421, "ldr x1, [x1], #8 (unpredictable writeback)"},
        // ldp x0, x0, [x1]: opc=10 101 0 010 L=1 imm7=0 Rt2=0 Rn=1 Rt=0 (Rt == Rt2)
        {0xA9400020, "ldp x0, x0, [x1] (unpredictable)"},
        // ldr w0, [x1, x2, option=000]: register offset with an unallocated extend
        {0xb8620820, "register offset, option 000"},
        // ldadd w2, w0, [x1]: register-offset class bits with op2 00 (atomic memory op)
        {0xb8220020, "ldadd (atomic)"},
        {0x00000000, "udf #0"},
    };
    for (const auto& n : no) {
        LdSt d;
        const bool refused = !decode_ldst(n.insn, d);
        CHECK(refused);
        if (!refused) std::printf("  accepted but should not: %08x %s\n", unsigned(n.insn), n.why);
    }
}

TEST(format_round_trip_samples) {
    char buf[64];
    LdSt d;
    CHECK(decode_ldst(0xa9c10440, d));
    format_ldst(d, buf, sizeof buf);
    CHECK(std::strcmp(buf, "ldp x0, x1, [x2, #16]!") == 0);
    CHECK(decode_ldst(0xb8625820, d));
    format_ldst(d, buf, sizeof buf);
    CHECK(std::strcmp(buf, "ldr w0, [x1, w2, uxtw #2]") == 0);
    CHECK(decode_ldst(0x39800230, d));
    format_ldst(d, buf, sizeof buf);
    CHECK(std::strcmp(buf, "ldrsb x16, [x17]") == 0);
    CHECK(decode_ldst(0x3c8104e6, d));
    format_ldst(d, buf, sizeof buf);
    CHECK(std::strcmp(buf, "str q6, [x7], #16") == 0);
    CHECK(decode_ldst(0xb900003f, d));
    format_ldst(d, buf, sizeof buf);
    CHECK(std::strcmp(buf, "str wzr, [x1]") == 0);
}
