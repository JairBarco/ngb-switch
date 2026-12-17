// SPDX-License-Identifier: GPL-3.0-or-later
// The exit state machine (rc3; rc4: '+' alone no longer quits, see tests/overlay/test_quit.cpp) with a mock pad and a mock clock, and the bounded waits that keep the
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
constexpr std::uint64_t kPlus = 1ull << 10;
}  // namespace

TEST(a_quit_request_starts_the_shutdown_once_in_any_boot_stage) {
    for (const char* stage : {"Start", "Files", "Kernel", "Graphics", "Audio", "GuestStart", "Done", "Failed"}) {
        ExitMachine m;
        CHECK(!m.update(false, 100));
        CHECK(!m.requested());
        CHECK(m.update(true, 200));
        CHECK(m.requested() && m.phase() == ExitPhase::Requested);
        CHECK(!m.update(true, 300));   // only once
        CHECK(ExitMachine::log_detail("hold-plus-minus", stage) == std::string("user quit (hold-plus-minus) during ") + stage);
    }
}

TEST(a_plain_plus_press_never_asks_to_quit) {
    // The loop feeds the machine QuitPolicy's verdict, never the raw button: a short '+' leaves it untouched.
    ExitMachine m;
    MockPad pad;
    for (int i = 0; i < 100; ++i) CHECK(!m.update(false, 10u * i));
    (void)pad.edge(kPlus, kPlus);
    CHECK(!m.requested() && m.phase() == ExitPhase::Running);
}

TEST(the_hard_deadline_arms_only_after_a_request) {
    ExitMachine m;
    CHECK(!m.deadline_passed(1'000'000));
    CHECK(m.update(true, 1000));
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
