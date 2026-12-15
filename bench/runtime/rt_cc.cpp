// SPDX-License-Identifier: GPL-3.0-or-later
// Caller side of the R4 calling-convention variants (see rt_cc.hpp). Live guest registers are C locals (ADR 0009 B3);
// what differs is how they cross the call. Each iteration pushes a return marker on the guest stack, as lifted code
// does for `call`, and pops it after.
#include <cstring>

#include "rt_cc.hpp"

namespace rtcc {

namespace {
inline void push_ret(uint32_t esp, uint32_t marker) { std::memcpy(g_base + esp, &marker, 4); }
}  // namespace

uint32_t run_spill_global(long n, uint32_t sp) {
    uint32_t eax = 1, ecx = 2, edx = 3, esp = sp, sum = 0;
    for (long i = 0; i < n; ++i) {
        esp -= 4;
        push_ret(esp, uint32_t(i));
        Ctx* c = g_cur;  // reloaded at every preemption point (guest_context.h rules)
        c->ecx = ecx; c->edx = edx; c->esp = esp;
        callee_spill_global();
        c = g_cur;
        eax = c->eax; edx = c->edx;
        esp += 4;
        ecx = eax + 1;
        sum += eax;
    }
    return sum ^ edx;
}

uint32_t run_spill_tls(long n, uint32_t sp) {
    uint32_t eax = 1, ecx = 2, edx = 3, esp = sp, sum = 0;
    for (long i = 0; i < n; ++i) {
        esp -= 4;
        push_ret(esp, uint32_t(i));
        t_ctx.ecx = ecx; t_ctx.edx = edx; t_ctx.esp = esp;
        callee_spill_tls();
        eax = t_ctx.eax; edx = t_ctx.edx;
        esp += 4;
        ecx = eax + 1;
        sum += eax;
    }
    return sum ^ edx;
}

uint32_t run_ctx_param(long n, uint32_t sp) {
    Ctx c{};
    c.eax = 1; c.ecx = 2; c.edx = 3; c.esp = sp;
    uint32_t sum = 0;
    for (long i = 0; i < n; ++i) {
        c.esp -= 4;
        push_ret(c.esp, uint32_t(i));
        callee_ctx_param(&c);
        c.esp += 4;
        c.ecx = c.eax + 1;
        sum += c.eax;
    }
    return sum ^ c.edx;
}

uint32_t run_args(long n, uint32_t sp) {
    uint32_t eax = 1, ecx = 2, edx = 3, esp = sp, sum = 0;
    for (long i = 0; i < n; ++i) {
        esp -= 4;
        push_ret(esp, uint32_t(i));
        const uint64_t r = callee_args(ecx, edx, esp);
        eax = uint32_t(r); edx = uint32_t(r >> 32);
        esp += 4;
        ecx = eax + 1;
        sum += eax;
    }
    (void)eax;
    return sum ^ edx;
}

}  // namespace rtcc
