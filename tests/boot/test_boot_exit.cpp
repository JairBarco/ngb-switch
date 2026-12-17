// SPDX-License-Identifier: GPL-3.0-or-later
// '+' quits at any time (rc3): the exit state machine with a mock pad and a mock clock, and the bounded waits that keep the
// shutdown from hanging. Synthetic only.
#define NGB_TEST_NAME "boot_exit"
#include "../platform/check.hpp"

#include <cstdint>
#include <string>
#include <vector>

#include "boot_exit.hpp"

using namespace ngb::boot;

namespace {
// A mock pad: levels per loop pass; the edge is computed the way main.cpp does it.
struct MockPad {
    std::uint64_t prev = 0;
    bool edge(std::uint64_t buttons, std::uint64_t mask) {
        const bool e = (buttons & mask) && !(prev & mask);
        prev = buttons;
        return e;
    }
};
constexpr std::uint64_t kPlus = 1ull << 10, kA = 1;
}  // namespace

TEST(plus_requests_exit_once_in_any_boot_stage) {
    for (const char* stage : {"Start", "Files", "Kernel", "Graphics", "Audio", "GuestStart", "Done", "Failed"}) {
        ExitMachine m;
        MockPad pad;
        CHECK(!m.update(pad.edge(kA, kPlus), false, 100));
        CHECK(!m.requested());
        CHECK(m.update(pad.edge(kPlus, kPlus), false, 200));
        CHECK(m.requested() && m.phase() == ExitPhase::Requested);
        CHECK(!m.update(true, false, 300));   // only once
        CHECK(ExitMachine::log_detail(stage) == std::string("user + during ") + stage);
    }
}

TEST(a_held_plus_is_one_press_and_the_open_menu_ignores_it) {
    ExitMachine m;
    MockPad pad;
    // Menu open: + is not a quit.
    CHECK(!m.update(pad.edge(kPlus, kPlus), true, 10));
    CHECK(!m.update(pad.edge(kPlus, kPlus), true, 20));   // still held, no new edge
    CHECK(!m.requested());
    CHECK(!m.update(pad.edge(0, kPlus), false, 30));
    CHECK(m.update(pad.edge(kPlus, kPlus), false, 40));   // a new press with the menu closed
}

TEST(the_hard_deadline_arms_only_after_a_request) {
    ExitMachine m;
    CHECK(!m.deadline_passed(1'000'000));
    CHECK(m.update(true, false, 1000));
    CHECK(!m.deadline_passed(1000 + kHardDeadlineMs - 1));
    CHECK(m.deadline_passed(1000 + kHardDeadlineMs));
    m.finished();
    CHECK(m.phase() == ExitPhase::Done && !m.deadline_passed(1000 + 10 * kHardDeadlineMs));
}

TEST(bounded_wait_returns_when_done_and_gives_up_on_a_hang) {
    std::uint64_t clock = 0;
    int sleeps = 0;
    auto now = [&] { return clock; };
    auto sleep = [&](std::uint64_t ms) { clock += ms; ++sleeps; };
    // Finishes after 50 ms of mock time.
    CHECK(bounded_wait([&] { return clock >= 50; }, kJoinBudgetMs, now, sleep));
    CHECK(clock >= 50 && clock < 100);
    // Never finishes: gives up at the budget, no more.
    clock = 0;
    sleeps = 0;
    CHECK(!bounded_wait([] { return false; }, kJoinBudgetMs, now, sleep));
    CHECK(clock >= kJoinBudgetMs && clock < kJoinBudgetMs + 20);
    CHECK(sleeps > 0);
    // Already done: no sleeping at all.
    clock = 0;
    sleeps = 0;
    CHECK(bounded_wait([] { return true; }, kJoinBudgetMs, now, sleep));
    CHECK(sleeps == 0);
}

TEST(a_shutdown_of_hanging_steps_stays_inside_the_deadline) {
    // The shape of main.cpp's shutdown: each step bounded, steps skipped past the hard deadline.
    std::uint64_t clock = 0;
    auto now = [&] { return clock; };
    auto sleep = [&](std::uint64_t ms) { clock += ms; };
    const std::uint64_t t0 = clock;
    int skipped = 0, timed_out = 0, ok = 0;
    for (int i = 0; i < 8; ++i) {   // eight steps that all hang
        if (now() - t0 >= kHardDeadlineMs) { ++skipped; continue; }
        if (bounded_wait([] { return false; }, kJoinBudgetMs, now, sleep)) ++ok; else ++timed_out;
    }
    CHECK(ok == 0 && timed_out + skipped == 8 && skipped > 0);
    CHECK(clock <= kHardDeadlineMs + kJoinBudgetMs + 20);
}
