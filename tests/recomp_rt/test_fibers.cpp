// SPDX-License-Identifier: GPL-3.0-or-later
// XAPI fibers for lifted code (src/recomp_rt/rt_fibers.*) on the synthetic lift fixture: a thread converted to a
// fiber switches to a fiber built the way CreateFiber builds one, the fiber starts at its start thunk, switches back,
// and is resumed where it switched. Guest memory, records and the TLS layout are synthetic. No game data. The Makefile
// runs it again with NGB_SCHED_FAST=1 (the record cache of fiber_of): a freed record must never be answered from it.
#include <string>
#include <vector>

#include "../platform/check.hpp"
#include "kernel.hpp"
#include "ngb_rt.h"
#include "rt_fibers.hpp"
#include "sched_stub.hpp"

extern "C" {
#include "fixture_types.h"
}

using namespace ngb::kshim;

TEST(switch_to_fiber_round_trips) {
    KernelConfig c;
    c.window = 16u << 20;
    c.ram = 8u << 20;
    c.roots.root = "sd";
    c.roots.title_id = "4E470001";
    MemVfs vfs;
    SchedStub sched;
    Kernel k(c, vfs, sched);
    k.diag.sink = [](Sev, const std::string&) {};
    std::vector<std::string> lines;
    static std::vector<std::string>* out = &lines;
    ngb_rt_log_sink = [](const char* l) { out->push_back(l); };
    ngb_rt_attach_kernel(&k);

    // The hooked function's first instruction, mov edx, [idx]: how the hook finds the fiber TLS index variable.
    const uint32_t mem = k.mm.alloc_pages(0x40000, MemKind::System, prot::READWRITE, "fiber test");
    CHECK(mem != 0);
    const uint32_t idx = mem + 0x100, tib = mem + 0x200, tls = mem + 0x300, data = mem + 0x400;
    const uint32_t r0 = mem + 0x500, r1 = mem + 0x540, param = mem + 0x600;
    const uint32_t root_stack = mem + 0x10000, fiber_stack = mem + 0x20000;
    const uint8_t mov_edx[6] = {0x8B, 0x15, uint8_t(idx), uint8_t(idx >> 8), uint8_t(idx >> 16), uint8_t(idx >> 24)};
    k.mem.write(FX_VA_SWITCH_TO_FIBER, mov_edx, sizeof mov_edx);
    k.mem.wr32(idx, 3);                // TLS slot 3
    k.mem.wr32(tib, 0xAAAA0000u);      // fs:[0], the SEH head of the root context
    k.mem.wr32(tib + 4, tls);
    k.mem.wr32(tls + 12, data);
    k.mem.wr32(data + 8, r0);          // current fiber: the converted thread
    // A new fiber as CreateFiber leaves it: saved esp -> {fs:[0], ebx, edi, esi, ebp, start thunk, arg, param}.
    const uint32_t e = fiber_stack - 0x40;
    const uint32_t frame[8] = {0xF1F10000u, 1, 2, 3, 4, FX_VA_FIBER_START, 0, param};
    for (uint32_t i = 0; i < 8; ++i) k.mem.wr32(e + 4 * i, frame[i]);
    k.mem.wr32(r1 + 0xC, e);
    k.mem.wr32(param, 0);
    k.mem.wr32(param + 4, r0);

    for (uint32_t round = 1; round <= 3; ++round) {
        g_fs_base = tib;
        g_ebx = 0x1111u; g_esi = 0x2222u; g_edi = 0x3333u; g_ebp = 0x4444u; g_eax = 0;
        g_esp = root_stack;
        FX_PUSH32(r1);
        FX_PUSH32(0x9999u);
        fx_switch_to_fiber();
        CHECK(g_eax != 0xBADu);                // the hook handled it
        CHECK(k.mem.rd32(param) == round);     // the fiber ran once more
        CHECK(g_esp == root_stack);            // ret 4
        CHECK(g_ebx == 0x1111u && g_esi == 0x2222u && g_edi == 0x3333u && g_ebp == 0x4444u);
        CHECK(k.mem.rd32(tib) == 0xAAAA0000u); // our SEH head is back
        CHECK(k.mem.rd32(data + 8) == r0);     // current fiber: us again
        CHECK(k.mem.rd32(r1 + 0xC) != 0);      // the fiber's saved esp
    }
    ngb::rt::FiberStats st = ngb::rt::fiber_stats();
    CHECK(st.switches == 6 && st.started == 1 && st.adopted == 1 && st.recycled == 0);

    // DeleteFiber then CreateFiber at the same record address: the new fiber starts at its start thunk instead of
    // resuming the deleted one's host context.
    const uint32_t param2 = mem + 0x700, e2 = fiber_stack - 0x80;
    const uint32_t frame2[8] = {0xF2F20000u, 1, 2, 3, 4, FX_VA_FIBER_START, 0, param2};
    for (uint32_t i = 0; i < 8; ++i) k.mem.wr32(e2 + 4 * i, frame2[i]);
    k.mem.wr32(r1 + 0xC, e2);
    k.mem.wr32(param2, 0);
    k.mem.wr32(param2 + 4, r0);
    g_fs_base = tib;
    g_esp = root_stack;
    FX_PUSH32(r1);
    FX_PUSH32(0x9999u);
    fx_switch_to_fiber();
    CHECK(g_eax != 0xBADu && g_esp == root_stack);
    CHECK(k.mem.rd32(param2) == 1 && k.mem.rd32(param) == 3);  // the new fiber ran; the old one did not
    st = ngb::rt::fiber_stats();
    CHECK(st.switches == 8 && st.started == 2 && st.recycled == 1);
    CHECK(st.live == 1);  // the recycled fiber's host stack went with it; the converted thread has none (adopted)

    // DeleteFiber frees the fiber's guest stack (MmDeleteKernelStack): its host stack goes too. Freeing a range that
    // holds no parked fiber (the root context's stack) releases nothing.
    CHECK(ngb::rt::fibers_stack_freed(root_stack - 0x8000, root_stack) == 0);
    CHECK(ngb::rt::fibers_stack_freed(fiber_stack - 0x8000, fiber_stack) == 1);
    st = ngb::rt::fiber_stats();
    CHECK(st.freed == 1 && st.live == 0);
    // A new fiber at the same record then starts at its start thunk.
    for (uint32_t i = 0; i < 8; ++i) k.mem.wr32(e2 + 4 * i, frame2[i]);
    k.mem.wr32(r1 + 0xC, e2);
    k.mem.wr32(param2, 0);
    g_fs_base = tib;
    g_esp = root_stack;
    FX_PUSH32(r1);
    FX_PUSH32(0x9999u);
    fx_switch_to_fiber();
    CHECK(g_eax != 0xBADu && g_esp == root_stack && k.mem.rd32(param2) == 1);
    st = ngb::rt::fiber_stats();
    CHECK(st.started == 3 && st.live == 1 && st.recycled == 1);
    CHECK(lines.empty());
    ngb_rt_attach_kernel(nullptr);
}
