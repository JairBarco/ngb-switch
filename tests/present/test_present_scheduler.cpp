// SPDX-License-Identifier: GPL-3.0-or-later
// present::PresentScheduler on synthetic flip streams: a 60 Hz vsync grid, game frames that become ready at given times.
// What it proves: one decision per vsync, the newest frame only, repeats and drops counted apart from new frames, an even
// two-vsync cadence at 30 flips a second whatever the phase and with timing noise around the slot (no 1 / 3 or 2 / 4
// alternation), the 60 -> 30 -> 60 hand-over under a 60 target, a bounded grace, and that a stall reads as repeats.
#define NGB_TEST_NAME "present_scheduler"
#include "../platform/check.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "../../src/present/present_scheduler.hpp"

using namespace ngb::present;

namespace {
constexpr std::int64_t kP = 16'666'667;

// Game frames every period_ms from start_ms for seconds, each moved by a deterministic noise of +-jitter_ms.
void add_frames(std::vector<std::int64_t>* ready, double start_ms, double seconds, double period_ms, double jitter_ms) {
    int i = static_cast<int>(ready->size());
    for (double t = start_ms; t < start_ms + seconds * 1000.0; t += period_ms, ++i) {
        const double j = jitter_ms * (((i * 7919) % 13) / 6.0 - 1.0);
        ready->push_back(static_cast<std::int64_t>((t + j) * 1e6));
    }
}
std::uint64_t done_at(const std::vector<std::int64_t>& ready, std::int64_t t, std::size_t* cur) {
    while (*cur < ready.size() && ready[*cur] <= t) ++*cur;
    return *cur;
}
// Runs the vsync grid over the stream; returns the scheduler's stats.
PresentSchedulerStats run(PresentScheduler& s, const std::vector<std::int64_t>& ready, double seconds, int* waits = nullptr) {
    std::size_t cur = 0;
    const std::int64_t end = static_cast<std::int64_t>(seconds * 1e9);
    for (std::int64_t t = kP; t <= end; t += kP) {
        PresentDecision d = s.on_vsync(t, done_at(ready, t, &cur), cur ? ready[cur - 1] : 0);
        if (d.act == PresentDecision::Act::Wait) {
            if (waits) ++*waits;
            CHECK(d.grace_ns > 0 && d.grace_ns <= s.config().grace_ns);
            d = s.after_grace(t, done_at(ready, t + d.grace_ns, &cur), cur ? ready[cur - 1] : 0);
            CHECK(d.act == PresentDecision::Act::Present);
        }
    }
    return s.stats();
}
PresentSchedulerConfig lock30(bool rephase) {
    PresentSchedulerConfig c;
    c.profile_interval = 2;
    c.rephase = rephase;
    return c;
}
}  // namespace

TEST(sixty_shows_every_frame_once_on_every_vsync) {
    std::vector<std::int64_t> ready;
    add_frames(&ready, 5.0, 10, 1000.0 / 60, 2.0);
    PresentScheduler s;
    const PresentSchedulerStats st = run(s, ready, 10);
    CHECK(st.presents == st.vsyncs);
    CHECK(st.unique + st.repeats == st.presents);
    CHECK(st.held[1] >= st.unique - 2 && st.dropped == 0 && st.repeats <= 2);
    CHECK(s.interval() == 1 && st.cadence_changes == 0 && st.rephases == 0);
}

TEST(thirty_lock_is_even_at_any_phase_with_noise_around_the_slot) {
    // 30 flips a second, each landing within 3 ms of a display vsync, at every phase of the two-vsync grid.
    for (double phase = 0.0; phase < 33.4; phase += 2.777) {
        std::vector<std::int64_t> ready;
        add_frames(&ready, 100.0 + phase, 60, 1000.0 / 30, 3.0);
        PresentScheduler fixed(lock30(false)), moving(lock30(true));
        const PresentSchedulerStats a = run(fixed, ready, 60), b = run(moving, ready, 60);
        if (std::getenv("NGB_DBG")) std::printf("phase %.2f fixed u=%llu d=%llu h=%llu/%llu/%llu/%llu/%llu | moving u=%llu d=%llu h=%llu/%llu/%llu/%llu/%llu re=%llu\n", phase,
            (unsigned long long)a.unique,(unsigned long long)a.dropped,(unsigned long long)a.held[1],(unsigned long long)a.held[2],(unsigned long long)a.held[3],(unsigned long long)a.held[4],(unsigned long long)a.held[5],
            (unsigned long long)b.unique,(unsigned long long)b.dropped,(unsigned long long)b.held[1],(unsigned long long)b.held[2],(unsigned long long)b.held[3],(unsigned long long)b.held[4],(unsigned long long)b.held[5],(unsigned long long)b.rephases);
        // The scheduler: every frame shown, each for two vsyncs, after at most a few re-phases at the start.
        CHECK(b.dropped <= 1);
        CHECK(b.unique >= 1795);
        CHECK(b.held[2] >= b.unique - 6);
        CHECK(b.held[1] + b.held[4] + b.held[5] <= 3 && b.held[3] <= 3 && b.rephases <= 2);
        // It never does worse than the fixed grid, which at the bad phases drops frames and holds others four vsyncs.
        CHECK(b.held[2] + 4 >= a.held[2] && b.dropped <= a.dropped + 1);
        CHECK(b.presents + (b.vsyncs - b.presents) == b.vsyncs && b.presents <= b.vsyncs / 2 + b.rephases + 2);
    }
    // And at least one phase really is bad on the fixed grid (the test is not vacuous).
    std::vector<std::int64_t> ready;
    add_frames(&ready, 100.0 + 16.66, 60, 1000.0 / 30, 3.0);
    PresentScheduler fixed(lock30(false));
    const PresentSchedulerStats a = run(fixed, ready, 60);
    CHECK(a.dropped > 200 && a.held[4] > 200);   // the fixed grid: a frame in seven dropped, as many held four vsyncs
}

TEST(sixty_target_hands_over_to_an_even_thirty_and_back) {
    // 10 s at 60, 40 s at 30 with noise that straddles the vsync, 10 s at 60.
    std::vector<std::int64_t> ready;
    add_frames(&ready, 5.0, 10, 1000.0 / 60, 1.0);
    add_frames(&ready, 10000.5, 40, 1000.0 / 30, 3.0);
    add_frames(&ready, 50005.0, 10, 1000.0 / 60, 1.0);
    // Today: a present on every vsync, whatever arrives: the 30 stretch alternates one and three vsyncs.
    PresentSchedulerConfig any;
    any.follow = false;
    PresentScheduler today(any);
    const PresentSchedulerStats a = run(today, ready, 60);
    CHECK(a.held[1] + a.held[3] > 2 * 300);   // hundreds of 16.7 / 50 ms pairs
    PresentScheduler s;
    const PresentSchedulerStats b = run(s, ready, 60);
    CHECK(b.cadence_changes == 2 && s.interval() == 1);
    CHECK(b.held[3] <= 12);                   // the hand-over seconds only
    CHECK(b.held[2] >= 1100);                 // of about 1200 frames in the 30 stretch
    if (std::getenv("NGB_DBG")) std::printf("handover today h=%llu/%llu/%llu d=%llu | sched h=%llu/%llu/%llu/%llu d=%llu re=%llu\n",
        (unsigned long long)a.held[1],(unsigned long long)a.held[2],(unsigned long long)a.held[3],(unsigned long long)a.dropped,
        (unsigned long long)b.held[1],(unsigned long long)b.held[2],(unsigned long long)b.held[3],(unsigned long long)b.held[4],(unsigned long long)b.dropped,(unsigned long long)b.rephases);
    CHECK(b.held[3] * 20 < a.held[3]);
    CHECK(b.dropped <= 120);                  // only while the game is back at 60 before the follower lets go
}

TEST(a_stall_reads_as_repeats_not_as_frames) {
    std::vector<std::int64_t> ready;
    add_frames(&ready, 5.0, 5, 1000.0 / 60, 1.0);
    add_frames(&ready, 8005.0, 5, 1000.0 / 60, 1.0);   // nothing for three seconds
    PresentScheduler s;
    const PresentSchedulerStats st = run(s, ready, 13);
    CHECK(st.unique >= 595 && st.unique <= 600);
    CHECK(st.repeats >= 175 && st.repeat_run_max >= 175);
    CHECK(st.held[5] == 1);
    CHECK(st.cadence_changes == 0);   // a stall is not a cadence
}

TEST(the_grace_is_offered_only_while_the_cadence_holds_and_is_bounded) {
    // 30 lock, frames 3 ms after their slot, a 4 ms grace: each is shown at its slot.
    std::vector<std::int64_t> ready;
    for (int i = 0; i < 300; ++i) ready.push_back((100 + i * 2) * kP + 3'000'000);
    PresentSchedulerConfig c = lock30(false);
    c.grace_ns = 4'000'000;
    PresentScheduler s(c);
    int waits = 0;
    // The grid of the scheduler starts on the same parity as the frames (both even vsyncs).
    const PresentSchedulerStats st = run(s, ready, 12, &waits);
    CHECK(st.grace_hits + 4 >= st.grace_offers);
    CHECK(waits == static_cast<int>(st.grace_offers));
    CHECK(st.dropped == 0);
    // No grace configured: never a Wait.
    PresentScheduler n(lock30(true));
    int w2 = 0;
    run(n, ready, 12, &w2);
    CHECK(w2 == 0);
    // The game stops: one empty wait, then no more offers.
    std::vector<std::int64_t> stop;
    for (int i = 0; i < 20; ++i) stop.push_back((100 + i * 2) * kP - 2'000'000);
    PresentScheduler g(c);
    int w3 = 0;
    const PresentSchedulerStats sg = run(g, stop, 10, &w3);
    CHECK(sg.grace_offers <= 2 && w3 <= 2);
}

TEST(reset_returns_to_the_profile_cadence) {
    std::vector<std::int64_t> ready;
    add_frames(&ready, 5.0, 10, 1000.0 / 30, 1.0);
    PresentScheduler s;
    run(s, ready, 10);
    CHECK(s.interval() == 2);
    s.reset();
    CHECK(s.interval() == 1);
    PresentScheduler l(lock30(true));
    l.reset();
    CHECK(l.interval() == 2);
}
