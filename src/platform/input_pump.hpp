// SPDX-License-Identifier: GPL-3.0-or-later
// Late input sampling (frame pacing, ADR 0031): the pad is read right before each guest vblank, the point at which the
// guest's frame reads it, instead of once per presented frame. Pure logic around an injected poll function (the game NRO
// passes libnx's pad; the host tests a fake), so it runs on the host.
//
//   guest thread, vblank hook (glue::VblankHooks::before)    presenter thread (game NRO main loop)
//   on_guest_vblank(): try-lock, poll, filter, publish     latest(): newest raw sample for the overlay; polls (and
//                                                           publishes) itself when the guest has not sampled recently
//                                                           (guest parked by the menu, not started, or slower than 60)
//   set_filter(): the overlay's verdict (menu open, chord, swallowed buttons, input config) after Session::update
//
// The guest side never blocks: if the presenter holds the lock it skips (the presenter is publishing anyway). All pad
// access and every XboxPadBridge::publish happen under the lock, so the bridge keeps its single-producer rule.
#pragma once
#include <cstdint>
#include <functional>
#include <mutex>

#include "input_map.hpp"
#include "xbox_pad_bridge.hpp"

namespace ngb::platform {

class InputPump {
public:
    // Reads the pad into `out`; returns whether a controller is connected.
    using PollFn = std::function<bool(SwitchPadState& out)>;
    using NowFn = std::function<std::int64_t()>;   // monotonic ns

    struct Filter {
        bool block = false;                 // menu open: the game sees a neutral pad
        std::uint64_t chord = kOverlayChord;
        std::uint64_t swallow = 0;          // buttons held when the menu closed, hidden until released
        std::uint64_t kill_chord = 0;       // RC13 cheats: kCheatKillChord while the master switch is on, else 0; stripped while fully held
        InputConfig cfg;
    };
    struct Stats {
        std::uint64_t guest_polls = 0, presenter_polls = 0, guest_busy_skips = 0;
    };

    InputPump(XboxPadBridge& bridge, PollFn poll, NowFn now, int port = 0);

    // The game buttons a filter lets through for raw buttons (chord stripped while fully held, swallowed bits removed).
    static std::uint64_t game_buttons(const Filter& f, std::uint64_t raw);

    // Guest vblank hook. False when it skipped (lock busy). Never blocks.
    bool on_guest_vblank();
    // Presenter: the newest raw sample. Polls and publishes first when the newest one is older than max_age_ns.
    SwitchPadState latest(std::int64_t max_age_ns, bool* connected = nullptr);
    void set_filter(const Filter& f);
    // Rumble from the guest, under the same lock as the pad (the presenter thread drives the motors). With `drive` set,
    // the motors are driven under the lock too (the pad's vibration handles change on a style change inside poll).
    bool take_rumble(int strength_percent, RumbleValue& out, const std::function<void(const RumbleValue&)>& drive = nullptr);

    Stats stats() const;
    std::int64_t last_sample_ns() const;

private:
    void sample_locked(bool guest);
    XboxPadBridge& bridge_;
    PollFn poll_;
    NowFn now_;
    int port_;
    mutable std::mutex mu_;
    Filter filter_;
    SwitchPadState raw_;
    bool connected_ = false;
    std::int64_t last_ns_ = -1;
    Stats stats_;
};

}  // namespace ngb::platform
