// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic guest programs (C++ lambdas, not x86) shared by the tests, the bench, the trace CLI and the Switch NRO.
// They model shapes we expect from the game's threads (a game loop paced by vblank, a render thread, an audio thread,
// lock hand-offs, priority inversion) without any game data.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "scheduler.hpp"

namespace ngb::sched {

struct ScenarioResult {
    RunResult run = RunResult::Error;
    std::string csv;         // trace (if cfg.trace)
    uint64_t hash = 0;       // trace_hash of the records
    int64_t end_ns = 0;      // guest clock at the end
    std::vector<int64_t> values;  // scenario-specific numbers (documented per scenario)
    Stats stats;
    bool ok = false;         // the scenario's own invariants held
    std::string note;
};

// Classic inversion: L (4) holds a mutant, H (12) waits for it, M (8) spins for `spin_ms`.
// values = {h_acquired_ns, l_took_ns}. With the starvation rule on, H gets the mutant about starve_ns + a quantum
// after L lost the CPU; with it off, only after M finishes. use_cs = true does the same with a critical section.
ScenarioResult scenario_inversion(Config cfg, bool use_cs, int64_t spin_ms = 300);

// Seeded mix of every primitive (events, semaphores, mutants, timers, waits any/all with timeouts, sleeps, yields,
// priority changes, checkpoints, consume). values = {per-thread checksum...}. Deterministic for a given seed.
ScenarioResult scenario_mixed(Config cfg, uint32_t seed, int threads = 8, int iterations = 200);

// Frame loop: 60 Hz vblank timer + DPC, a game thread (8), a render thread (10), an audio thread (15).
// values = {frames, last_frame_end_ns, max_frame_ns}.
ScenarioResult scenario_frame_loop(Config cfg, int frames = 120, int64_t game_ns = 10'000'000,
                                   int64_t render_ns = 4'000'000);

// Bounded-buffer producer/consumer over semaphores with a mutant-protected queue. values = {produced, consumed, sum}.
ScenarioResult scenario_prodcons(Config cfg, int producers = 4, int consumers = 4, int items = 2000);

std::vector<std::string> scenario_names();
// Trace hash of run_scenario(name, Config{} with trace on, seed 7), recorded on macOS arm64 (clang). A different
// compiler, CPU or fiber backend must reproduce it exactly: the simulated clock makes the schedule platform-independent.
// Returns 0 for an unknown name. Changing scheduler behaviour on purpose means updating these values in the same PR.
uint64_t scenario_golden_hash(const std::string& name);
// Runs a scenario by name with default parameters (seed used by "mixed"). Unknown name: run = Error.
ScenarioResult run_scenario(const std::string& name, Config cfg, uint32_t seed = 1);

}  // namespace ngb::sched
