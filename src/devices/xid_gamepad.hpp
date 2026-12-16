// SPDX-License-Identifier: GPL-3.0-or-later
// Original Xbox gamepad (XID) as a USB device on the OHCI model (usb_ohci.hpp), fed from the platform input layer.
//
// Facts (public): USB 1.1 full-speed device, vendor 0x045E; Controller S product 0x0289 (Duke 0x0202). One interface
// of class 0x58, subclass 0x42, with an interrupt IN endpoint 0x81 and an interrupt OUT endpoint 0x02 (rumble), 32
// bytes, 4 ms. XID vendor requests on the interface: GET_DESCRIPTOR(0x42) returns the 16-byte XID descriptor
// (bcdXid 1.00, type 1 gamepad, subtype, report sizes 20/6), GET_CAPABILITIES (request 1, wValue 0x0100 input /
// 0x0200 output) returns the report layout as a mask. The input report is 20 bytes: id 0, length 20, digital
// buttons (byte 2: up, down, left, right, start, back, left thumb, right thumb), byte 3 reserved, eight analog
// buttons (A B X Y black white LT RT), then four little-endian int16 stick axes (LX LY RX RY, Y up positive).
// Sources: xboxdevwiki "Xbox Input Devices"; nxdk lib/xid; xemu hw/xbox/xid-gamepad.c (read only); ngbrecomp's
// xboxrecomp src/usb/usb_gamepad.c (MIT, commit 7f884229, read for the descriptor values). One source per value
// beyond the report layout: unverified against hardware.
//
// Input: platform::IXboxPadSource (src/platform/xbox_pad_bridge.hpp, the F5 bridge): the game NRO's libnx bridge and
// the host harness's scripted input both implement it. A gamepad uses the source it was given, else
// platform::pad_source(); with none, or a port reported disconnected, it reports a neutral pad.
#pragma once
#include <cstdint>

#include "xbox_pad_bridge.hpp"
#include "usb_ohci.hpp"

namespace ngb::dev {

class XidGamepad final : public UsbDevice {
public:
    static constexpr uint16_t kVendor = 0x045E, kProductS = 0x0289;
    static constexpr int kReportSize = 20;

    explicit XidGamepad(unsigned port, platform::IXboxPadSource* src = nullptr) : port_(port), src_(src) {}
    void set_source(platform::IXboxPadSource* s) { src_ = s; }

    void bus_reset() override;
    uint8_t address() const override { return address_; }
    int setup(const uint8_t pkt[8]) override;
    int control_in(uint8_t* buf, int max) override;
    int control_out(const uint8_t* buf, int len) override;
    int data_in(uint8_t ep, uint8_t* buf, int max) override;
    int data_out(uint8_t ep, const uint8_t* buf, int len) override;


    bool configured() const { return config_ != 0; }
    uint64_t reports() const { return reports_; }
    // Diagnostics: the most recent SETUP packets (newest last), up to 16, and how many arrived in total.
    unsigned setups(uint8_t out[16][8]) const;
    uint64_t setup_count() const { return setup_count_; }

private:
    platform::XboxPad current() const;
    void rumble(const uint8_t* rep, int n);
    int prepare_in();         // builds the IN data of the current request into resp_; kStall if unsupported
    void no_data_request();  // a host-to-device request without data: decided at SETUP

    unsigned port_;
    platform::IXboxPadSource* src_;
    uint8_t address_ = 0, pending_address_ = 0, config_ = 0;
    uint8_t req_[8] = {};
    bool has_req_ = false, stalled_ = false;
    uint8_t resp_[64] = {};
    int resp_len_ = 0, resp_pos_ = 0;
    uint8_t last_report_[kReportSize] = {};
    bool have_last_ = false;
    uint64_t reports_ = 0, setup_count_ = 0;
    uint8_t setup_ring_[16][8] = {};
};

}  // namespace ngb::dev
