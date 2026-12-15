// SPDX-License-Identifier: GPL-3.0-or-later
// AArch64 load/store decoder. Encodings: Arm ARM DDI 0487, C4.1 (Loads and Stores) and C6 (instruction pages).
#include "a64_ldst.hpp"

#include <cstdio>

namespace ngb::mem {
namespace {

constexpr uint32_t bits(uint32_t v, unsigned hi, unsigned lo) { return (v >> lo) & ((1u << (hi - lo + 1)) - 1u); }
constexpr int64_t sext(uint32_t v, unsigned width) {
    const uint32_t m = 1u << (width - 1);
    return int64_t(int32_t((v ^ m) - m));
}

// Element width and signedness of a single-register access from size (31:30), V (26), opc (23:22).
// Returns false for PRFM and unallocated combinations.
bool single_kind(uint32_t size, bool v, uint32_t opc, LdSt& d) {
    d.simd = v;
    if (v) {
        if (opc <= 1) { d.size = uint8_t(1u << size); d.load = opc == 1; return true; }
        if (size == 0) { d.size = 16; d.load = opc == 3; return true; }  // Q register
        return false;
    }
    d.size = uint8_t(1u << size);
    switch (opc) {
    case 0: d.load = false; return true;
    case 1: d.load = true; d.dest64 = size == 3; return true;
    case 2:
        if (size == 3) return false;  // PRFM / PRFUM
        d.load = true; d.sign_extend = true; d.dest64 = true; return true;
    default:
        if (size >= 2) return false;
        d.load = true; d.sign_extend = true; d.dest64 = false; return true;
    }
}

unsigned log2_size(uint8_t s) { return s == 1 ? 0 : s == 2 ? 1 : s == 4 ? 2 : s == 8 ? 3 : 4; }

// Writeback with the base also being a transferred GPR is constrained unpredictable: refuse it.
bool writeback_ok(const LdSt& d) {
    if (d.mode == AddrMode::Offset || d.simd || d.rn == 31) return true;
    if (d.rn == d.rt) return false;
    if (d.count == 2 && d.rn == d.rt2) return false;
    return true;
}

}  // namespace

bool decode_ldst(uint32_t insn, LdSt& out) {
    LdSt d;
    const uint32_t size = bits(insn, 31, 30);
    const bool v = bits(insn, 26, 26) != 0;
    d.rt = uint8_t(bits(insn, 4, 0));
    d.rn = uint8_t(bits(insn, 9, 5));

    // LDAR/STLR (B/H/W/X): size 001000 1 L 0 11111 1 11111 Rn Rt.
    if ((insn & 0x3FFFFC00u) == 0x08DFFC00u || (insn & 0x3FFFFC00u) == 0x089FFC00u) {
        d.load = bits(insn, 22, 22) != 0;
        d.size = uint8_t(1u << size);
        d.dest64 = d.load && size == 3;
        d.acquire = d.load;
        d.release = !d.load;
        out = d;
        return true;
    }
    // LDAPR (B/H/W/X): size 111000 101 11111 1100 00 Rn Rt (FEAT_LRCPC).
    if ((insn & 0x3FFFFC00u) == 0x38BFC000u) {
        d.load = true;
        d.size = uint8_t(1u << size);
        d.dest64 = size == 3;
        d.acquire = true;
        out = d;
        return true;
    }

    // Load/store pair: opc 101 V type L imm7 Rt2 Rn Rt.
    if ((insn & 0x3A000000u) == 0x28000000u) {
        const uint32_t type = bits(insn, 24, 23);
        d.load = bits(insn, 22, 22) != 0;
        d.count = 2;
        d.rt2 = uint8_t(bits(insn, 14, 10));
        d.simd = v;
        if (v) {
            if (size == 3) return false;
            d.size = uint8_t(4u << size);  // S, D, Q
        } else if (size == 0) {
            d.size = 4;
        } else if (size == 1) {
            if (!d.load || type == 0) return false;  // STGP (tags) / unallocated LDNPSW
            d.size = 4; d.sign_extend = true; d.dest64 = true;
        } else if (size == 2) {
            d.size = 8; d.dest64 = true;
        } else {
            return false;
        }
        if (!v && d.load && !d.sign_extend) d.dest64 = d.size == 8;
        if (d.load && d.rt == d.rt2) return false;  // unpredictable
        d.imm = sext(bits(insn, 21, 15), 7) * int64_t(d.size);
        d.mode = type == 1 ? AddrMode::PostIndex : type == 3 ? AddrMode::PreIndex : AddrMode::Offset;
        if (!writeback_ok(d)) return false;
        out = d;
        return true;
    }

    // Single register, unsigned scaled immediate: size 111 V 01 opc imm12 Rn Rt.
    if ((insn & 0x3B000000u) == 0x39000000u) {
        if (!single_kind(size, v, bits(insn, 23, 22), d)) return false;
        d.imm = int64_t(bits(insn, 21, 10)) << log2_size(d.size);
        out = d;
        return true;
    }

    // Single register, imm9 forms: size 111 V 00 opc 0 imm9 op2 Rn Rt.
    if ((insn & 0x3B200000u) == 0x38000000u) {
        if (!single_kind(size, v, bits(insn, 23, 22), d)) return false;
        const uint32_t op2 = bits(insn, 11, 10);
        if (op2 == 2 && v) return false;  // no unprivileged SIMD&FP form
        d.imm = sext(bits(insn, 20, 12), 9);
        d.mode = op2 == 1 ? AddrMode::PostIndex : op2 == 3 ? AddrMode::PreIndex : AddrMode::Offset;
        if (!writeback_ok(d)) return false;
        out = d;
        return true;
    }

    // Single register, register offset: size 111 V 00 opc 1 Rm option S 10 Rn Rt.
    if ((insn & 0x3B200C00u) == 0x38200800u) {
        if (!single_kind(size, v, bits(insn, 23, 22), d)) return false;
        const uint32_t option = bits(insn, 15, 13);
        switch (option) {
        case 2: d.extend = Extend::Uxtw; break;
        case 3: d.extend = Extend::Lsl; break;
        case 6: d.extend = Extend::Sxtw; break;
        case 7: d.extend = Extend::Sxtx; break;
        default: return false;
        }
        d.reg_offset = true;
        d.rm = uint8_t(bits(insn, 20, 16));
        d.shift = bits(insn, 12, 12) ? uint8_t(log2_size(d.size)) : 0;
        out = d;
        return true;
    }
    return false;
}

void format_ldst(const LdSt& d, char* buf, unsigned n) {
    if (n == 0) return;
    const char* sz = "";
    if (!d.simd) {
        if (d.size == 1) sz = "b";
        else if (d.size == 2) sz = "h";
        else if (d.size == 4 && d.dest64 && d.load) sz = "w";  // ldrsw / ldpsw
    }
    const char* base = d.acquire ? "ldar" : d.release ? "stlr" : nullptr;  // LDAPR prints as ldar
    char op[16];
    if (base) {
        std::snprintf(op, sizeof op, "%s%s", base, sz);
    } else {
        std::snprintf(op, sizeof op, "%s%s%s%s", d.load ? "ld" : "st", d.count == 2 ? "p" : "r",
                      d.sign_extend ? "s" : "", sz);
    }
    auto reg = [&](uint8_t r, char* out, unsigned m) {
        if (d.simd) {
            const char c = d.size == 1 ? 'b' : d.size == 2 ? 'h' : d.size == 4 ? 's' : d.size == 8 ? 'd' : 'q';
            std::snprintf(out, m, "%c%u", c, unsigned(r));
        } else {
            const bool x = d.load ? d.dest64 : d.size == 8;
            if (r == 31) std::snprintf(out, m, "%s", x ? "xzr" : "wzr");
            else std::snprintf(out, m, "%c%u", x ? 'x' : 'w', unsigned(r));
        }
    };
    char r1[8], r2[8], rn[8], idx[24] = "";
    reg(d.rt, r1, sizeof r1);
    reg(d.rt2, r2, sizeof r2);
    if (d.rn == 31) std::snprintf(rn, sizeof rn, "sp");
    else std::snprintf(rn, sizeof rn, "x%u", unsigned(d.rn));
    if (d.reg_offset) {
        const bool xr = d.extend == Extend::Lsl || d.extend == Extend::Sxtx;
        const char* ext = d.extend == Extend::Uxtw ? "uxtw" : d.extend == Extend::Sxtw ? "sxtw"
                        : d.extend == Extend::Sxtx ? "sxtx" : "lsl";
        if (d.extend == Extend::Lsl && d.shift == 0)
            std::snprintf(idx, sizeof idx, ", x%u", unsigned(d.rm));
        else
            std::snprintf(idx, sizeof idx, ", %c%u, %s #%u", xr ? 'x' : 'w', unsigned(d.rm), ext, unsigned(d.shift));
    }
    const char* regs2 = d.count == 2 ? ", " : "";
    if (d.mode == AddrMode::PostIndex)
        std::snprintf(buf, n, "%s %s%s%s, [%s], #%lld", op, r1, regs2, d.count == 2 ? r2 : "", rn, (long long)d.imm);
    else if (d.mode == AddrMode::PreIndex)
        std::snprintf(buf, n, "%s %s%s%s, [%s, #%lld]!", op, r1, regs2, d.count == 2 ? r2 : "", rn, (long long)d.imm);
    else if (d.reg_offset)
        std::snprintf(buf, n, "%s %s, [%s%s]", op, r1, rn, idx);
    else if (d.imm != 0)
        std::snprintf(buf, n, "%s %s%s%s, [%s, #%lld]", op, r1, regs2, d.count == 2 ? r2 : "", rn, (long long)d.imm);
    else
        std::snprintf(buf, n, "%s %s%s%s, [%s]", op, r1, regs2, d.count == 2 ? r2 : "", rn);
}

}  // namespace ngb::mem
