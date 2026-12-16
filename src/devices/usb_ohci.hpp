// SPDX-License-Identifier: GPL-3.0-or-later
// USB OHCI host controller model (the MCPX's two controllers at 0xFED00000 and 0xFED08000) with a root hub and
// attachable USB devices (xid_gamepad.hpp). Enough of OHCI 1.0a for a title's own USB stack (XAPI drives the
// registers and the descriptor lists itself) to reset the controller, find a device on a root-hub port, enumerate
// it with control transfers and poll its interrupt endpoints:
//   - operational registers (OHCI 1.0a section 7): revision 1.0, control/command/interrupt registers, HCCA,
//     list heads, frame interval/number, root hub descriptor/status/port status with their write semantics;
//   - one service tick per 1 ms frame (tick()): FrameNumber into the HCCA, the periodic (interrupt) list for this
//     frame's slot of the HCCA interrupt table, then the control and bulk lists while their filled bits are set;
//     general TDs only (isochronous EDs are skipped); completed TDs go to the done queue, written back to the HCCA
//     once per frame with WritebackDoneHead; SOF every frame;
//   - interrupt line = MasterInterruptEnable && (HcInterruptStatus & HcInterruptEnable).
// Not modelled: isochronous transfers, low-speed devices, suspend/resume timing, frame-accurate bandwidth, the
// legacy emulation registers, and data toggle checking (devices never see a repeated packet).
// Source: OHCI 1.0a (Compaq, Microsoft, National Semiconductor, 1999) sections 4 and 7. ngbrecomp's xboxrecomp
// src/usb/ohci.c (MIT, commit 7f884229) was read for what XAPI touches; no code taken.
//
// Threading: register accesses (mmio_read/mmio_write) run inside the MMIO fault handler: no allocation, no locks.
// tick() runs in the scheduler's dispatch context (the runtime calls it from the vblank hook, a batch of frames per
// vblank) and is the only place that walks guest memory.
#pragma once
#include <cstdint>

#include "access_log.hpp"
#include "irq.hpp"
#include "mmio_bus.hpp"
#include "nv2a.hpp"  // RamView

namespace ngb::dev {

// A device on a root-hub port. Control transfers arrive as SETUP, data packets, and the status packet. Return
// values: bytes transferred, kStall, or kNak (try again in a later frame).
class UsbDevice {
public:
    static constexpr int kStall = -1, kNak = -2;
    virtual ~UsbDevice() = default;
    virtual void bus_reset() = 0;                // port reset: address 0, unconfigured
    virtual uint8_t address() const = 0;
    virtual bool full_speed() const { return true; }
    virtual int setup(const uint8_t pkt[8]) = 0;                  // 0 or kStall
    virtual int control_in(uint8_t* buf, int max) = 0;            // data or status stage (device to host)
    virtual int control_out(const uint8_t* buf, int len) = 0;     // data or status stage (host to device)
    virtual int data_in(uint8_t ep, uint8_t* buf, int max) = 0;   // interrupt/bulk IN
    virtual int data_out(uint8_t ep, const uint8_t* buf, int len) = 0;
    // The device answering at `addr` in this device's subtree (a hub forwards to its enabled downstream ports).
    virtual UsbDevice* find(uint8_t addr) { return address() == addr ? this : nullptr; }
};

// A USB 1.1 hub (class 9) with up to 4 downstream ports, as inside the Xbox controller (its gamepad on port 1, the
// memory-unit slots on ports 2 and 3). USB 2.0 specification chapter 11 (hub descriptor 11.23.2.1, port status
// and change bits 11.24.2.7, class requests 11.24.2); xemu builds the same topology (ui/xemu-input.c: a 3-port
// usb-hub per controller port, the XID device on its port 1; read only). Ports power up on SET_FEATURE(PORT_POWER);
// a reset enables the port at once.
class UsbHub final : public UsbDevice {
public:
    static constexpr unsigned kMaxPorts = 4;
    explicit UsbHub(unsigned ports = 3) : nports_(ports > kMaxPorts ? kMaxPorts : ports) {}
    void attach(unsigned port, UsbDevice* dev);  // 0-based downstream port

    void bus_reset() override;
    uint8_t address() const override { return address_; }
    int setup(const uint8_t pkt[8]) override;
    int control_in(uint8_t* buf, int max) override;
    int control_out(const uint8_t* buf, int len) override;
    int data_in(uint8_t ep, uint8_t* buf, int max) override;
    int data_out(uint8_t, const uint8_t*, int) override { return kStall; }
    UsbDevice* find(uint8_t addr) override;

    uint16_t port_status(unsigned p) const { return p < nports_ ? status_[p] : 0; }
    uint16_t port_change(unsigned p) const { return p < nports_ ? change_[p] : 0; }
    bool configured() const { return config_ != 0; }

private:
    int prepare_in();
    void no_data_request();
    unsigned nports_;
    UsbDevice* child_[kMaxPorts] = {};
    uint16_t status_[kMaxPorts] = {}, change_[kMaxPorts] = {};
    uint8_t address_ = 0, pending_address_ = 0, config_ = 0;
    uint8_t req_[8] = {};
    bool has_req_ = false, stalled_ = false;
    uint8_t resp_[32] = {};
    int resp_len_ = 0, resp_pos_ = 0;
};

class OhciController {
public:
    static constexpr uint32_t kSize = 0x1000;
    static constexpr unsigned kPorts = 4;  // MCPX root hub ports per controller (xboxdevwiki "USB", (1); unverified)
    // Register offsets (OHCI 1.0a section 7).
    enum : uint32_t {
        HcRevision = 0x00, HcControl = 0x04, HcCommandStatus = 0x08, HcInterruptStatus = 0x0C,
        HcInterruptEnable = 0x10, HcInterruptDisable = 0x14, HcHCCA = 0x18, HcPeriodCurrentED = 0x1C,
        HcControlHeadED = 0x20, HcControlCurrentED = 0x24, HcBulkHeadED = 0x28, HcBulkCurrentED = 0x2C,
        HcDoneHead = 0x30, HcFmInterval = 0x34, HcFmRemaining = 0x38, HcFmNumber = 0x3C, HcPeriodicStart = 0x40,
        HcLSThreshold = 0x44, HcRhDescriptorA = 0x48, HcRhDescriptorB = 0x4C, HcRhStatus = 0x50,
        HcRhPortStatus = 0x54,
    };
    // HcInterruptStatus / Enable bits.
    enum : uint32_t {
        SO = 1u << 0, WDH = 1u << 1, SF = 1u << 2, RD = 1u << 3, UE = 1u << 4, FNO = 1u << 5, RHSC = 1u << 6,
        OC = 1u << 30, MIE = 1u << 31,
    };
    // HcControl.
    enum : uint32_t { PLE = 1u << 2, IE = 1u << 3, CLE = 1u << 4, BLE = 1u << 5, HCFS_MASK = 3u << 6, IR = 1u << 8 };
    enum : uint32_t { HCFS_RESET = 0u << 6, HCFS_RESUME = 1u << 6, HCFS_OPERATIONAL = 2u << 6, HCFS_SUSPEND = 3u << 6 };
    // HcCommandStatus.
    enum : uint32_t { HCR = 1u << 0, CLF = 1u << 1, BLF = 1u << 2, OCR = 1u << 3 };
    // HcRhPortStatus read bits / change bits.
    enum : uint32_t {
        CCS = 1u << 0, PES = 1u << 1, PSS = 1u << 2, POCI = 1u << 3, PRS = 1u << 4, PPS = 1u << 8, LSDA = 1u << 9,
        CSC = 1u << 16, PESC = 1u << 17, PSSC = 1u << 18, OCIC = 1u << 19, PRSC = 1u << 20,
    };
    // TD condition codes used here.
    enum : uint32_t { CC_NOERROR = 0, CC_STALL = 4, CC_DATAUNDERRUN = 9, CC_DEVICENOTRESPONDING = 5 };

    explicit OhciController(IrqSource line) : line_(line) { reset(); }
    OhciController(const OhciController&) = delete;
    OhciController& operator=(const OhciController&) = delete;

    void reset();  // hardware reset: registers to their reset values, ports keep their devices (connect change set)
    void set_ram(RamView ram) { ram_ = ram; }
    void set_irq_sink(IrqSink* s) {
        irq_ = s;
        update_irq();
    }
    // Plugs a device into root-hub port 0..kPorts-1 (nullptr unplugs). Sets the connect status change.
    void attach(unsigned port, UsbDevice* dev);

    mem::MmioOps ops() { return mem::MmioOps{this, &OhciController::mmio_read, &OhciController::mmio_write}; }
    static bool mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value);
    static bool mmio_write(void* user, uint32_t off, unsigned size, uint64_t value);

    // Runs `frames` 1 ms frames (dispatch context). Returns the number of TDs retired.
    unsigned tick(unsigned frames);

    struct Stats {
        uint64_t reads = 0, writes = 0, frames = 0, tds = 0, setups = 0, stalls = 0, naks = 0, writebacks = 0;
    };
    const Stats& stats() const { return st_; }
    const AccessLog& log() const { return log_; }  // newest register accesses (diagnostics)
    uint32_t reg(uint32_t off) const { return off / 4 < kRegs ? r_[off / 4] : 0; }

private:
    static constexpr unsigned kRegs = (HcRhPortStatus + 4 * kPorts) / 4;
    uint32_t& R(uint32_t off) { return r_[off / 4]; }
    uint32_t rd(uint32_t off) const;
    void wr(uint32_t off, uint32_t v);
    void port_write(unsigned p, uint32_t v);
    void raise(uint32_t bits);
    void update_irq();
    void frame();
    unsigned run_list(uint32_t head, bool periodic, unsigned& budget);  // budget: TDs left this frame
    bool run_ed(uint32_t ed, unsigned& budget);  // true if any TD was retired
    UsbDevice* device_at(uint8_t addr) const;
    uint32_t rd32(uint32_t pa) const;
    void wr32(uint32_t pa, uint32_t v);
    bool copy(uint32_t cbp, uint32_t be, uint8_t* buf, uint32_t len, bool to_guest);

    IrqSource line_;
    IrqSink* irq_ = nullptr;
    RamView ram_;
    uint32_t r_[kRegs] = {};
    UsbDevice* port_dev_[kPorts] = {};
    uint32_t done_head_ = 0;
    Stats st_;
    AccessLog log_;
};

}  // namespace ngb::dev
