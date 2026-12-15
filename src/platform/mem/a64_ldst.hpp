// SPDX-License-Identifier: GPL-3.0-or-later
// AArch64 load/store decoder for the MMIO fault path (ADR 0018, docs/architecture/GUEST_MEMORY_MMIO.md).
//
// When recompiled code touches an MMIO page through a plain load or store, the fault handler gets the faulting
// instruction word and the register file. This decoder turns the word into a description of the access (width,
// registers, address mode) so the handler can perform it against the device bus and resume after the instruction.
//
// Written for this project from the encoding tables in the Arm Architecture Reference Manual for A-profile
// (DDI 0487, section C4.1 "Loads and Stores"). Test vectors in tests/platform/mem/test_a64_ldst.cpp were produced
// with the LLVM assembler from our own source lines. No code was copied from another decoder.
//
// Covered (everything a compiler emits for ordinary data access, plus acquire/release):
//   LDR/STR (and B/H/SB/SH/SW) with unsigned scaled imm12, unscaled imm9 (LDUR/STUR), pre/post-index imm9,
//   unprivileged LDTR/STTR (treated as LDUR/STUR), register offset with UXTW/LSL/SXTW/SXTX and optional scale,
//   LDP/STP/LDNP/STNP/LDPSW (offset, pre, post), SIMD&FP B/H/S/D/Q single and S/D/Q pairs, LDAR/STLR (B/H/W/X),
//   LDAPR (B/H/W/X).
// Refused (decode() returns false; the handler then treats the fault as fatal): exclusives (LDXR/STXR, they need a
// monitor), atomics (LDADD, CAS, SWP), PC-relative literal loads (cannot target MMIO), PRFM (never faults),
// SIMD structure loads (LD1..LD4), tagged and unallocated encodings, and the constrained-unpredictable writeback
// forms where the base register is also a loaded register.
#pragma once
#include <cstdint>

namespace ngb::mem {

enum class AddrMode : uint8_t { Offset, PreIndex, PostIndex };
enum class Extend : uint8_t { None, Uxtw, Lsl, Sxtw, Sxtx };

struct LdSt {
    bool load = false;
    bool simd = false;          // SIMD&FP register file (Vn), else general-purpose (Xn/Wn)
    bool sign_extend = false;   // GPR loads only (LDRSB/LDRSH/LDRSW/LDPSW)
    bool dest64 = false;        // GPR loads: destination is Xt (else Wt, upper 32 bits cleared)
    bool acquire = false;       // LDAR/LDAPR
    bool release = false;       // STLR
    uint8_t size = 0;           // bytes per element: 1, 2, 4, 8 or 16
    uint8_t count = 1;          // 1, or 2 for pairs
    uint8_t rt = 0, rt2 = 0;    // 31 = XZR/WZR for GPRs
    uint8_t rn = 0;             // base; 31 = SP
    AddrMode mode = AddrMode::Offset;
    int64_t imm = 0;            // byte offset (already scaled), or the writeback amount for pre/post-index
    bool reg_offset = false;
    uint8_t rm = 0;             // index register (31 = XZR)
    Extend extend = Extend::None;
    uint8_t shift = 0;          // left shift applied to the extended index
};

// Decode one instruction word. Returns false for anything outside the covered set (see above).
bool decode_ldst(uint32_t insn, LdSt& out);

// Total bytes the access touches (size * count).
inline uint32_t access_bytes(const LdSt& d) { return uint32_t(d.size) * d.count; }

// Mnemonic-style text for logs and test failures, e.g. "ldp x0, x1, [x2, #16]!". Writes at most n bytes.
void format_ldst(const LdSt& d, char* buf, unsigned n);

}  // namespace ngb::mem
