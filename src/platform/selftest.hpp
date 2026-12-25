// SPDX-License-Identifier: GPL-3.0-or-later
// Unattended self-test chain (RC13 plan C, deko3d Phase 0 P4): scaffold, OFF by default, not wired into any front end.
// A package started with NGB_SELFTEST=1 runs a list of modes one after another without a person: each mode is one
// launch (boot, scripted route, checkpoints at fixed flip counts, exit), the chain state lives in a small text file on
// the SD card, and the next launch picks the next mode. At each checkpoint the presented frame is reduced to per-tile
// luma statistics and an average hash and written as one SELFTEST line; nothing of the frame itself is kept, so the
// export carries numbers only.
//
// This header is framework code (Lex): no game, route or renderer is named here. A mode is data (an id, the renderer
// it asks for, env overrides); the route (input script), the checkpoint flips and the mode list come from the
// package's local configuration. The console glue (relaunch with libnx envSetNextLoad, the SD state file, reading the
// frame back) implements SelfTestHost and is a later step. Pure logic here, host-tested (tests/platform/test_selftest.cpp).
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace ngb::platform::selftest {

// One mode of the chain. `backend`: what the launch asks the renderer switch for ("vulkan", "deko3d", or empty: the
// package default). `env`: extra NAME=value settings for that launch (applied by the host before the renderer opens).
struct ModeSpec {
    std::string id;
    std::string backend;
    std::vector<std::pair<std::string, std::string>> env;
};

// The plan's default chain, M0..M5 (docs/research/DEKO3D.md, Phase 0 P4). M0 forces the deko3d open to fail and
// expects the Vulkan fallback; M1 is the Vulkan reference; M2..M5 are deko3d steps. A mode whose renderer is not built
// into the package is skipped (SelfTestHost::mode_available).
std::vector<ModeSpec> default_modes();

struct Config {
    bool enabled = false;                       // NGB_SELFTEST=1
    std::vector<std::string> modes;             // NGB_SELFTEST_MODES=M0,M1,... (default: M0,M1,M2,M3)
    std::vector<std::uint64_t> checkpoints;     // NGB_SELFTEST_FLIPS=600,1800,... (presented flips, ascending)
    std::int64_t watchdog_ms = 20000;           // NGB_SELFTEST_WATCHDOG_MS: no flip for this long ends the mode
    std::int64_t mode_ms = 90000;               // NGB_SELFTEST_MODE_MS: wall time a mode may take
    std::string error;                          // why a value was ignored (diag line), empty when all parsed
};
// `get(name)` returns the variable's value or null (getenv, or a test's table).
Config config_from(const std::function<const char*(const char*)>& get);

// The chain's progress, kept between launches. Text: "ngb-selftest 1", "next=<index>", then "<mode>=<result>" lines.
struct ChainState {
    std::size_t next = 0;
    std::vector<std::pair<std::string, std::string>> results;   // mode id -> pass / fail:<why> / skipped:<why>
    std::string serialize() const;
    static bool parse(const std::string& text, ChainState* out);
};

// What the console (or a test) provides around the chain.
class SelfTestHost {
public:
    virtual ~SelfTestHost() = default;
    virtual bool mode_available(const ModeSpec& m) const = 0;   // e.g. deko3d built into this package
};

// The mode to run now (index into `modes`), recording skipped modes in `state`; -1: the chain is done.
int next_mode(const Config& cfg, const std::vector<ModeSpec>& modes, const SelfTestHost& host, ChainState* state);

// Checkpoints at fixed flip counts (each fires once).
class Checkpoints {
public:
    explicit Checkpoints(std::vector<std::uint64_t> flips) : flips_(std::move(flips)) {}
    bool due(std::uint64_t flip);   // true once for each listed flip (also when flips are skipped past it)
    bool done() const { return at_ >= flips_.size(); }

private:
    std::vector<std::uint64_t> flips_;
    std::size_t at_ = 0;
};

// No flip for `limit_ms` (guest or wall clock, the caller's choice) ends the mode.
class Watchdog {
public:
    explicit Watchdog(std::int64_t limit_ms) : limit_(limit_ms) {}
    void flip(std::int64_t now_ms) { last_ = now_ms, armed_ = true; }
    bool expired(std::int64_t now_ms) const { return armed_ && now_ms - last_ > limit_; }

private:
    std::int64_t limit_, last_ = 0;
    bool armed_ = false;
};

// A frame reduced to numbers: per-tile luma mean and variance (tile x tile pixels), and a 64-bit average hash of an
// 8 x 8 luma thumbnail. RGBA8 in, row-major, no padding.
struct TileStats {
    int w = 0, h = 0, tile = 16, tiles_x = 0, tiles_y = 0;
    std::vector<std::uint8_t> mean;
    std::vector<std::uint16_t> var;
    std::uint64_t ahash = 0;
};
TileStats tile_stats(const std::uint8_t* rgba, int w, int h, int tile = 16);

// "SELFTEST mode=<id> flip=<n> size=<w>x<h> tiles=<tx>x<ty> ahash=<16 hex> means=<16 hex FNV-1a of the means>".
std::string selftest_line(const std::string& mode, std::uint64_t flip, const TileStats& s);

// "SELFTEST_TILES mode=<id> flip=<n> tile=<t> tiles=<tx>x<ty> means=<m0>,<m1>,...": the tile means in decimal, for the
// Mac compare (scripts/dk_selftest_compare.py). Decimal on purpose: the log export removes long hex runs.
std::string tiles_line(const std::string& mode, std::uint64_t flip, const TileStats& s);

// Mode-to-reference comparison (the Mac compare script reads the same numbers): the share of tiles whose mean differs
// by more than `mean_tol`, and the Hamming distance of the hashes.
struct TileCompare {
    double tiles_over = 1.0;   // 0..1
    int hash_distance = 64;
    bool size_mismatch = true;
};
TileCompare compare_tiles(const TileStats& a, const TileStats& b, int mean_tol);

}  // namespace ngb::platform::selftest
