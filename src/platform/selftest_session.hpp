// SPDX-License-Identifier: GPL-3.0-or-later
// One launch of the self-test chain (selftest.hpp): what a front end calls, in order, when NGB_SELFTEST=1 (an ngb-env.txt
// line on the console; off by default). Framework code: the front end supplies files, the clock, the frame read-back
// and the relaunch through interfaces, so this runs the same on the console and in host tests.
//
//   1. begin()      right after ngb-env.txt is applied, before the renderer is chosen: loads the chain state, picks
//                   this launch's mode and sets its env (NGB_GFX_BACKEND, ...). False: nothing to do (off, or done).
//   2. pad()        every input poll: the route's scripted pad state at guest time (merged with the real pad).
//   3. on_backend() once the renderer switch logged its GFX_BACKEND line (M0 checks the fallback with it).
//   4. on_flip()    each presented flip, on the thread that owns the renderer: checkpoints read the frame back.
//   5. should_end() polled by the front end (any thread): checkpoints done, watchdog, or the mode's time is up.
//   6. end()        writes the result and the state; true: relaunch the NRO for the next mode.
//
// Files under <dir> (default <root>/selftest): route.txt (input script, platform/input_script.hpp; local data, part of
// the package's configuration), state.txt (chain progress), selftest.log (SELFTEST lines; numbers only).
#pragma once
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "input_map.hpp"
#include "input_script.hpp"
#include "selftest.hpp"

namespace ngb::platform::selftest {

class SessionIo {
public:
    virtual ~SessionIo() = default;
    virtual bool read(const std::string& path, std::string* out) = 0;
    virtual bool write(const std::string& path, const std::string& text) = 0;    // whole file, replaced
    virtual bool append(const std::string& path, const std::string& line) = 0;   // one line, '\n' added
    virtual void set_env(const std::string& name, const std::string& value) = 0;
};

// The frame of the flip, RGBA8 row-major; false when it cannot be read.
using FrameReader = std::function<bool(std::vector<std::uint8_t>* rgba, int* w, int* h)>;

class Session {
public:
    Session(Config cfg, std::vector<ModeSpec> modes, const SelfTestHost& host, SessionIo& io, std::string dir);

    // Where the route is read from when <dir>/route.txt is absent (the package's romfs:/ngb/test/route.txt, so the NSP carries
    // its own test); an sdmc route still overrides it. Empty: no fallback.
    void set_route_fallback(std::string path) { route_fallback_ = std::move(path); }
    bool begin(std::int64_t now_ms);
    // True when the chain was enabled but every mode has run (begin() returned false for that reason): the front end clears
    // the NGB_SELFTEST* lines of ngb-env.txt then, so the next start is a normal one.
    bool chain_done() const { return done_; }
    bool active() const { return mode_ >= 0; }
    const std::string& mode_id() const { return id_; }

    XboxPad pad(unsigned port, std::int64_t guest_ms) const;
    bool has_route() const { return route_.size() > 0; }
    void on_backend(const std::string& gfx_backend_line);
    void on_flip(std::uint64_t flip, std::int64_t now_ms, const FrameReader& read);
    // "" while the mode runs; else why it ends: "checkpoints", "watchdog", "time".
    std::string should_end(std::int64_t now_ms) const;
    // Records `result` ("pass", "fail:<why>"), advances the chain; true when another mode remains (relaunch).
    bool end(const std::string& result);
    // The result this launch earned from what it saw (M0: the fallback line; others: every checkpoint read).
    std::string verdict(const std::string& why_ended) const;

private:
    void log(const std::string& line);
    Config cfg_;
    std::vector<ModeSpec> modes_;
    const SelfTestHost& host_;
    SessionIo& io_;
    std::string dir_;
    std::string route_fallback_;
    bool done_ = false;
    ChainState state_;
    int mode_ = -1;
    std::string id_;
    InputScript route_;
    Checkpoints checkpoints_{{}};
    Watchdog watchdog_{20000};
    std::int64_t start_ms_ = 0;
    mutable std::mutex mu_;   // on_flip (render thread) against should_end/verdict (front end)
    std::uint64_t read_ok_ = 0, read_fail_ = 0;
    std::string backend_line_;
    bool ended_ = false;
};

}  // namespace ngb::platform::selftest
