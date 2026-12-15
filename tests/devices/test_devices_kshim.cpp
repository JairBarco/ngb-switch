// SPDX-License-Identifier: GPL-3.0-or-later
// The device windows in the kernel shim's device table: MmMapIoSpace accepts exactly the registered ranges and
// returns the physical address (identity, KERNEL_SHIM.md section 4), and a guest store/load to that address goes
// through the ADR 0018 fault core to the device. Synthetic kernel fixture (tests/kshim/kshim_test.hpp).
#include "../kshim/kshim_test.hpp"
#include "mmio_fault.hpp"
#include "xbox_devices.hpp"

using namespace ngb;
using namespace ngb::dev;
using kt::Env;

namespace {
constexpr uint64_t kHostBase = 0x0000002000000000ull;  // fake host base, never dereferenced
constexpr uint32_t STR_W0_X1 = 0xb9000020;             // str w0, [x1]
constexpr uint32_t LDR_W0_X1 = 0xb9400020;             // ldr w0, [x1]
}  // namespace

TEST(mmio_windows_unknown_before_registration) {
    Env e;
    CHECK(e.k.MmMapIoSpace(kApuBase, 0x1000, kshim::prot::READWRITE | kshim::prot::NOCACHE) == 0);
    CHECK(e.saw("no device backs physical 0xFE800000"));
}

TEST(registered_windows_map_and_reach_devices) {
    Env e;
    XboxDevices dev;
    mem::MmioBus bus;
    CHECK(dev.attach(bus));
    dev.register_with(e.k.mm);
    const uint32_t prot = kshim::prot::READWRITE | kshim::prot::NOCACHE;
    // Whole windows and sub-ranges map to themselves.
    CHECK(e.k.MmMapIoSpace(kNv2aBase, Nv2a::kWindowSize, prot) == kNv2aBase);
    CHECK(e.k.MmMapIoSpace(kNv2aBase + nv2a::kUser, 0x1000, prot) == kNv2aBase + nv2a::kUser);
    CHECK(e.k.MmMapIoSpace(kApuBase, kApuSize, prot) == kApuBase);
    CHECK(e.k.MmMapIoSpace(kAc97Base, kAc97Size, prot) == kAc97Base);
    CHECK(e.k.mm.io_mappings() == 4);
    // Past the end of a window, or in a gap, is refused.
    CHECK(e.k.MmMapIoSpace(kAc97Base, kAc97Size + 0x1000, prot) == 0);
    CHECK(e.k.MmMapIoSpace(0xFE880000u, 0x1000, prot) == 0);
    CHECK(e.fatals.empty());

    // The guest uses the returned VA (= physical) with plain loads and stores; a missed site faults into the core.
    mem::GuestWindow win{kHostBase, 0x100000000ull};
    mem::FaultContext ctx;
    const uint32_t user = e.k.MmMapIoSpace(kNv2aBase + nv2a::kUser, 0x1000, prot);
    ctx.x[0] = 0x4000;
    ctx.x[1] = kHostBase + user + 0x40;  // DMA_PUT of channel 0
    CHECK(mem::handle_mmio_fault(bus, win, ctx, STR_W0_X1, ctx.x[1]) == mem::FaultResult::Handled);
    CHECK(dev.nv2a.dma_put() == 0x4000);
    const uint32_t ac97 = e.k.MmMapIoSpace(kAc97Base, kAc97Size, prot);
    ctx.x[0] = 0x1234;
    ctx.x[1] = kHostBase + ac97 + 0x30;
    CHECK(mem::handle_mmio_fault(bus, win, ctx, STR_W0_X1, ctx.x[1]) == mem::FaultResult::Handled);
    ctx.x[0] = 0;
    CHECK(mem::handle_mmio_fault(bus, win, ctx, LDR_W0_X1, ctx.x[1]) == mem::FaultResult::Handled);
    CHECK(ctx.x[0] == 0x1234 && dev.ac97.writes() == 1 && dev.ac97.reads() == 1);
    e.k.MmUnmapIoSpace(user, 0x1000);
    e.k.MmUnmapIoSpace(ac97, kAc97Size);
}
