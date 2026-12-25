// SPDX-License-Identifier: GPL-3.0-or-later
#include "xbox_pad_bridge.hpp"

#include <cstdlib>
#include <cstring>

namespace ngb::platform {

namespace {
static_assert(std::atomic<std::uint32_t>::is_always_lock_free && std::atomic<std::uint64_t>::is_always_lock_free &&
                  std::atomic<bool>::is_always_lock_free && std::atomic<IXboxPadSource*>::is_always_lock_free,
              "the consumer side must stay lock-free (MMIO fault handler)");
std::atomic<IXboxPadSource*> g_source{nullptr};

void pack(const XboxPad& p, std::uint32_t w[5]) {
    std::uint8_t b[20] = {};
    b[0] = static_cast<std::uint8_t>(p.buttons);
    b[1] = static_cast<std::uint8_t>(p.buttons >> 8);
    std::memcpy(b + 2, p.analog, XA_COUNT);
    const std::int16_t ax[4] = {p.lx, p.ly, p.rx, p.ry};
    for (int i = 0; i < 4; ++i) {
        const std::uint16_t u = static_cast<std::uint16_t>(ax[i]);
        b[10 + 2 * i] = static_cast<std::uint8_t>(u);
        b[11 + 2 * i] = static_cast<std::uint8_t>(u >> 8);
    }
    for (int i = 0; i < 5; ++i)
        w[i] = static_cast<std::uint32_t>(b[4 * i]) | static_cast<std::uint32_t>(b[4 * i + 1]) << 8 |
               static_cast<std::uint32_t>(b[4 * i + 2]) << 16 | static_cast<std::uint32_t>(b[4 * i + 3]) << 24;
}

XboxPad unpack(const std::uint32_t w[5]) {
    std::uint8_t b[20];
    for (int i = 0; i < 5; ++i)
        for (int k = 0; k < 4; ++k) b[4 * i + k] = static_cast<std::uint8_t>(w[i] >> (8 * k));
    XboxPad p;
    p.buttons = static_cast<std::uint16_t>(b[0] | b[1] << 8);
    std::memcpy(p.analog, b + 2, XA_COUNT);
    std::int16_t* ax[4] = {&p.lx, &p.ly, &p.rx, &p.ry};
    for (int i = 0; i < 4; ++i) *ax[i] = static_cast<std::int16_t>(static_cast<std::uint16_t>(b[10 + 2 * i] | b[11 + 2 * i] << 8));
    return p;
}

bool valid(int port) { return port >= 0 && port < IXboxPadSource::kPorts; }
}  // namespace

void set_pad_source(IXboxPadSource* s) { g_source.store(s, std::memory_order_release); }
IXboxPadSource* pad_source() { return g_source.load(std::memory_order_acquire); }

std::size_t xid_input_report(const XboxPad& p, std::uint8_t out[kXidInputReportSize]) {
    out[0] = 0x00;
    out[1] = static_cast<std::uint8_t>(kXidInputReportSize);
    out[2] = static_cast<std::uint8_t>(p.buttons);
    out[3] = static_cast<std::uint8_t>(p.buttons >> 8);
    std::memcpy(out + 4, p.analog, XA_COUNT);
    const std::int16_t ax[4] = {p.lx, p.ly, p.rx, p.ry};
    for (int i = 0; i < 4; ++i) {
        const std::uint16_t u = static_cast<std::uint16_t>(ax[i]);
        out[12 + 2 * i] = static_cast<std::uint8_t>(u);
        out[13 + 2 * i] = static_cast<std::uint8_t>(u >> 8);
    }
    return kXidInputReportSize;
}

bool xid_parse_rumble(const std::uint8_t* rep, std::size_t n, std::uint16_t& left, std::uint16_t& right) {
    if (!rep || n < kXidRumbleReportSize || rep[0] != 0x00 || rep[1] != kXidRumbleReportSize) return false;
    left = static_cast<std::uint16_t>(rep[2] | rep[3] << 8);
    right = static_cast<std::uint16_t>(rep[4] | rep[5] << 8);
    return true;
}

namespace {
int16_t larger(int16_t a, int16_t b) { return std::abs(static_cast<int>(b)) > std::abs(static_cast<int>(a)) ? b : a; }
}  // namespace

void merge_pad(XboxPad& dst, const XboxPad& add) {
    dst.buttons = static_cast<uint16_t>(dst.buttons | add.buttons);
    for (int i = 0; i < XA_COUNT; ++i)
        if (add.analog[i] > dst.analog[i]) dst.analog[i] = add.analog[i];
    dst.lx = larger(dst.lx, add.lx);
    dst.ly = larger(dst.ly, add.ly);
    dst.rx = larger(dst.rx, add.rx);
    dst.ry = larger(dst.ry, add.ry);
}

XboxPadBridge::XboxPadBridge() {
    const XboxPad neutral;
    std::uint32_t w[kWords];
    pack(neutral, w);
    for (Port& p : ports_)
        for (Slot& sl : p.slot)
            for (int i = 0; i < kWords; ++i) sl.words[i].store(w[i], std::memory_order_relaxed);
}

void XboxPadBridge::publish(int port, const SwitchPadState& in, bool connected, bool block, const InputConfig& cfg) {
    publishes_.fetch_add(1, std::memory_order_relaxed);
    if (!valid(port)) return;
    XboxPad pad;
    if (connected && !block) {
        pad = map_pad(in, cfg);
        if (port == 0 && inject_ && inject_(inject_user_)) pad.buttons |= XB_START;
        if (pad_inject_) merge_pad(pad, pad_inject_(pad_inject_user_, port));
    }
    std::uint32_t w[kWords];
    pack(pad, w);
    Port& p = ports_[port];
    const std::uint32_t c = p.cur.load(std::memory_order_relaxed);
    const Slot& live = p.slot[c];
    bool same = live.connected.load(std::memory_order_relaxed) == (connected ? 1u : 0u);
    for (int i = 0; i < kWords && same; ++i) same = live.words[i].load(std::memory_order_relaxed) == w[i];
    if (same) return;
    // Write the slot no reader is directed to, then point readers at it.
    Slot& s = p.slot[c ^ 1u];
    const std::uint32_t q = s.seq.load(std::memory_order_relaxed);
    s.seq.store(q + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    for (int i = 0; i < kWords; ++i) s.words[i].store(w[i], std::memory_order_relaxed);
    s.connected.store(connected ? 1u : 0u, std::memory_order_relaxed);
    s.changes.store(live.changes.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    s.seq.store(q + 2, std::memory_order_release);
    p.cur.store(c ^ 1u, std::memory_order_release);
}

XboxPadSnapshot XboxPadBridge::read(int port) const {
    XboxPadSnapshot out;
    if (!valid(port)) return out;
    const Port& p = ports_[port];
    std::uint32_t w[kWords];
    std::uint32_t conn = 0;
    std::uint64_t changes = 0;
    // Retries only when the producer has flipped twice during this read (it then rewrites the slot being read); a
    // producer stalled mid-write leaves `cur` on a complete slot, so this never waits for it.
    for (;;) {
        const Slot& s = p.slot[p.cur.load(std::memory_order_acquire)];
        const std::uint32_t s0 = s.seq.load(std::memory_order_acquire);
        if (s0 & 1u) continue;
        for (int i = 0; i < kWords; ++i) w[i] = s.words[i].load(std::memory_order_relaxed);
        conn = s.connected.load(std::memory_order_relaxed);
        changes = s.changes.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (s.seq.load(std::memory_order_relaxed) == s0) break;
    }
    out.connected = conn != 0;
    out.pad = out.connected ? unpack(w) : XboxPad();
    out.seq = changes;
    return out;
}

void XboxPadBridge::rumble(int port, std::uint16_t left, std::uint16_t right) {
    if (!valid(port)) return;
    ports_[port].rumble.store(static_cast<std::uint32_t>(left) << 16 | right, std::memory_order_relaxed);
    ports_[port].rumble_dirty.store(true, std::memory_order_release);
}

bool XboxPadBridge::take_rumble(int port, int strength_percent, RumbleValue& out) {
    if (!valid(port) || !ports_[port].rumble_dirty.exchange(false, std::memory_order_acquire)) return false;
    const std::uint32_t v = ports_[port].rumble.load(std::memory_order_relaxed);
    out = map_rumble(static_cast<std::uint16_t>(v >> 16), static_cast<std::uint16_t>(v), strength_percent);
    return true;
}

}  // namespace ngb::platform
