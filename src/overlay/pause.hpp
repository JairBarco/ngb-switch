// SPDX-License-Identifier: GPL-3.0-or-later
// Pause hook between the overlay (presenter thread) and the guest runtime (scheduler thread). ADR 0002 section 3: while
// the menu is open the guest scheduler is held at its next service point and the last frame is re-presented.
//
// The overlay only talks to IGamePause. PauseGate is the real mechanism: the runtime calls service_point() where it is
// safe to stop every guest thread (the scheduler's polling point, once per dispatch); it returns at once while the
// game runs and blocks while paused. The game NRO calls it from glue::ServiceTick (src/glue/service_tick.hpp, follow-up
// F1), a scheduler timer DPC run in service context: the current guest thread is stopped at a kernel entry/exit or
// checkpoint and no other guest thread runs, so guest-level locks it holds cannot deadlock another guest thread. Host
// threads must not wait on anything the guest thread holds while parked. Hosts without that call site never park, and
// parked() stays false, so the overlay never claims the game is paused when it is not.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <vector>

namespace ngb::overlay {

class IGamePause {
public:
    virtual ~IGamePause() = default;
    // Called from the presenter thread on every open/close edge of the menu.
    virtual void set_paused(bool paused) = 0;
    virtual bool paused() const = 0;   // requested
    virtual bool parked() const = 0;   // the guest has actually stopped (acknowledged at a service point)
};

// Host stub: records the requests so tests can check the sequence.
class RecordingPause final : public IGamePause {
public:
    void set_paused(bool p) override { requests.push_back(p); want_ = p; }
    bool paused() const override { return want_; }
    bool parked() const override { return false; }
    std::vector<bool> requests;
private:
    bool want_ = false;
};

class PauseGate final : public IGamePause {
public:
    void set_paused(bool p) override;
    bool paused() const override;
    bool parked() const override;
    // Guest side (scheduler thread). Returns immediately when not paused; otherwise blocks until resumed. The simulated
    // clock must not advance while parked (no catch-up ticks on resume): the caller keeps the clock out of this call.
    void service_point();
    std::uint64_t parks() const;   // number of times a service point actually blocked
    // Test helper: waits until the guest is parked or timeout_ms passes. True when parked.
    bool wait_parked(int timeout_ms) const;
private:
    mutable std::mutex m_;
    mutable std::condition_variable cv_;
    bool want_ = false, parked_ = false;
    std::uint64_t parks_ = 0;
};

}  // namespace ngb::overlay
