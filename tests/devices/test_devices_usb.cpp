// SPDX-License-Identifier: GPL-3.0-or-later
// OHCI host controller model + XID gamepad (src/devices/usb_ohci.*, xid_gamepad.*), driven the way a host
// controller driver does it: registers through the MMIO callbacks, endpoint and transfer descriptors in a synthetic
// RAM, one tick per frame. All values synthetic; descriptor layout per OHCI 1.0a section 4.
#include "usb_ohci.hpp"
#include "xid_gamepad.hpp"

#include <cstring>

#include "../platform/check.hpp"

using namespace ngb;
using namespace ngb::dev;
using O = OhciController;

namespace {

uint8_t g_ram[0x20000];
uint8_t* map(void*, uint32_t pa, uint32_t len) { return pa < sizeof g_ram && len <= sizeof g_ram - pa ? g_ram + pa : nullptr; }
void w32(uint32_t pa, uint32_t v) { std::memcpy(g_ram + pa, &v, 4); }
uint32_t r32(uint32_t pa) { uint32_t v; std::memcpy(&v, g_ram + pa, 4); return v; }

platform::XboxPad g_pad;
struct TestSource final : platform::IXboxPadSource {
    platform::XboxPadSnapshot read(int port) const override {
        platform::XboxPadSnapshot s;
        s.connected = port == 0;
        if (s.connected) s.pad = g_pad;
        return s;
    }
    void rumble(int, std::uint16_t l, std::uint16_t r) override { left = l, right = r; }
    std::uint16_t left = 0, right = 0;
};
TestSource g_src;

struct Rig {
    O hc{IrqSource::Usb0};
    XidGamepad pad{0, &g_src};
    IrqLatch irq;
    static constexpr uint32_t HCCA = 0x1000, CED = 0x2000, IED = 0x2100, TDS = 0x3000, BUF = 0x8000;
    Rig() {
        std::memset(g_ram, 0, sizeof g_ram);
        hc.set_ram(RamView{nullptr, map});
        hc.set_irq_sink(&irq);
        hc.attach(0, &pad);
    }
    uint32_t r(uint32_t off) { uint64_t v = 0; O::mmio_read(&hc, off, 4, v); return uint32_t(v); }
    void w(uint32_t off, uint32_t v) { O::mmio_write(&hc, off, 4, v); }
    // General TD at slot i: pid 0 SETUP / 1 OUT / 2 IN, rounding on, buffer [buf, buf+len).
    uint32_t td(unsigned i, uint32_t pid, uint32_t buf, uint32_t len, uint32_t next) {
        const uint32_t a = TDS + 0x10 * i;
        w32(a, (1u << 18) | (pid << 19) | (0xFu << 28));
        w32(a + 4, len ? buf : 0);
        w32(a + 8, next);
        w32(a + 12, len ? buf + len - 1 : 0);
        return a;
    }
    // Control transfer on the control ED at address addr: SETUP, optional data IN/OUT, status. Returns the bytes.
    int control(uint8_t addr, const uint8_t setup[8], bool in, uint32_t len) {
        std::memcpy(g_ram + BUF, setup, 8);
        std::memset(g_ram + BUF + 0x100, 0xEE, 0x100);
        const uint32_t tail = TDS + 0x10 * 8;
        uint32_t t2 = td(2, in ? 1 : 2, 0, 0, tail);                       // status: opposite direction, no data
        uint32_t t1 = len ? td(1, in ? 2 : 1, BUF + 0x100, len, t2) : t2;  // data
        td(0, 0, BUF, 8, t1);
        w32(CED, addr | (64u << 16));     // FA, EN 0, direction from TD, MPS 64
        w32(CED + 4, tail);
        w32(CED + 8, TDS);
        w32(CED + 12, 0);
        w(O::HcCommandStatus, O::CLF);
        hc.tick(2);
        const uint32_t cbp = r32(t1 + 4);
        return len ? int(cbp ? cbp - (BUF + 0x100) : len) : 0;
    }
};

}  // namespace

TEST(controller_reset_root_hub_and_port_reset) {
    Rig g;
    CHECK(g.r(O::HcRevision) == 0x10 && (g.r(O::HcRhDescriptorA) & 0xFF) == O::kPorts);
    CHECK(g.r(O::HcFmInterval) == 0x27782EDF);
    const uint32_t ps = g.r(O::HcRhPortStatus);
    CHECK((ps & O::CCS) && (ps & O::CSC) && (ps & O::PPS) && !(ps & O::PES));
    CHECK(!(g.r(O::HcRhPortStatus + 4) & O::CCS));
    // Root hub status change raises the line only once enabled with MIE.
    CHECK(!g.irq.asserted(IrqSource::Usb0));
    g.w(O::HcInterruptEnable, O::RHSC | O::MIE);
    CHECK(g.irq.asserted(IrqSource::Usb0));
    g.w(O::HcRhPortStatus, O::CSC);  // write 1 to clear the change
    g.w(O::HcInterruptStatus, O::RHSC);
    CHECK(!g.irq.asserted(IrqSource::Usb0));
    g.w(O::HcRhPortStatus, O::PRS);  // SetPortReset: completes at once
    const uint32_t after = g.r(O::HcRhPortStatus);
    CHECK((after & O::PES) && (after & O::PRSC) && !(after & O::PRS));
    CHECK(g.irq.asserted(IrqSource::Usb0));
    g.w(O::HcRhPortStatus + 4, O::PES);  // SetPortEnable on an empty port: only a connect change
    CHECK(!(g.r(O::HcRhPortStatus + 4) & O::PES) && (g.r(O::HcRhPortStatus + 4) & O::CSC));
    // Software reset: back to reset values, UsbSuspend.
    g.w(O::HcInterruptEnable, O::SF);
    g.w(O::HcCommandStatus, O::HCR);
    CHECK((g.r(O::HcControl) & O::HCFS_MASK) == O::HCFS_SUSPEND && g.r(O::HcInterruptEnable) == 0);
}

TEST(enumerate_gamepad_and_poll_reports) {
    Rig g;
    g.w(O::HcHCCA, Rig::HCCA);
    g.w(O::HcControlHeadED, Rig::CED);
    g.w(O::HcRhPortStatus, O::PRS);
    g.w(O::HcControl, O::HCFS_OPERATIONAL | O::CLE | O::PLE);
    g.w(O::HcInterruptEnable, O::WDH | O::MIE);

    const uint8_t get_dev[8] = {0x80, 6, 0, 1, 0, 0, 18, 0};
    CHECK(g.control(0, get_dev, true, 18) == 18);
    CHECK(g_ram[Rig::BUF + 0x100] == 18 && g_ram[Rig::BUF + 0x108] == 0x5E && g_ram[Rig::BUF + 0x10A] == 0x89);
    CHECK(g.hc.stats().tds == 3 && g.hc.stats().setups == 1);
    // Done queue written back to the HCCA (newest first: the status TD), WDH raised and the line up.
    CHECK((r32(Rig::HCCA + 0x84) & ~1u) == Rig::TDS + 0x20 && (g.r(O::HcInterruptStatus) & O::WDH));
    CHECK(g.irq.asserted(IrqSource::Usb0));
    CHECK((r32(Rig::TDS) >> 28) == O::CC_NOERROR && r32(Rig::HCCA + 0x80) == g.r(O::HcFmNumber));
    g.w(O::HcInterruptStatus, O::WDH);

    const uint8_t set_addr[8] = {0x00, 5, 7, 0, 0, 0, 0, 0};
    CHECK(g.control(0, set_addr, false, 0) == 0 && g.pad.address() == 7);
    g.w(O::HcInterruptStatus, O::WDH);
    const uint8_t get_cfg[8] = {0x80, 6, 0, 2, 0, 0, 0xFF, 0};
    CHECK(g.control(7, get_cfg, true, 64) == 32);  // short packet with rounding: CBP points after the data
    CHECK(g_ram[Rig::BUF + 0x100 + 14] == 0x58 && g_ram[Rig::BUF + 0x100 + 15] == 0x42);
    g.w(O::HcInterruptStatus, O::WDH);
    const uint8_t xid[8] = {0xC1, 6, 0, 0x42, 0, 0, 16, 0};
    CHECK(g.control(7, xid, true, 16) == 16 && g_ram[Rig::BUF + 0x101] == 0x42 && g_ram[Rig::BUF + 0x106] == 20);
    g.w(O::HcInterruptStatus, O::WDH);
    const uint8_t bad[8] = {0x80, 6, 0, 3, 0, 0, 4, 0};  // string descriptor: stalls, halts the ED
    g.control(7, bad, true, 4);
    CHECK((r32(Rig::TDS + 0x10) >> 28) == O::CC_STALL && (r32(Rig::CED + 8) & 1u));
    g.w(O::HcInterruptStatus, O::WDH);
    const uint8_t set_cfg[8] = {0x00, 9, 1, 0, 0, 0, 0, 0};
    CHECK(g.control(7, set_cfg, false, 0) == 0 && g.pad.configured());

    // Interrupt IN endpoint 1 on the periodic list (every slot of the interrupt table points at it).
    for (uint32_t i = 0; i < 32; ++i) w32(Rig::HCCA + 4 * i, Rig::IED);
    const uint32_t tail = Rig::TDS + 0x100;
    g.td(10, 2, Rig::BUF + 0x200, 20, tail);
    w32(Rig::IED, 7 | (1u << 7) | (2u << 11) | (32u << 16));  // FA 7, EN 1, direction IN
    w32(Rig::IED + 4, tail);
    w32(Rig::IED + 8, Rig::TDS + 0xA0);
    w32(Rig::IED + 12, 0);
    g_pad = platform::XboxPad();
    g_pad.buttons = platform::XB_START;
    g_pad.analog[platform::XA_A] = 0xFF;
    g_pad.lx = -2;
    g.hc.tick(1);
    CHECK((r32(Rig::IED + 8) & ~0xFu) == tail && g.pad.reports() == 1);
    CHECK(g_ram[Rig::BUF + 0x200 + 1] == 20 && g_ram[Rig::BUF + 0x202] == platform::XB_START);
    CHECK(g_ram[Rig::BUF + 0x204] == 0xFF && g_ram[Rig::BUF + 0x20C] == 0xFE && g_ram[Rig::BUF + 0x20D] == 0xFF);
    // Unchanged state: the next poll NAKs and the TD stays queued.
    g.td(11, 2, Rig::BUF + 0x300, 20, tail + 0x10);
    w32(Rig::IED + 4, tail + 0x10);
    w32(Rig::IED + 8, Rig::TDS + 0xB0);
    g.hc.tick(3);
    CHECK((r32(Rig::IED + 8) & ~0xFu) == Rig::TDS + 0xB0 && g.hc.stats().naks >= 1);
    g_pad.buttons = 0;
    g.hc.tick(1);
    CHECK((r32(Rig::IED + 8) & ~0xFu) == tail + 0x10 && g.pad.reports() == 2);
}

TEST(malformed_guest_lists_are_bounded) {
    // Untrusted guest pointers: a self-linked ED, a self-linked TD, a TD outside RAM, BE below CBP. tick() must
    // return, stay inside RAM and retire at most the per-frame TD budget (64) across all lists.
    Rig g;
    g.w(O::HcHCCA, Rig::HCCA);
    g.w(O::HcRhPortStatus, O::PRS);
    w32(Rig::CED, 0 | (8u << 16));
    w32(Rig::CED + 4, Rig::TDS + 0x100);  // tail never reached
    w32(Rig::CED + 8, Rig::TDS);
    w32(Rig::CED + 12, Rig::CED);         // ED cycle
    g.td(0, 2, Rig::BUF, 8, Rig::TDS);    // TD cycle
    w32(Rig::IED, 0 | (2u << 11) | (8u << 16));
    w32(Rig::IED + 4, 0);
    w32(Rig::IED + 8, 0xFFFFFF00u);       // TD outside RAM
    w32(Rig::IED + 12, Rig::IED);
    for (uint32_t i = 0; i < 32; ++i) w32(Rig::HCCA + 4 * i, Rig::IED);
    g.w(O::HcControlHeadED, Rig::CED);
    g.w(O::HcControl, O::HCFS_OPERATIONAL | O::CLE | O::PLE);
    g.w(O::HcCommandStatus, O::CLF);
    const unsigned retired = g.hc.tick(1);
    CHECK(retired <= 64 && retired > 0);
    CHECK(g.hc.tick(3) <= 3 * 64);
    // BE below CBP on the same page: the length is clamped, the copy stays within the staging buffer and RAM.
    Rig h;
    h.w(O::HcHCCA, Rig::HCCA);
    h.w(O::HcRhPortStatus, O::PRS);
    const uint32_t t = h.td(0, 2, Rig::BUF + 0x80, 8, Rig::TDS + 0x10);
    w32(t + 12, Rig::BUF);
    w32(Rig::CED, 0 | (8u << 16));
    w32(Rig::CED + 4, Rig::TDS + 0x10);
    w32(Rig::CED + 8, Rig::TDS);
    h.w(O::HcControlHeadED, Rig::CED);
    h.w(O::HcControl, O::HCFS_OPERATIONAL | O::CLE);
    h.w(O::HcCommandStatus, O::CLF);
    CHECK(h.hc.tick(1) == 1);
}

TEST(toggle_carry_and_software_reset_keep_root_hub) {
    Rig g;
    g.w(O::HcHCCA, Rig::HCCA);
    g.w(O::HcControlHeadED, Rig::CED);
    g.w(O::HcRhPortStatus, O::PRS);
    g.w(O::HcControl, O::HCFS_OPERATIONAL | O::CLE | O::IR);
    const uint8_t get_dev[8] = {0x80, 6, 0, 1, 0, 0, 18, 0};
    CHECK(g.control(0, get_dev, true, 18) == 18);
    // Three TDs with toggle from the ED (T = 00): carry 0 -> SETUP 1 packet -> 1, IN 18 bytes / MPS 64 -> 0,
    // status -> 1. Each retired TD records T[1] = 1 and the next toggle.
    CHECK((r32(Rig::CED + 8) & 2u) == 2u);
    CHECK(((r32(Rig::TDS) >> 24) & 3u) == 3u && ((r32(Rig::TDS + 0x10) >> 24) & 3u) == 2u);
    const uint32_t ps = g.r(O::HcRhPortStatus);
    CHECK(ps & O::PES);
    g.w(O::HcCommandStatus, O::HCR);
    CHECK(g.r(O::HcRhPortStatus) == ps && (g.r(O::HcControl) & O::IR));
    CHECK((g.r(O::HcControl) & O::HCFS_MASK) == O::HCFS_SUSPEND);
}

TEST(rumble_output_report_reaches_the_source) {
    Rig g;
    const uint8_t setup_cfg[8] = {0x00, 9, 1, 0, 0, 0, 0, 0};
    g.pad.setup(setup_cfg);
    uint8_t st[1];
    g.pad.control_in(st, 0);
    CHECK(g.pad.configured());
    const uint8_t rep[6] = {0x00, 6, 0x34, 0x12, 0x78, 0x56};
    CHECK(g.pad.data_out(2, rep, 6) == 6 && g_src.left == 0x1234 && g_src.right == 0x5678);
    CHECK(g.pad.data_out(1, rep, 6) == UsbDevice::kStall);
}

// The controller's internal hub: power and reset its port 1 through class requests, then the gamepad behind it
// answers at address 0 and takes its own address; the status-change endpoint reports the port.
TEST(hub_exposes_the_gamepad_after_power_and_reset) {
    UsbHub hub(3);
    XidGamepad pad(0, &g_src);
    hub.attach(0, &pad);
    auto req = [&](const uint8_t s[8], uint8_t* in, int n) {
        hub.setup(s);
        int got = 0;
        if (s[0] & 0x80) { got = hub.control_in(in, n); hub.control_out(nullptr, 0); }
        else hub.control_in(in, 0);
        return got;
    };
    uint8_t buf[32];
    const uint8_t set_addr[8] = {0x00, 5, 2, 0, 0, 0, 0, 0}, set_cfg[8] = {0x00, 9, 1, 0, 0, 0, 0, 0};
    req(set_addr, buf, 0);
    req(set_cfg, buf, 0);
    CHECK(hub.address() == 2 && hub.configured() && hub.find(0) == nullptr);
    const uint8_t hub_desc[8] = {0xA0, 6, 0, 0x29, 0, 0, 9, 0};
    CHECK(req(hub_desc, buf, 9) == 9 && buf[1] == 0x29 && buf[2] == 3);
    CHECK(hub.data_in(1, buf, 1) == UsbDevice::kNak);
    const uint8_t power1[8] = {0x23, 3, 8, 0, 1, 0, 0, 0}, reset1[8] = {0x23, 3, 4, 0, 1, 0, 0, 0};
    req(power1, buf, 0);
    CHECK((hub.port_status(0) & 0x101) == 0x101 && (hub.port_change(0) & 1));
    CHECK(hub.data_in(1, buf, 1) == 1 && buf[0] == 0x02);  // bit 1: port 1 changed
    const uint8_t clr_c_conn[8] = {0x23, 1, 16, 0, 1, 0, 0, 0}, clr_c_reset[8] = {0x23, 1, 20, 0, 1, 0, 0, 0};
    req(clr_c_conn, buf, 0);
    req(reset1, buf, 0);
    CHECK((hub.port_status(0) & 2) && (hub.port_change(0) & 0x10));
    const uint8_t get_ps[8] = {0xA3, 0, 0, 0, 1, 0, 4, 0};
    CHECK(req(get_ps, buf, 4) == 4 && (buf[0] & 3) == 3 && buf[2] == 0x10);
    req(clr_c_reset, buf, 0);
    CHECK(hub.port_change(0) == 0 && hub.find(0) == &pad);  // the gamepad answers at the default address
    const uint8_t pad_addr[8] = {0x00, 5, 3, 0, 0, 0, 0, 0};
    pad.setup(pad_addr);
    pad.control_in(buf, 0);
    CHECK(hub.find(3) == &pad && hub.find(2) == &hub);
    const uint8_t bad[8] = {0x23, 3, 4, 0, 9, 0, 0, 0};  // port 9 does not exist
    hub.setup(bad);
    CHECK(hub.control_in(buf, 0) == UsbDevice::kStall);
}
