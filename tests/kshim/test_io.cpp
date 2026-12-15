// SPDX-License-Identifier: GPL-3.0-or-later
// Io manager (src/kshim/io.cpp): device objects, IRPs, driver dispatch, completion routines, the StartIo queue.
// Guest drivers are C++ lambdas behind fake guest VAs, reached through Kernel::guest_call. All synthetic.
#include <functional>
#include <map>

#include "kshim_test.hpp"

using namespace kt;

namespace {
constexpr uint32_t kIrpSize = 0x64, kSl = 0x24;

struct Drivers {
    std::map<uint32_t, std::function<uint32_t(const uint32_t*)>> fn;
    std::vector<uint32_t> calls;
    void attach(Kernel& k) {
        k.guest_call = [this](uint32_t r, const uint32_t* a, uint32_t) {
            calls.push_back(r);
            auto it = fn.find(r);
            return it == fn.end() ? 0xDEADu : it->second(a);
        };
    }
};

// A DRIVER_OBJECT with StartIo and MajorFunction[major] set.
uint32_t driver(Env& e, uint32_t start_io, uint8_t major, uint32_t dispatch) {
    const uint32_t d = e.buf(0x44);
    e.k.mem.wr32(d + 0, start_io);
    e.k.mem.wr32(d + 0x0C + 4 * major, dispatch);
    return d;
}
}  // namespace

TEST(IoCreateDevice_and_IoDeleteDevice) {
    Env e;
    const uint32_t drv = driver(e, 0, 0, 0), out = e.buf(4);
    const uint32_t name = e.ansi("\\Device\\Synth0");
    CHECK(e.k.IoCreateDevice(drv, 0x170, name, 0x3A, 0, out) == st::SUCCESS);
    const uint32_t dev = e.k.mem.rd32(out);
    CHECK(dev != 0);
    CHECK(e.k.mem.rd16(dev) == 3 && e.k.mem.rd32(dev + 8) == drv);
    CHECK(e.k.mem.rd32(dev + 0x18) == dev + 0x48);  // extension right after the object
    CHECK(e.k.mem.rd8(dev + 0x1C) == 0x3A && e.k.mem.rd8(dev + 0x1E) == 1);
    CHECK(e.k.mem.rd32(dev + 0x48 + 0x16C) == 0);   // extension zeroed and in bounds
    CHECK(e.k.device_by_name("\\device\\SYNTH0") == dev);
    CHECK(e.k.IoCreateDevice(drv, 0, name, 0x3A, 0, out) == st::OBJECT_NAME_COLLISION);
    const uint32_t out2 = e.buf(4);
    CHECK(e.k.IoCreateDevice(drv, 0, 0, 7, 0, out2) == st::SUCCESS && e.k.mem.rd32(e.k.mem.rd32(out2) + 0x18) == 0);
    e.k.IoDeleteDevice(dev);
    e.k.IoDeleteDevice(e.k.mem.rd32(out2));
    CHECK(e.k.device_by_name("\\Device\\Synth0") == 0);
    CHECK(e.fatals.empty());
}

TEST(IoAllocateIrp_IoInitializeIrp_IoFreeIrp) {
    Env e;
    const uint32_t irp = e.k.IoAllocateIrp(3);
    CHECK(irp != 0);
    CHECK(e.k.mem.rd16(irp) == 6 && e.k.mem.rd16(irp + 2) == kIrpSize + 3 * kSl);
    CHECK(e.k.mem.rd8(irp + 0x18) == 3 && e.k.mem.rd8(irp + 0x19) == 4);
    CHECK(e.k.mem.rd32(irp + 0x5C) == irp + kIrpSize + 3 * kSl);
    const uint32_t own = e.buf(kIrpSize + kSl);
    e.k.IoInitializeIrp(own, kIrpSize + kSl, 1);
    CHECK(e.k.mem.rd8(own + 0x19) == 2 && e.k.mem.rd32(own + 0x5C) == own + kIrpSize + kSl);
    e.k.IoFreeIrp(irp);
    e.k.IoFreeIrp(own);  // not ours: reported, not freed
    CHECK(e.k.diag.saw("IoFreeIrp"));
}

TEST(IofCallDriver_dispatches_by_major_and_IofCompleteRequest_runs_completion) {
    Env e;
    Drivers g;
    g.attach(e.k);
    const uint32_t kDispatch = 0x00011000, kCompletion = 0x00011100;
    const uint32_t drv = driver(e, 0, 0x0A, kDispatch), out = e.buf(4);
    CHECK(e.k.IoCreateDevice(drv, 0, 0, 0x3A, 0, out) == st::SUCCESS);
    const uint32_t dev = e.k.mem.rd32(out);
    const uint32_t irp = e.k.IoAllocateIrp(2), iosb = e.buf(8), ev = e.buf(16);
    e.k.KeInitializeEvent(ev, 0, 0);
    e.k.mem.wr32(irp + 0x1C, iosb);
    e.k.mem.wr32(irp + 0x20, ev);
    // Caller fills the next location (IoGetNextIrpStackLocation) and a completion routine on it.
    const uint32_t next = e.k.mem.rd32(irp + 0x5C) - kSl;
    e.k.mem.wr8(next, 0x0A);
    e.k.mem.wr32(next + 0x1C, kCompletion);
    e.k.mem.wr32(next + 0x20, 0x1234);
    e.k.mem.wr8(next + 3, 0x40 | 0x80);  // invoke on success and error
    uint32_t seen_dev = 0, seen_ctx = 0;
    g.fn[kDispatch] = [&](const uint32_t* a) {
        CHECK(a[0] == dev && a[1] == irp);
        CHECK(e.k.mem.rd32(e.k.mem.rd32(irp + 0x5C) + 0x14) == dev);  // current location's DeviceObject
        e.k.mem.wr32(irp + 0x10, 0);
        e.k.mem.wr32(irp + 0x14, 77);
        e.k.IofCompleteRequest(irp, 0);
        return 0u;
    };
    g.fn[kCompletion] = [&](const uint32_t* a) {
        seen_dev = a[0];
        seen_ctx = a[2];
        return 0u;
    };
    CHECK(e.k.IofCallDriver(dev, irp) == 0);
    CHECK(g.calls.size() == 2 && g.calls[0] == kDispatch && g.calls[1] == kCompletion);
    CHECK(seen_ctx == 0x1234 && seen_dev == 0);  // the originator (top of the stack) gets no device
    CHECK(e.k.mem.rd32(iosb) == 0 && e.k.mem.rd32(iosb + 4) == 77);
    CHECK(e.k.mem.rd32(ev + 4) == 1);  // UserEvent signalled
    CHECK(e.k.mem.rd8(irp + 0x19) == 3);  // back above the stack
    e.k.IoFreeIrp(irp);
    CHECK(e.fatals.empty());
}

TEST(completion_more_processing_required_stops_and_missing_major_is_invalid) {
    Env e;
    Drivers g;
    g.attach(e.k);
    const uint32_t kCompletion = 0x00011100;
    const uint32_t drv = driver(e, 0, 0x0A, 0), out = e.buf(4), iosb = e.buf(8);
    CHECK(e.k.IoCreateDevice(drv, 0, 0, 0, 0, out) == st::SUCCESS);
    const uint32_t dev = e.k.mem.rd32(out);
    const uint32_t irp = e.k.IoAllocateIrp(1);
    e.k.mem.wr32(irp + 0x1C, iosb);
    e.k.mem.wr32(iosb, 0xFFFFFFFF);
    const uint32_t next = e.k.mem.rd32(irp + 0x5C) - kSl;
    e.k.mem.wr8(next, 0x0A);
    e.k.mem.wr32(next + 0x1C, kCompletion);
    e.k.mem.wr8(next + 3, 0x80);  // on error only
    g.fn[kCompletion] = [](const uint32_t*) { return 0xC0000016u; };  // STATUS_MORE_PROCESSING_REQUIRED
    // No dispatch routine for DEVICE_CONTROL: IoInvalidDeviceRequest completes with an error.
    CHECK(e.k.IofCallDriver(dev, irp) == 0xC0000010u);
    CHECK(g.calls.size() == 1 && g.calls[0] == kCompletion);
    CHECK(e.k.mem.rd32(irp + 0x10) == 0xC0000010u);
    CHECK(e.k.mem.rd32(iosb) == 0xFFFFFFFFu);  // completion halted: originator's status block untouched
    // IoInvalidDeviceRequest called directly.
    const uint32_t irp2 = e.k.IoAllocateIrp(1);
    CHECK(e.k.IoInvalidDeviceRequest(dev, irp2) == 0xC0000010u);
    // No stack location left: fails loudly.
    const uint32_t irp3 = e.k.IoAllocateIrp(0);
    e.k.IofCallDriver(dev, irp3);
    CHECK(e.fatals.size() == 1);
}

TEST(IoStartPacket_queues_while_busy_and_IoStartNextPacket_drains) {
    Env e;
    Drivers g;
    g.attach(e.k);
    const uint32_t kStartIo = 0x00011200;
    const uint32_t drv = driver(e, kStartIo, 0, 0), out = e.buf(4);
    CHECK(e.k.IoCreateDevice(drv, 0, 0, 0, 0, out) == st::SUCCESS);
    const uint32_t dev = e.k.mem.rd32(out);
    std::vector<uint32_t> started;
    std::vector<uint8_t> irqls;
    g.fn[kStartIo] = [&](const uint32_t* a) {
        started.push_back(a[1]);
        irqls.push_back(e.k.KeGetCurrentIrql());
        return 0u;
    };
    const uint32_t a = e.k.IoAllocateIrp(1), b = e.k.IoAllocateIrp(1), c = e.k.IoAllocateIrp(1);
    e.k.IoStartPacket(dev, a, 0);
    e.k.IoStartPacket(dev, b, 0);
    e.k.IoStartPacket(dev, c, 0);
    CHECK(started.size() == 1 && started[0] == a && e.k.mem.rd32(dev + 0x10) == a);
    CHECK(e.k.queued_packets(dev) == 2 && e.k.mem.rd8(dev + 0x2B) == 1);
    e.k.IoMarkIrpMustComplete(a);
    e.k.IoStartNextPacket(dev);
    e.k.IoStartNextPacketByKey(dev, 5);
    CHECK(started.size() == 3 && started[1] == b && started[2] == c);
    e.k.IoStartNextPacket(dev);
    CHECK(e.k.mem.rd8(dev + 0x2B) == 0 && e.k.mem.rd32(dev + 0x10) == 0 && e.k.queued_packets(dev) == 0);
    for (uint8_t l : irqls) CHECK(l == 2);  // StartIo at DISPATCH_LEVEL
    CHECK(e.k.KeGetCurrentIrql() == 0);
    CHECK(e.fatals.empty());
}

TEST(guest_routine_without_runtime_hook_fails_loudly) {
    Env e;
    const uint32_t drv = driver(e, 0x00011200, 0, 0), out = e.buf(4);
    CHECK(e.k.IoCreateDevice(drv, 0, 0, 0, 0, out) == st::SUCCESS);
    e.k.IoStartPacket(e.k.mem.rd32(out), e.k.IoAllocateIrp(1), 0);
    CHECK(e.fatals.size() == 1);
}
