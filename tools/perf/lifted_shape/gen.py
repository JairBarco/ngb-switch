# SPDX-License-Identifier: GPL-3.0-or-later
# Synthetic lifted-style code (no game data): N small functions with the lifter's shapes (entry countdown, register
# block in TLS, guest memory through a global offset, direct calls).
import sys  # usage: python3 gen.py [N] > lifted.c
N=int(sys.argv[1]) if len(sys.argv)>1 else 4000
o=['#include "rt.h"']
for i in range(N):
    o.append(f"void f{i}(void);")
for i in range(N):
    nxt = f"f{i+1}();" if i+1<N and i%8!=7 else ""
    o.append(f"""void f{i}(void) {{ RECOMP_ENTRY({i});
  uint32_t a = g_regs.eax + {i}u; g_regs.ecx ^= a; MEM32(g_regs.esp + {(i*4)%4096}) = a;
  g_regs.edx = MEM32(g_regs.esp + {(i*12)%4096}) + g_regs.ecx; g_regs.eax = a * 3u; {nxt} }}""")
o.append("void run_all(void){" + "".join(f"f{i}();" for i in range(0,N,8)) + "}")
sys.stdout.write("\n".join(o)+"\n")
