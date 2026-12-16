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
    ps = (ps & ~(CCS | PES | PSS | PRS | LSDA)) | CSC | (dev ? uint32_t{CCS} : 0u) | (dev && !dev->full_speed() ? uint32_t{LSDA} : 0u);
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
            // A software reset leaves the controller in UsbSuspend, keeps HcControl.InterruptRouting and does not
            // reset the root hub (section 7.1.2): its descriptor, status and port registers survive.
            uint32_t keep[(HcRhPortStatus + 4 * kPorts - HcRhDescriptorA) / 4];
            std::memcpy(keep, &r_[HcRhDescriptorA / 4], sizeof keep);
            const uint32_t ir = R(HcControl) & IR;
            reset();
            std::memcpy(&r_[HcRhDescriptorA / 4], keep, sizeof keep);
            R(HcControl) = HCFS_SUSPEND | ir;
            update_irq();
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
    c->log_.record(off, size, false, value);
    return true;
}

bool OhciController::mmio_write(void* user, uint32_t off, unsigned size, uint64_t value) {
    auto* c = static_cast<OhciController*>(user);
    ++c->st_.writes;
    c->log_.record(off, size, true, value);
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
        if (!d || !(r_[(HcRhPortStatus + 4 * p) / 4] & PES)) continue;
        if (UsbDevice* f = d->find(addr)) return f;
    }
    return nullptr;
}

// ---- hub ----

namespace {
enum : uint16_t { P_CONNECTION = 1, P_ENABLE = 2, P_SUSPEND = 4, P_OVERCURRENT = 8, P_RESET = 0x10, P_POWER = 0x100 };
enum : uint16_t { F_PORT_ENABLE = 1, F_PORT_SUSPEND = 2, F_PORT_RESET = 4, F_PORT_POWER = 8, F_C_CONNECTION = 16,
                  F_C_ENABLE = 17, F_C_SUSPEND = 18, F_C_OVERCURRENT = 19, F_C_RESET = 20 };
// Device and configuration descriptors of a full-speed hub. Vendor/product: Microsoft 0x045E / 0x0288, the
// controller's internal hub as commonly listed (unverified, one source); a title does not check them.
const uint8_t kHubDevice[18] = {18, 0x01, 0x10, 0x01, 0x09, 0x00, 0x00, 0x08, 0x5E, 0x04, 0x88, 0x02,
                                0x00, 0x01, 0x00, 0x00, 0x00, 0x01};
const uint8_t kHubConfig[25] = {9, 0x02, 25, 0, 1, 1, 0, 0xE0, 0,          // self-powered
                                9, 0x04, 0, 0, 1, 0x09, 0, 0, 0,            // interface: hub class, 1 endpoint
                                7, 0x05, 0x81, 0x03, 0x01, 0x00, 0xFF};      // status change: EP1 IN, 1 byte
}  // namespace

void UsbHub::attach(unsigned p, UsbDevice* dev) {
    if (p >= nports_) return;
    child_[p] = dev;
    if (status_[p] & P_POWER) {
        status_[p] = static_cast<uint16_t>((status_[p] & ~(P_CONNECTION | P_ENABLE)) | (dev ? uint16_t{P_CONNECTION} : uint16_t{0}));
        change_[p] |= P_CONNECTION;
    }
}

void UsbHub::bus_reset() {
    address_ = pending_address_ = config_ = 0;
    has_req_ = stalled_ = false;
    resp_len_ = resp_pos_ = 0;
    for (unsigned p = 0; p < nports_; ++p) status_[p] = change_[p] = 0;  // ports unpowered until the driver asks
}

UsbDevice* UsbHub::find(uint8_t addr) {
    if (address_ == addr) return this;
    for (unsigned p = 0; p < nports_; ++p)
        if (child_[p] && (status_[p] & P_ENABLE))
            if (UsbDevice* f = child_[p]->find(addr)) return f;
    return nullptr;
}

int UsbHub::setup(const uint8_t pkt[8]) {
    std::memcpy(req_, pkt, 8);
    has_req_ = true;
    stalled_ = false;
    resp_len_ = resp_pos_ = 0;
    if (req_[0] & 0x80) {
        const int n = prepare_in();
        if (n == kStall) stalled_ = true;
        else resp_len_ = n;
    } else if ((req_[6] | req_[7] << 8) == 0) {
        no_data_request();
    }
    return 0;
}

int UsbHub::prepare_in() {
    const uint8_t type = req_[0], request = req_[1];
    const uint16_t value = static_cast<uint16_t>(req_[2] | req_[3] << 8), index = static_cast<uint16_t>(req_[4] | req_[5] << 8);
    const uint16_t length = static_cast<uint16_t>(req_[6] | req_[7] << 8);
    uint8_t tmp[16] = {};
    const uint8_t* src = tmp;
    int n = 0;
    if (type == 0x80 && request == 6 && (value >> 8) == 1) { src = kHubDevice; n = sizeof kHubDevice; }
    else if (type == 0x80 && request == 6 && (value >> 8) == 2) { src = kHubConfig; n = sizeof kHubConfig; }
    else if (type == 0x80 && request == 0) { n = 2; tmp[0] = 1; }                      // self powered
    else if (type == 0x80 && request == 8) { n = 1; tmp[0] = config_; }
    else if (type == 0xA0 && request == 6 && ((value >> 8) == 0x29 || (value >> 8) == 0)) {  // hub descriptor
        tmp[0] = 9; tmp[1] = 0x29; tmp[2] = static_cast<uint8_t>(nports_);
        tmp[3] = 0x00; tmp[4] = 0x00;  // wHubCharacteristics: ganged power, global over-current
        tmp[5] = 50;                   // bPwrOn2PwrGood: 100 ms
        tmp[6] = 0; tmp[7] = 0x00;     // no hub controller current; all ports removable
        tmp[8] = 0xFF;                 // PortPwrCtrlMask (USB 1.x compatibility byte)
        n = 9;
    } else if (type == 0xA0 && request == 0) { n = 4; }                                 // hub status: all clear
    else if (type == 0xA3 && request == 0 && index >= 1 && index <= nports_) {        // port status
        const unsigned p = index - 1u;
        tmp[0] = static_cast<uint8_t>(status_[p]); tmp[1] = static_cast<uint8_t>(status_[p] >> 8);
        tmp[2] = static_cast<uint8_t>(change_[p]); tmp[3] = static_cast<uint8_t>(change_[p] >> 8);
        n = 4;
    } else {
        return kStall;
    }
    if (n > length) n = length;
    std::memcpy(resp_, src, static_cast<size_t>(n));
    return n;
}

void UsbHub::no_data_request() {
    const uint8_t type = req_[0], request = req_[1];
    const uint16_t value = static_cast<uint16_t>(req_[2] | req_[3] << 8), index = static_cast<uint16_t>(req_[4] | req_[5] << 8);
    if (type == 0x00 && request == 5) { pending_address_ = value & 0x7F; return; }
    if (type == 0x00 && request == 9) { config_ = value & 0xFF; return; }
    if (type == 0x00 || type == 0x20) return;  // device/hub features: nothing to do
    if (type != 0x23 || index < 1 || index > nports_ || (request != 1 && request != 3)) { stalled_ = true; return; }
    const unsigned p = index - 1u;
    uint16_t& st = status_[p];
    uint16_t& ch = change_[p];
    if (request == 3) {  // SET_FEATURE
        switch (value) {
        case F_PORT_POWER:
            if (!(st & P_POWER)) {
                st |= P_POWER;
                if (child_[p]) st |= P_CONNECTION, ch |= P_CONNECTION;
            }
            break;
        case F_PORT_RESET:
            if (st & P_CONNECTION) {
                child_[p]->bus_reset();
                st = static_cast<uint16_t>((st & ~(P_RESET | P_SUSPEND)) | P_ENABLE);
                ch |= P_RESET;
            }
            break;
        case F_PORT_SUSPEND: if (st & P_ENABLE) st |= P_SUSPEND; break;
        case F_PORT_ENABLE: if (st & P_CONNECTION) st |= P_ENABLE; break;
        default: break;
        }
    } else {  // CLEAR_FEATURE
        switch (value) {
        case F_PORT_ENABLE: st &= ~P_ENABLE; break;
        case F_PORT_SUSPEND: st &= ~P_SUSPEND; break;
        case F_PORT_POWER: st = 0; break;
        case F_C_CONNECTION: ch &= ~P_CONNECTION; break;
        case F_C_ENABLE: ch &= ~P_ENABLE; break;
        case F_C_SUSPEND: ch &= ~P_SUSPEND; break;
        case F_C_OVERCURRENT: ch &= ~P_OVERCURRENT; break;
        case F_C_RESET: ch &= ~P_RESET; break;
        default: break;
        }
    }
}

int UsbHub::control_in(uint8_t* buf, int max) {
    if (!has_req_) return kStall;
    if (!(req_[0] & 0x80)) {
        if (stalled_) return kStall;
        if (pending_address_) address_ = pending_address_, pending_address_ = 0;
        has_req_ = false;
        return 0;
    }
    if (stalled_) return kStall;
    int n = resp_len_ - resp_pos_;
    if (n > max) n = max;
    std::memcpy(buf, resp_ + resp_pos_, static_cast<size_t>(n));
    resp_pos_ += n;
    return n;
}

int UsbHub::control_out(const uint8_t*, int len) {
    if (!has_req_) return kStall;
    if (req_[0] & 0x80) {
        has_req_ = false;
        return stalled_ ? kStall : 0;
    }
    return len;
}

int UsbHub::data_in(uint8_t ep, uint8_t* buf, int max) {
    if (ep != 1 || !config_ || max < 1) return kStall;
    uint8_t bits = 0;
    for (unsigned p = 0; p < nports_; ++p)
        if (change_[p]) bits = static_cast<uint8_t>(bits | (1u << (p + 1)));
    if (!bits) return kNak;
    buf[0] = bits;
    return 1;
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
        // Data toggle (section 4.3.1.3.4): the first packet uses T[0] when T[1] is set, else the ED's toggleCarry;
        // each packet sent flips it. Devices here never check toggles, but the driver reads both back.
        const uint32_t mps = (d0 >> 16) & 0x7FF;
        const uint32_t packets = cc == CC_NOERROR ? (mps && n > mps ? (n + mps - 1) / mps : 1u) : 0u;
        const uint32_t toggle = (((t0 >> 25) & 1u) ? (t0 >> 24) : (headp >> 1)) & 1u;
        const uint32_t next_toggle = (toggle ^ packets) & 1u;
        // Retire: condition code, error count 0, T = (from TD, next toggle).
        wr32(td, (t0 & ~((0xFu << 28) | (3u << 26) | (3u << 24))) | (cc << 28) | (2u | next_toggle) << 24);
        wr32(td + 4, cc == CC_NOERROR || n < len ? new_cbp : cbp);
        wr32(td + 8, done_head_);
        done_head_ = td;
        R(HcDoneHead) = done_head_;
        headp = (next & ~0xFu) | (next_toggle << 1) | (cc != CC_NOERROR ? 1u : 0u);
        wr32(ed + 8, headp);
        ++st_.tds;
        --budget;
        retired = true;
    }
    return retired;
}

unsigned OhciController::run_list(uint32_t head, bool, unsigned& budget) {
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
