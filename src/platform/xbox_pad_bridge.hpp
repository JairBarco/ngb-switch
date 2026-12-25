// SPDX-License-Identifier: GPL-3.0-or-later
// Game input bridge (OVERLAY_MENU.md section 9, follow-up F5): the Switch pad, after the overlay, as an original-Xbox
// gamepad the guest's USB/XID device model can read. Pure logic, no libnx includes (host tests cover it).
//
//   presenter thread (game NRO main loop)              guest side (the USB/XID model, MMIO handler or scheduler)
//   pad -> Session::update -> XboxPadBridge::publish   IXboxPadSource::read(port) -> xid_input_report() -> guest
//   take_rumble() -> libnx vibration          <-----   IXboxPadSource::rumble(port, left, right) (XID output report)
//
// The device model is owned by the M4 agent (src/devices, not modelled yet: the USB controllers are register stubs).
// It finds the bridge through pad_source() (null = no pad attached) and must not assume anything else about it.
// read() and rumble() are lock-free and allocation-free, so they are safe from the MMIO fault handler. read() never
// waits for the producer: publish() writes the slot readers are not using and then flips an index (two seqlocked
// slots), so a producer preempted mid-write (same core, Horizon does not time-slice it back in while the reader spins)
// leaves the other slot complete. publish() and take_rumble() are for one producer thread.
//
// XID report layout (20-byte input report: id 0, length 20, wButtons LE, 8 analogue buttons, 4 signed 16-bit stick
// axes LE; 6-byte output report: id 0, length 6, left and right motor LE): xboxdevwiki "Xbox Input Devices"
// (https://xboxdevwiki.net/Xbox_Input_Devices) and the nxdk XID driver (https://github.com/XboxDev/nxdk, lib/xid/).
// Unverified against the XDK the game was built with.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "input_map.hpp"

namespace ngb::platform {

struct XboxPadSnapshot {
    XboxPad pad;               // neutral when not connected
    bool connected = false;
    std::uint64_t seq = 0;     // increments on every publish that changed the pad or the connection
};

// What the USB/XID device model consumes. Ports 0..3 (the four controller ports).
class IXboxPadSource {
public:
    static constexpr int kPorts = 4;
    virtual ~IXboxPadSource() = default;
    virtual XboxPadSnapshot read(int port) const = 0;
    // From an XID output report (SET_REPORT): motor speeds 0..65535, left = low frequency, right = high frequency.
    virtual void rumble(int port, std::uint16_t left, std::uint16_t right) = 0;
};

// Process-wide source for the device model: set by the game NRO before the boot starts, null otherwise.
void set_pad_source(IXboxPadSource* s);
IXboxPadSource* pad_source();

constexpr std::size_t kXidInputReportSize = 20;
constexpr std::size_t kXidRumbleReportSize = 6;
// Packs the pad as an XID input report. Returns kXidInputReportSize.
std::size_t xid_input_report(const XboxPad& p, std::uint8_t out[kXidInputReportSize]);
// Parses an XID output (rumble) report; false when it is not one.
bool xid_parse_rumble(const std::uint8_t* rep, std::size_t n, std::uint16_t& left, std::uint16_t& right);

// Merges `add` into `dst`: buttons OR-ed, analog bytes and stick axes the larger magnitude (XboxPadBridge::set_pad_inject).
void merge_pad(XboxPad& dst, const XboxPad& add);

class XboxPadBridge final : public IXboxPadSource {
public:
    XboxPadBridge();

    // Producer (presenter thread), once per frame. `in.buttons` are the buttons the game may see (the overlay's
    // OverlayOutput::game_buttons); `block` (the menu is open) feeds neutral input, sticks included.
    void publish(int port, const SwitchPadState& in, bool connected, bool block, const InputConfig& cfg);
    // Producer: a pending rumble change since the last call, scaled by the settings' strength (0..100).
    bool take_rumble(int port, int strength_percent, RumbleValue& out);
    std::uint64_t publishes() const { return publishes_.load(std::memory_order_relaxed); }
    // Optional: while `fn(user)` says true, Start is held on port 0 as well as whatever the pad does (skip_intro, see
    // skip_intro.hpp). Not applied while the menu is open (`block`) or without a connected pad. Set once before the boot.
    using StartInjectFn = bool (*)(void* user);
    void set_start_inject(StartInjectFn fn, void* user) { inject_ = fn; inject_user_ = user; }
    // Optional, generalising the above (the self-test chain's scripted route, selftest_session.hpp): `fn(user, port)` returns a
    // whole pad state that is merged into the real one: buttons OR-ed, each analog byte and stick axis taking the larger
    // magnitude. Same rules as the Start inject: not while the menu is open, not without a connected pad. A neutral return
    // changes nothing, so with no function set (the default) input is exactly what it was. Set once before the boot.
    using PadInjectFn = XboxPad (*)(void* user, int port);
    void set_pad_inject(PadInjectFn fn, void* user) { pad_inject_ = fn; pad_inject_user_ = user; }

    // Consumer side (any thread, lock-free).
    XboxPadSnapshot read(int port) const override;
    void rumble(int port, std::uint16_t left, std::uint16_t right) override;

private:
    static constexpr int kWords = 5;  // buttons + 8 analogue bytes + 4 axes = 18 bytes, packed in 5 words
    struct Slot {
        std::atomic<std::uint32_t> seq{0};            // odd while the producer writes this slot
        std::atomic<std::uint32_t> words[kWords] = {};
        std::atomic<std::uint32_t> connected{0};
        std::atomic<std::uint64_t> changes{0};
    };
    struct Port {
        Slot slot[2];
        std::atomic<std::uint32_t> cur{0};            // the complete slot readers use; the producer writes the other
        std::atomic<std::uint32_t> rumble{0};         // left << 16 | right
        std::atomic<bool> rumble_dirty{false};
    };
    Port ports_[kPorts];
    std::atomic<std::uint64_t> publishes_{0};
    StartInjectFn inject_ = nullptr;
    void* inject_user_ = nullptr;
    PadInjectFn pad_inject_ = nullptr;
    void* pad_inject_user_ = nullptr;
};

}  // namespace ngb::platform
