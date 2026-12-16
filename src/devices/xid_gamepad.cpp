// SPDX-License-Identifier: GPL-3.0-or-later
#include "xid_gamepad.hpp"

#include <cstring>

namespace ngb::dev {

namespace {
const uint8_t kDeviceDesc[18] = {18, 0x01, 0x10, 0x01, 0x00, 0x00, 0x00, 0x08, 0x5E, 0x04, 0x89, 0x02,
                                 0x21, 0x01, 0x00, 0x00, 0x00, 0x01};
const uint8_t kConfigDesc[32] = {
    9, 0x02, 32, 0x00, 0x01, 0x01, 0x00, 0x80, 50,     // configuration 1, bus powered, 100 mA
    9, 0x04, 0x00, 0x00, 0x02, 0x58, 0x42, 0x00, 0x00, // interface 0: class 0x58 subclass 0x42, 2 endpoints
    7, 0x05, 0x81, 0x03, 0x20, 0x00, 0x04,             // EP 1 IN interrupt, 32 bytes, 4 ms
    7, 0x05, 0x02, 0x03, 0x20, 0x00, 0x04,             // EP 2 OUT interrupt, 32 bytes, 4 ms
};
const uint8_t kXidDesc[16] = {0x10, 0x42, 0x00, 0x01, 0x01, 0x02, 20, 6,
                              0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
const uint8_t kCapsIn[20] = {0x00, 20, 0xFF, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                             0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
const uint8_t kCapsOut[6] = {0x00, 6, 0xFF, 0xFF, 0xFF, 0xFF};
}  // namespace

void XidGamepad::bus_reset() {
    address_ = pending_address_ = config_ = 0;
    has_req_ = stalled_ = have_last_ = false;
    resp_len_ = resp_pos_ = 0;
}

platform::XboxPad XidGamepad::current() const {
    platform::IXboxPadSource* s = src_ ? src_ : platform::pad_source();
    if (!s) return platform::XboxPad();
    const platform::XboxPadSnapshot snap = s->read(static_cast<int>(port_));
    return snap.connected ? snap.pad : platform::XboxPad();
}

void XidGamepad::rumble(const uint8_t* rep, int n) {
    platform::IXboxPadSource* s = src_ ? src_ : platform::pad_source();
    uint16_t l = 0, r = 0;
    if (s && n > 0 && platform::xid_parse_rumble(rep, static_cast<size_t>(n), l, r)) s->rumble(static_cast<int>(port_), l, r);
}

unsigned XidGamepad::setups(uint8_t out[16][8]) const {
    const unsigned n = setup_count_ < 16 ? static_cast<unsigned>(setup_count_) : 16;
    for (unsigned i = 0; i < n; ++i) std::memcpy(out[i], setup_ring_[(setup_count_ - n + i) % 16], 8);
    return n;
}

int XidGamepad::setup(const uint8_t pkt[8]) {
    std::memcpy(setup_ring_[setup_count_++ % 16], pkt, 8);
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
    return 0;  // SETUP is always acknowledged; an unsupported request stalls in its data or status stage
}

// A host-to-device request with no data stage (decided at SETUP; it takes effect at its status stage).
void XidGamepad::no_data_request() {
    const uint8_t type = req_[0], request = req_[1];
    const uint16_t value = static_cast<uint16_t>(req_[2] | req_[3] << 8);
    if ((type & 0x60) == 0x00 && request == 5) pending_address_ = value & 0x7F;               // SET_ADDRESS
    else if ((type & 0x60) == 0x00 && request == 9) config_ = value & 0xFF, have_last_ = false;  // SET_CONFIGURATION
    else if ((type & 0x60) == 0x00 && (request == 1 || request == 3 || request == 11)) {}  // features, interface
    else if ((type & 0x60) == 0x20 && (request == 10 || request == 9)) {}                  // SET_IDLE, SET_REPORT
    else if ((type & 0x60) == 0x40) {}                                                    // XID vendor, no data
    else stalled_ = true;
}

int XidGamepad::prepare_in() {
    const uint8_t type = req_[0], request = req_[1];
    const uint16_t value = static_cast<uint16_t>(req_[2] | req_[3] << 8);
    const uint16_t length = static_cast<uint16_t>(req_[6] | req_[7] << 8);
    const uint8_t* src = nullptr;
    int n = 0;
    uint8_t tmp[kReportSize];
    if ((type & 0x60) == 0x00 && request == 6) {  // standard GET_DESCRIPTOR
        switch (value >> 8) {
        case 1: src = kDeviceDesc; n = sizeof kDeviceDesc; break;
        case 2: src = kConfigDesc; n = sizeof kConfigDesc; break;
        default: return kStall;  // no strings
        }
    } else if ((type & 0x60) == 0x00 && request == 0) {  // GET_STATUS
        static const uint8_t zero[2] = {0, 0};
        src = zero;
        n = 2;
    } else if ((type & 0x60) == 0x00 && request == 8) {  // GET_CONFIGURATION
        src = &config_;
        n = 1;
    } else if ((type & 0x60) == 0x40 && request == 6 && (value >> 8) == 0x42) {  // XID descriptor
        src = kXidDesc;
        n = sizeof kXidDesc;
    } else if ((type & 0x60) == 0x40 && request == 1) {  // XID GET_CAPABILITIES
        if ((value >> 8) == 1) { src = kCapsIn; n = sizeof kCapsIn; }
        else if ((value >> 8) == 2) { src = kCapsOut; n = sizeof kCapsOut; }
        else return kStall;
    } else if ((type & 0x60) == 0x20 && request == 1) {  // HID-style GET_REPORT: the current input report
        platform::xid_input_report(current(), tmp);
        src = tmp;
        n = kReportSize;
    } else {
        return kStall;
    }
    if (n > length) n = length;
    if (n > static_cast<int>(sizeof resp_)) n = sizeof resp_;
    std::memcpy(resp_, src, static_cast<size_t>(n));
    return n;
}

int XidGamepad::control_in(uint8_t* buf, int max) {
    if (!has_req_) return kStall;
    if (!(req_[0] & 0x80)) {
        // Status stage of a host-to-device request: apply it now (SET_ADDRESS takes effect after its status stage).
        if (stalled_) return kStall;
        if (pending_address_) {
            address_ = pending_address_;
            pending_address_ = 0;
        }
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

int XidGamepad::control_out(const uint8_t* buf, int len) {
    if (!has_req_) return kStall;
    if (req_[0] & 0x80) {  // status stage of a device-to-host request
        has_req_ = false;
        return stalled_ ? kStall : 0;
    }
    const uint8_t type = req_[0], request = req_[1];
    if (len > 0) {  // data stage of a host-to-device request
        if ((type & 0x60) == 0x20 && request == 9) rumble(buf, len);  // SET_REPORT: rumble
        return len;
    }
    return 0;  // zero-length OUT outside a status stage: nothing to do
}

int XidGamepad::data_in(uint8_t ep, uint8_t* buf, int max) {
    if (ep != 1 || !config_) return kStall;
    uint8_t rep[kReportSize];
    platform::xid_input_report(current(), rep);
    // Like the real pad, report only on a change (and once after configuration): otherwise NAK.
    if (have_last_ && std::memcmp(rep, last_report_, kReportSize) == 0) return kNak;
    std::memcpy(last_report_, rep, kReportSize);
    have_last_ = true;
    const int n = max < kReportSize ? max : kReportSize;
    std::memcpy(buf, rep, static_cast<size_t>(n));
    ++reports_;
    return n;
}

int XidGamepad::data_out(uint8_t ep, const uint8_t* buf, int len) {
    if (ep != 2 || !config_) return kStall;
    rumble(buf, len);
    return len;
}

}  // namespace ngb::dev
