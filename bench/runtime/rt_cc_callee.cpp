// SPDX-License-Identifier: GPL-3.0-or-later
// Callee side of the R4 calling-convention variants (see rt_cc.hpp). Separate TU on purpose.
#include <cstring>

#include "rt_cc.hpp"

#define RT_NOINLINE __attribute__((noinline))

namespace rtcc {

Ctx g_ctx;
Ctx* g_cur = &g_ctx;
thread_local Ctx t_ctx;
uint8_t* g_base = nullptr;

namespace {
inline uint32_t body(uint32_t ecx, uint32_t edx, uint32_t esp, uint32_t& edx_out) {
    uint32_t ret;
    std::memcpy(&ret, g_base + esp, 4);  // the return marker the caller pushed
    const uint32_t eax = (ecx * 0x9E3779B1u) ^ (edx + ret);
    edx_out = edx + (eax >> 7);
    return eax;
}
}  // namespace

RT_NOINLINE void callee_spill_global() {
    Ctx* c = g_cur;
    uint32_t edx;
    c->eax = body(c->ecx, c->edx, c->esp, edx);
    c->edx = edx;
}

RT_NOINLINE void callee_spill_tls() {
    uint32_t edx;
    t_ctx.eax = body(t_ctx.ecx, t_ctx.edx, t_ctx.esp, edx);
    t_ctx.edx = edx;
}

RT_NOINLINE void callee_ctx_param(Ctx* c) {
    uint32_t edx;
    c->eax = body(c->ecx, c->edx, c->esp, edx);
    c->edx = edx;
}

RT_NOINLINE uint64_t callee_args(uint32_t ecx, uint32_t edx, uint32_t esp) {
    uint32_t edx_out;
    const uint32_t eax = body(ecx, edx, esp, edx_out);
    return uint64_t(eax) | (uint64_t(edx_out) << 32);
}

}  // namespace rtcc
