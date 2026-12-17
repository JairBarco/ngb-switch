"""Random lifted-style C functions for the register-promotion differential test (test_regpromote.py).

Synthetic only: the statement shapes are those of generated code (register macros, guest memory macros, labelled
blocks with forward and bounded backward gotos, direct, indirect and tail calls, jump tables, spin back edges,
string moves, scalar and packed SSE, the x87 stack and its compare idioms), with random registers, constants and
control flow. Every guest address is masked into the driver's 64 KiB buffer. Deterministic for a given seed.
"""
from __future__ import annotations

import random
from typing import List

GPR = ("eax", "ecx", "edx", "ebx", "esi", "edi")
XMM = tuple("xmm%d" % i for i in range(8))
MMX = tuple("mm%d" % i for i in range(8))
X87_DEFINES = """    #define fp_push(v) do { double _fp_value = (v); \\
        g_fp_top = (g_fp_top + 7u) & 7u; \\
        g_fp_stack[g_fp_top] = _fp_value; } while (0)
    #define fp_pop() (g_fp_top = (g_fp_top + 1u) & 7u)
    #define fp_top() g_fp_stack[g_fp_top]
    #define fp_st(i) g_fp_stack[(g_fp_top + (i)) & 7u]
    #define fp_st1() fp_st(1)"""


class Gen:
    def __init__(self, seed: int, nfuncs: int):
        self.r = random.Random(seed)
        self.nfuncs = nfuncs

    def g(self):
        return self.r.choice(GPR)

    def x(self):
        return self.r.choice(XMM)

    def k(self, bits=16):
        return "0x%Xu" % self.r.getrandbits(bits)

    def a32(self):
        return "((%s & 0x3FFCu) + 0x1000u)" % self.g()

    def a128(self):
        return "((%s & 0x3FF0u) + 0x1000u)" % self.g()

    def a64(self):
        return "((%s & 0x3FF8u) + 0x1000u)" % self.g()

    def stmt(self, fi: int, b: int, nblocks: int, x87: bool) -> List[str]:
        r = self.r
        kinds = ["arith"] * 8 + ["mem"] * 5 + ["stack"] * 2 + ["branch"] * 2 + ["loop"] + ["xmm"] * 6 + ["mmx"] * 4 + \
                ["call"] * 2 + ["block"] * 3 + ["icall", "tail", "jt", "spin", "unimpl", "ret", "rep"] + (["x87"] * 5 if x87 else [])
        kind = r.choice(kinds)
        g, h, d = self.g(), self.g(), self.g()
        later = lambda: "loc_%08X" % r.randrange(b + 1, nblocks)  # noqa: E731
        if kind == "arith":
            return [r.choice([
                "%s = %s + %s;" % (d, g, self.k()),
                "%s = %s ^ %s;" % (d, g, h),
                "%s = %s - %s;" % (d, d, g),
                "%s++;" % d,
                "SET_LO8(%s, %s);" % (d, g),
                "SET_LO16(%s, %s);" % (d, g),
                "%s = (uint32_t)LO8(%s) + %s;" % (d, g, h),
                "%s = %s << (%s & 7u);" % (d, g, h),
                "_fa = (uint32_t)(%s) & 0xFFFFFFFFu; _fas = (int32_t)(int32_t)(_fa); /* and result */" % g,
            ])]
        if kind == "mem":
            return [r.choice([
                "%s = MEM32(%s);" % (d, self.a32()),
                "MEM32(%s) = %s;" % (self.a32(), g),
                "MEM16(%s) = (uint16_t)%s;" % (self.a32(), g),
                "%s = (uint32_t)(int32_t)SMEM16(%s);" % (d, self.a32()),
                "MEMF(%s) = %s.f[%d];" % (self.a32(), self.x(), r.randrange(2)),
            ])]
        if kind == "stack":
            return ["PUSH32(esp, %s);" % g, "POP32(esp, %s);" % d] if r.random() < 0.7 else ["PUSH32(esp, %s);" % g]
        if kind == "branch" and b + 1 < nblocks:
            return ["_fa = (uint32_t)(%s) & 0xFFFFFFFFu; _fb = (uint32_t)(%s) & 0xFFFFFFFFu;" % (g, self.k(8)),
                    "if (CMP_B(_fa, _fb)) goto %s; /* jb */" % later()]
        if kind == "loop":
            return ["if (--_n > 0 && CMP_NE(%s & 1u, 0u)) goto loc_%08X;" % (g, r.randrange(0, b + 1))]
        if kind == "xmm":
            x, y = self.x(), self.x()
            return [r.choice([
                "%s = XMM_SCALAR(MEMF(%s)); /* movss */" % (x, self.a32()),
                "%s = XMM_SHUFFLE(%s, %s, 0x%X); /* shufps */" % (x, x, y, r.randrange(256)),
                "%s = XMM_MUL(%s, XMM_MEM(%s)); /* mulps */" % (x, x, self.a128()),
                "%s = XMM_ADD(%s, %s); /* addps */" % (x, x, y),
                "%s = XMM_SUB(%s, %s); /* subps */" % (x, y, x),
                "%s = XMM_MIN(%s, %s); /* minps */" % (x, x, y),
                "%s = XMM_UNPACK_LOW(%s, %s);" % (x, x, y),
                "%s = XMM_CMP_PRED(%s, %s, %d);" % (x, x, y, r.randrange(8)),
                "XMM_STORE(%s, %s); /* movaps */" % (self.a128(), x),
                "%s = XMM_MEM(%s); /* movaps */" % (x, self.a128()),
                "%s = %s; /* movaps */" % (x, y),
                "%s = XMM_ZERO(); /* xorps */" % x,
                "%s.f[0] = %s.f[0] * %s.f[0]; /* mulss */" % (x, x, y),
                "%s.f[0] = %s.f[0] + MEMF(%s); /* addss */" % (x, x, self.a32()),
                "%s.f[1] = %s.f[0]; /* lane move */" % (x, y),
                "%s.f[0] = (float)(int32_t)%s; /* cvtsi2ss */" % (x, g),
                "%s = (uint32_t)recomp_fist32((double)%s.f[0]); /* cvttss2si */" % (d, x),
                "%s = XMM_MOVEMASK(%s); /* movmskps */" % (d, x),
                "XMM_LOAD_LOW(%s, %s); /* movlps */" % (x, self.a64()),
                "_fca = %s.f[0]; _fcb = %s.f[0]; /* comiss */ if (_fca < _fcb) %s = %s;" % (x, y, d, g),
            ])]
        if kind == "mmx":
            m, n2 = self.r.choice(MMX), self.r.choice(MMX)
            return [r.choice([
                "%s = MMX_MEM(%s); /* movq */" % (m, self.a64()),
                "MMX_STORE(%s, %s); /* movq */" % (self.a64(), m),
                "%s = MMX_PADDW(%s, MMX_MEM(%s)); /* paddw */" % (m, m, self.a64()),
                "%s = MMX_PADDUSW(%s, %s); /* paddusw */" % (m, m, n2),
                "%s = MMX_PAVGB(%s, %s); /* pavgb */" % (m, m, n2),
                "%s = MMX_PMULLW(%s, %s); /* pmullw */" % (m, n2, m),
                "%s = MMX_PUNPCKLBW(%s, %s); /* punpcklbw */" % (m, m, n2),
                "%s = MMX_PSRAW(%s, %du); /* psraw */" % (m, m, r.randrange(18)),
                "%s = MMX_PACKUSWB(%s, %s); /* packuswb */" % (m, m, n2),
                "%s = %s; /* movq */" % (m, n2),
                "%s = MMX_PEXTRW(%s, %du); /* pextrw */" % (d, m, r.randrange(4)),
                "%s = MMX_FROM32(%s); /* movd */" % (m, g),
                "MEM32(%s) = (uint32_t)(%s.ud[0]); /* movd */" % (self.a32(), m),
                "%s.uw[%d] = (uint16_t)%s; /* pinsrw */" % (m, r.randrange(4), g),
            ])]
        if kind == "x87":
            return [r.choice([
                "fp_push((double)SMEM32(%s));" % self.a32(),
                "fp_push((double)MEMF(%s));" % self.a32(),
                "fp_top() = RECOMP_FP_PC(fp_top() + MEMF(%s)); /* fadd */" % self.a32(),
                "fp_top() = RECOMP_FP_PC(fp_top() * fp_st1()); /* fmul */",
                "fp_st(2) = RECOMP_FP_PC(fp_st(2) - fp_top()); /* fsub st(2) */",
                "MEMF(%s) = (float)fp_top(); fp_pop(); /* fstp */" % self.a32(),
                "fp_pop(); /* fstp st0 */",
                "g_fp_cmp = RECOMP_FCMP(fp_top(), fp_st1()); fp_pop(); /* fcomp */",
                "g_fp_cmp = RECOMP_FCMP(fp_top(), MEMF(%s)); g_fp_cc = RECOMP_FCMP_CC(g_fp_cmp); /* fcom */"
                % self.a32(),
                "%s = (%s & 0xFFFF0000u) | (uint32_t)(uint16_t)(((g_fp_top & 7u) << 11) | g_fp_cc); /* fnstsw */"
                % (d, d),
                "if ((g_fp_cmp == 1)) %s = %s; /* ja after fcom */" % (d, g),
                "%s = (uint32_t)recomp_fist32(fp_top()); /* fistp */ fp_pop();" % d,
            ])]
        if kind == "call":
            if fi + 1 < self.nfuncs and r.random() < 0.4:
                return ["g_ebp = ebp; g_seh_ebp = ebp;",
                        "RECOMP_ABI_CALL(0x%08Xu, rf_%d); /* call */" % (0x20000 + fi, r.randrange(fi + 1, self.nfuncs))]
            return ["PUSH32(esp, 0x%08Xu); RECOMP_ABI_CALL(0x%08Xu, cb_%d); /* call */"
                    % (0x30000 + b, 0x40000 + b, r.randrange(8))]
        if kind == "icall":
            return ["{ uint32_t _icall_esp = g_esp;",
                    "PUSH32(esp, %s);" % g,
                    "{ uint32_t _icall_target = %s; PUSH32(esp, 0x%08Xu); RECOMP_ICALL_SAFE_AT(_icall_target, "
                    "_icall_esp, 0x%08Xu); } /* indirect call */" % (h, 0x50000 + b, 0x50000 + b),
                    "}"]
        if kind == "tail":
            return ["if (CMP_EQ(%s & 3u, 1u)) { g_seh_ebp = ebp; cb_%d(); return; } /* je: tail */"
                    % (g, r.randrange(8))]
        if kind == "jt" and b + 2 < nblocks:
            return ["{ uint32_t _jt = %s & 3u;" % g,
                    "if (_jt == 0u) goto %s;" % later(),
                    "if (_jt == 1u) goto %s;" % later(),
                    "g_seh_ebp = ebp; RECOMP_ITAIL(_jt + 0x10u); return; }"]
        if kind == "block":
            # Braced blocks over several lines (the lifter's string-instruction loops, bsf/bsr, if/else bodies):
            # skipped, run more than once or left by break, with plain writes and calls inside.
            def inner() -> List[str]:
                out = []
                for _ in range(r.randrange(1, 4)):
                    d2, g2 = self.g(), self.g()
                    out.append(r.choice([
                        "%s = %s + %s;" % (d2, g2, self.k()) if d2 != g2 else "%s = %s;" % (d2, self.k()),
                        "%s = %s;" % (d2, self.k()),
                        "%s++;" % d2,
                        "PUSH32(esp, 0x%08Xu); RECOMP_ABI_CALL(0x%08Xu, cb_%d); /* call */"
                        % (0x38000 + b, 0x48000 + b, r.randrange(8)),
                        "RECOMP_SPIN(0x%08Xu);" % (0x68000 + b),
                    ]))
                return ["    " + s for s in out]
            shape = r.randrange(3)
            if shape == 0:
                return ["if (CMP_EQ(%s & 1u, 0u)) {" % g] + inner() + ["}"]
            if shape == 1:
                return ["if (CMP_EQ(%s & 2u, 0u)) {" % g] + inner() + ["} else {"] + inner() + ["}"]
            return ["{ int _w = (int)(%s & 3u);" % g, "while (_w-- > 0) {"] + inner() + \
                   ["    if (CMP_EQ(%s & 4u, 4u)) break;" % h] + inner() + ["} }"]
        if kind == "spin":
            return ["RECOMP_SPIN(0x%08Xu);" % (0x60000 + b)]
        if kind == "unimpl":
            return ['RECOMP_UNIMPL("hlt", 0x%08Xu);' % (0x70000 + b)]
        if kind == "ret":
            return ["if (CMP_L(%s, 0)) return; /* jl to ret */" % g]
        if kind == "rep":
            return ["if (!g_df) { uint8_t *_d = (uint8_t*)XBOX_PTR(%s), *_s = (uint8_t*)XBOX_PTR(%s); "
                    "uint32_t _len = 16;" % (self.a128(), self.a128()),
                    "  memmove(_d, _s, _len); %s += 16; }" % g,
                    "else { MEM32(%s) = MEM32(%s); %s -= 4; }" % (self.a32(), self.a32(), g)]
        return ["%s = %s;" % (d, g)]

    def function(self, fi: int) -> List[str]:
        r = self.r
        x87 = r.random() < 0.6
        nblocks = r.randrange(3, 9)
        out = ["", "/**", " * rf_%d (synthetic)" % fi, " */", "void rf_%d(void)" % fi, "{",
               "    RECOMP_ENTRY(0x%08Xu);" % (0x10000 + fi),
               "    uint32_t ebp = 0;", "    ebp = g_ebp;  /* prologue */", "    int _n = 4;",
               "    float _fca = 0, _fcb = 0;", "    uint32_t _fa = 0, _fb = 0;", "    int32_t _fas = 0, _fbs = 0;",
               "    (void)_fa; (void)_fb; (void)_fas; (void)_fbs; (void)_fca; (void)_fcb; (void)_n;"]
        if x87:
            out.append(X87_DEFINES)
        for b in range(nblocks):
            out.append("")
            out.append("loc_%08X: ;" % b)
            for _ in range(r.randrange(2, 12)):
                out.extend("    " + ln for ln in self.stmt(fi, b, nblocks, x87))
        if r.random() < 0.5:
            out.append("    return;")
        out.append("}")
        return out


def generate(seed: int, nfuncs: int) -> str:
    g = Gen(seed, nfuncs)
    lines = ["/* Synthetic lifted-style functions (tools/tests/regpromote_fuzz.py, seed %d). */" % seed,
             "#define RECOMP_GENERATED_CODE", '#include "rp_types.h"', ""]
    lines += ["void rf_%d(void);" % i for i in range(nfuncs)]
    lines += ["void cb_%d(void);" % i for i in range(8)]
    for i in range(nfuncs):
        lines += g.function(i)
    lines += ["", "recomp_func_t rp_funcs[] = {%s};" % ", ".join("rf_%d" % i for i in range(nfuncs)),
              "const unsigned rp_nfuncs = %d;" % nfuncs, ""]
    return "\n".join(lines)


if __name__ == "__main__":
    import sys
    print(generate(int(sys.argv[1]), int(sys.argv[2])))
