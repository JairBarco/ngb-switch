// SPDX-License-Identifier: GPL-3.0-or-later
#include "usb_ohci.hpp"

#include <cstring>

namespace ngb::dev {

namespace {
constexpr uint32_t kFmIntervalReset = 0x27782EDFu;  // FSMPS 0x2778, FI 0x2EDF (11999: 12000 bit times per frame)
constexpr uint32_t kLsThresholdReset = 0x0628u;
// RhDescriptorA: NDP ports, NPS (no power switching: ports always powered), NOCP (no over-current), POTPGT 1.
constexpr uint32_t kRhDescA = OhciController::kPorts | (1u << 9) | (1u << 12) | (1u << 24);
constexpr uint32_t kChangeBits = OhciController::CSC | OhciController::PESC | OhciController::PSSC |
                                 OhciController::OCIC | OhciController::PRSC;
constexpr unsigned kTdBudgetPerFrame = 64, kEdLimit = 128;
uint8_t g_buf[8192];  // TD data staging; tick() runs on one thread (dispatch context)
}  // namespace

void OhciController::reset() {
    for (uint32_t& v : r_) v = 0;
    R(HcRevision) = 0x10;  // OHCI 1.0
    R(HcFmInterval) = kFmIntervalReset;
    R(HcLSThreshold) = kLsThresholdReset;
    R(HcRhDescriptorA) = kRhDescA;
    done_head_ = 0;
    for (unsigned p = 0; p < kPorts; ++p) R(HcRhPortStatus + 4 * p) = PPS | (port_dev_[p] ? (CCS | CSC) : 0);
    update_irq();
}

void OhciController::attach(unsigned port, UsbDevice* dev) {
    if (port >= kPorts) return;
    port_dev_[port] = dev;
    uint32_t& ps = R(HcRhPortStatus + 4 * port);
    ps = (ps & ~(CCS | PES | PSS | PRS | LSDA)) | CSC | (dev ? CCS : 0) | (dev && !dev->full_speed() ? LSDA : 0);
    raise(RHSC);
}

uint32_t OhciController::rd(uint32_t off) const {
    switch (off) {
    case HcInterruptDisable: return r_[HcInterruptEnable / 4];
    case HcFmRemaining: return r_[HcFmInterval / 4] & 0x3FFF;
    default: return off / 4 < kRegs ? r_[off / 4] : 0;
    }
}

void OhciController::wr(uint32_t off, uint32_t v) {
    switch (off) {
    case HcRevision: case HcDoneHead: case HcFmRemaining: case HcFmNumber: return;  // read-only
    case HcControl: R(HcControl) = v & 0x7FF; return;
    case HcCommandStatus:
        if (v & HCR) {
            reset();
            R(HcControl) = HCFS_SUSPEND;  // a software reset leaves the controller in UsbSuspend (section 7.1.2)
            return;
        }
        R(HcCommandStatus) |= v & (CLF | BLF | OCR);
        return;
    case HcInterruptStatus: R(HcInterruptStatus) &= ~v; update_irq(); return;
    case HcInterruptEnable: R(HcInterruptEnable) |= v; update_irq(); return;
    case HcInterruptDisable: R(HcInterruptEnable) &= ~v; update_irq(); return;
    case HcHCCA: R(HcHCCA) = v & ~0xFFu; return;
    case HcPeriodCurrentED: case HcControlHeadED: case HcControlCurrentED: case HcBulkHeadED: case HcBulkCurrentED:
        R(off) = v & ~0xFu;
        return;
    case HcRhDescriptorA: R(off) = (v & ~0xFFu) | kPorts; return;
    case HcRhStatus:
        // LPS/LPSC (global power) and remote-wakeup enables have nothing to switch here; OCIC is write-1-to-clear.
        R(HcRhStatus) &= ~(v & (1u << 17));
        return;
    default:
        if (off >= HcRhPortStatus && off < HcRhPortStatus + 4 * kPorts) {
            port_write((off - HcRhPortStatus) / 4, v);
            return;
        }
        if (off / 4 < kRegs) R(off) = v;
    }
}

// HcRhPortStatus writes (section 7.4.4): the low bits are commands, the change bits write-1-to-clear.
void OhciController::port_write(unsigned p, uint32_t v) {
    uint32_t& ps = R(HcRhPortStatus + 4 * p);
    const bool connected = ps & CCS;
    if (v & CCS) ps &= ~PES;                                           // ClearPortEnable
    if (v & PES) { if (connected) ps |= PES; else ps |= CSC; }         // SetPortEnable
    if (v & PSS) { if (connected) ps |= PSS; else ps |= CSC; }         // SetPortSuspend
    if ((v & POCI) && (ps & PSS)) ps = (ps & ~PSS) | PSSC;             // ClearSuspendStatus
    if (v & PRS) {                                                      // SetPortReset: completes at once
        if (connected) {
            if (port_dev_[p]) port_dev_[p]->bus_reset();
            ps = (ps & ~(PRS | PSS)) | PES | PRSC;
        } else {
            ps |= CSC;
        }
    }
    if (v & PPS) ps |= PPS;                                             // SetPortPower (always powered)
    ps &= ~(v & kChangeBits);
    if (ps & kChangeBits) raise(RHSC);
}

void OhciController::raise(uint32_t bits) {
    R(HcInterruptStatus) |= bits;
    update_irq();
}

void OhciController::update_irq() {
    const uint32_t en = r_[HcInterruptEnable / 4];
    const bool on = (en & MIE) && (r_[HcInterruptStatus / 4] & en & ~MIE);
    if (irq_) irq_->set_level(line_, on);
}

bool OhciController::mmio_read(void* user, uint32_t off, unsigned size, uint64_t& value) {
    auto* c = static_cast<OhciController*>(user);
    ++c->st_.reads;
    const uint32_t v = c->rd(off & ~3u);
    value = size >= 4 ? v : (v >> (8 * (off & 3))) & ((1ull << (8 * size)) - 1);
    return true;
}

bool OhciController::mmio_write(void* user, uint32_t off, unsigned size, uint64_t value) {
    auto* c = static_cast<OhciController*>(user);
    ++c->st_.writes;
    if (size < 4) {
        // Narrow writes: merge into the current value (the driver uses 32-bit accesses; W1C registers get only the
        // written bits as ones).
        const unsigned sh = 8 * (off & 3);
        const uint32_t mask = static_cast<uint32_t>(((1ull << (8 * size)) - 1) << sh);
        const uint32_t bits = static_cast<uint32_t>(value << sh) & mask;
        const uint32_t a = off & ~3u;
        const bool w1c = a == HcInterruptStatus || a == HcInterruptEnable || a == HcInterruptDisable ||
                         a == HcCommandStatus || a >= HcRhPortStatus;
        c->wr(a, w1c ? bits : (c->rd(a) & ~mask) | bits);
        return true;
    }
    c->wr(off & ~3u, static_cast<uint32_t>(value));
    return true;
}

// ---- frame processing (dispatch context) ----

uint32_t OhciController::rd32(uint32_t pa) const {
    const uint8_t* p = ram_ ? ram_.map(ram_.user, pa, 4) : nullptr;
    if (!p) return 0;
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

void OhciController::wr32(uint32_t pa, uint32_t v) {
    uint8_t* p = ram_ ? ram_.map(ram_.user, pa, 4) : nullptr;
    if (p) std::memcpy(p, &v, 4);
}

// A general TD's buffer is CBP..BE and may cross one 4 KiB page: the second part starts at BE's page.
bool OhciController::copy(uint32_t cbp, uint32_t be, uint8_t* buf, uint32_t len, bool to_guest) {
    uint32_t first = len;
    if ((cbp & ~0xFFFu) != (be & ~0xFFFu)) first = 0x1000 - (cbp & 0xFFF);
    if (first > len) first = len;
    uint8_t* a = first ? ram_.map(ram_.user, cbp, first) : nullptr;
    uint8_t* b = len > first ? ram_.map(ram_.user, be & ~0xFFFu, len - first) : nullptr;
    if ((first && !a) || (len > first && !b)) return false;
    if (to_guest) {
        if (first) std::memcpy(a, buf, first);
        if (len > first) std::memcpy(b, buf + first, len - first);
    } else {
        if (first) std::memcpy(buf, a, first);
        if (len > first) std::memcpy(buf + first, b, len - first);
    }
    return true;
}

UsbDevice* OhciController::device_at(uint8_t addr) const {
    for (unsigned p = 0; p < kPorts; ++p) {
        UsbDevice* d = port_dev_[p];
        if (d && (r_[(HcRhPortStatus + 4 * p) / 4] & PES) && d->address() == addr) return d;
    }
    return nullptr;
}

bool OhciController::run_ed(uint32_t ed, unsigned& budget) {
    const uint32_t d0 = rd32(ed);
    if (d0 & ((1u << 14) | (1u << 15))) return false;  // sKip, or an isochronous ED (not modelled)
    const uint32_t tail = rd32(ed + 4) & ~0xFu;
    uint32_t headp = rd32(ed + 8);
    bool retired = false;
    while (budget && !(headp & 1u) && (headp & ~0xFu) != tail) {
        const uint32_t td = headp & ~0xFu;
        const uint32_t t0 = rd32(td), cbp = rd32(td + 4), next = rd32(td + 8), be = rd32(td + 12);
        const uint32_t ed_dir = (d0 >> 11) & 3, td_dir = (t0 >> 19) & 3;
        const uint32_t pid = (ed_dir == 1 || ed_dir == 2) ? ed_dir : td_dir;  // 0 SETUP, 1 OUT, 2 IN
        const uint8_t fa = d0 & 0x7F, en = (d0 >> 7) & 0xF;
        uint32_t len = 0;
        if (cbp) len = (cbp & ~0xFFFu) == (be & ~0xFFFu) ? be - cbp + 1 : (0x1000 - (cbp & 0xFFF)) + (be & 0xFFF) + 1;
        if (len > sizeof g_buf) len = sizeof g_buf;
        UsbDevice* dev = device_at(fa);
        int rc;
        if (!dev) {
            rc = UsbDevice::kStall;  // reported as DeviceNotResponding below
        } else if (pid == 0) {
            rc = len >= 8 && copy(cbp, be, g_buf, 8, false) ? dev->setup(g_buf) : UsbDevice::kStall;
            if (rc == 0) rc = 8;
            ++st_.setups;
        } else if (pid == 2) {
            rc = en == 0 ? dev->control_in(g_buf, static_cast<int>(len)) : dev->data_in(en, g_buf, static_cast<int>(len));
            if (rc > static_cast<int>(len)) rc = static_cast<int>(len);
            if (rc > 0 && !copy(cbp, be, g_buf, static_cast<uint32_t>(rc), true)) rc = UsbDevice::kStall;
        } else {
            if (len && !copy(cbp, be, g_buf, len, false)) rc = UsbDevice::kStall;
            else rc = en == 0 ? dev->control_out(g_buf, static_cast<int>(len)) : dev->data_out(en, g_buf, static_cast<int>(len));
        }
        if (rc == UsbDevice::kNak) {
            ++st_.naks;
            break;  // the TD stays; retried in a later frame
        }
        uint32_t cc = CC_NOERROR;
        uint32_t n = rc > 0 ? static_cast<uint32_t>(rc) : 0;
        if (!dev) cc = CC_DEVICENOTRESPONDING;
        else if (rc == UsbDevice::kStall) cc = CC_STALL, ++st_.stalls;
        else if (n < len && !(t0 & (1u << 18))) cc = CC_DATAUNDERRUN;  // short packet without bufferRounding
        uint32_t new_cbp = 0;
        if (n < len && cbp) {
            new_cbp = cbp + n;
            if ((cbp & ~0xFFFu) != (be & ~0xFFFu) && n >= 0x1000 - (cbp & 0xFFF))
                new_cbp = (be & ~0xFFFu) + (n - (0x1000 - (cbp & 0xFFF)));
        }
        // Retire: condition code, error count 0, data toggle taken from the TD (MSB set: toggle from the TD).
        wr32(td, (t0 & ~((0xFu << 28) | (3u << 26))) | (cc << 28));
        wr32(td + 4, cc == CC_NOERROR || n < len ? new_cbp : cbp);
        wr32(td + 8, done_head_);
        done_head_ = td;
        R(HcDoneHead) = done_head_;
        headp = (next & ~0xFu) | (headp & 2u) | (cc != CC_NOERROR ? 1u : 0u);
        wr32(ed + 8, headp);
        ++st_.tds;
        --budget;
        retired = true;
    }
    return retired;
}

unsigned OhciController::run_list(uint32_t head, bool, unsigned budget) {
    unsigned pending = 0;
    for (unsigned i = 0; head && i < kEdLimit && budget; ++i) {
        run_ed(head, budget);
        const uint32_t tail = rd32(head + 4) & ~0xFu, hp = rd32(head + 8);
        if (!(hp & 1u) && (hp & ~0xFu) != tail && !(rd32(head) & (1u << 14))) ++pending;
        head = rd32(head + 12) & ~0xFu;
    }
    return pending;
}

void OhciController::frame() {
    if ((R(HcControl) & HCFS_MASK) != HCFS_OPERATIONAL) return;
    ++st_.frames;
    const uint32_t old = R(HcFmNumber);
    R(HcFmNumber) = (old + 1) & 0xFFFF;
    if ((old ^ R(HcFmNumber)) & 0x8000) raise(FNO);
    const uint32_t hcca = R(HcHCCA);
    if (hcca) wr32(hcca + 0x80, R(HcFmNumber));  // HccaFrameNumber (16 bits) and HccaPad1 = 0
    unsigned budget = kTdBudgetPerFrame;
    if (hcca && (R(HcControl) & PLE)) run_list(rd32(hcca + 4 * (R(HcFmNumber) & 31)) & ~0xFu, true, budget);
    if ((R(HcControl) & CLE) && (R(HcCommandStatus) & CLF))
        if (!run_list(R(HcControlHeadED), false, budget)) R(HcCommandStatus) &= ~CLF;
    if ((R(HcControl) & BLE) && (R(HcCommandStatus) & BLF))
        if (!run_list(R(HcBulkHeadED), false, budget)) R(HcCommandStatus) &= ~BLF;
    raise(SF);
    // WritebackDoneHead (section 6.4.4): once the driver has cleared WDH, hand the done queue over; bit 0 says that
    // other unmasked interrupts are pending too.
    if (done_head_ && hcca && !(R(HcInterruptStatus) & WDH)) {
        const bool others = R(HcInterruptStatus) & R(HcInterruptEnable) & ~(WDH | MIE);
        wr32(hcca + 0x84, done_head_ | (others ? 1u : 0u));
        done_head_ = 0;
        R(HcDoneHead) = 0;
        ++st_.writebacks;
        raise(WDH);
    }
}

unsigned OhciController::tick(unsigned frames) {
    const uint64_t before = st_.tds;
    if (!ram_) return 0;
    for (unsigned i = 0; i < frames; ++i) frame();
    return static_cast<unsigned>(st_.tds - before);
}

}  // namespace ngb::dev
