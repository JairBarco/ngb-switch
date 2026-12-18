// SPDX-License-Identifier: GPL-3.0-or-later
// Memory budget (ADR 0030 item n): the per-subsystem ledger and the cap / fallback planner. Synthetic sizes only.
#include <string>
#include <thread>
#include <vector>

#include "../check.hpp"
#include "mem_budget.hpp"

using namespace ngb::mem;

TEST(ledger_tracks_current_and_peaks) {
    MemLedger l;
    l.set(Sub::GuestWindow, 10 * kMiB);
    l.add(Sub::Rings, 20 * kMiB);
    CHECK(l.current(Sub::GuestWindow) == 10 * kMiB);
    CHECK(l.total() == 30 * kMiB);
    CHECK(l.total_peak() == 30 * kMiB);
    l.add(Sub::Rings, -int64_t(15 * kMiB));
    CHECK(l.current(Sub::Rings) == 5 * kMiB);
    CHECK(l.peak(Sub::Rings) == 20 * kMiB);           // the peak stays
    CHECK(l.total_peak() == 30 * kMiB);
    l.add(Sub::Rings, -int64_t(100 * kMiB));           // clamps at zero
    CHECK(l.current(Sub::Rings) == 0);
    l.set(Sub::Targets, 40 * kMiB);                     // a new total peak
    CHECK(l.total_peak() == 50 * kMiB);
    l.reset();
    CHECK(l.total() == 0 && l.total_peak() == 0 && l.peak(Sub::Targets) == 0);
}

TEST(ledger_report_names_every_subsystem) {
    MemLedger l;
    l.set(Sub::Textures, 3 * kMiB / 2);
    const std::string r = l.report();
    CHECK(r.rfind("mem: total_mib=1.5", 0) == 0);
    CHECK(r.find(" textures=1.5/1.5") != std::string::npos);
    for (int i = 0; i < kSubCount; ++i) CHECK(r.find(std::string(" ") + to_string(static_cast<Sub>(i)) + "=") != std::string::npos);
}

TEST(ledger_is_thread_safe) {
    MemLedger l;
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t)
        ts.emplace_back([&] {
            for (int i = 0; i < 10000; ++i) { l.add(Sub::Heap, 64); l.add(Sub::Heap, -64); }
            l.add(Sub::Heap, 4096);
        });
    for (auto& t : ts) t.join();
    CHECK(l.current(Sub::Heap) == 4 * 4096);
    CHECK(l.peak(Sub::Heap) >= 4 * 4096);
}

TEST(application_defaults_fit_the_documented_limit) {
    const BudgetConfig c = default_budget(LaunchMode::Application, 23 * kMiB);
    CHECK(c.code == 23 * kMiB);
    CHECK(c.textures == 768 * kMiB && c.rings == 304 * kMiB && c.targets == 192 * kMiB);
    const BudgetPlan p = plan_budget(c, kApplicationLimitDefault, LaunchMode::Application);
    CHECK(p.fits);
    CHECK(p.fallbacks.empty());
    CHECK(p.error.empty());
    CHECK(p.planned == c.total() + kHeadroom);
    CHECK(p.planned < kApplicationLimitDefault * 2 / 3);   // under two thirds of the application pool (about 1.9 of 3.1 GiB)
}

TEST(unknown_limit_keeps_the_caps) {
    const BudgetConfig c = default_budget(LaunchMode::Application);
    const BudgetPlan p = plan_budget(c, 0, LaunchMode::Application);
    CHECK(p.fits && p.fallbacks.empty() && p.caps.textures == c.textures);
}

TEST(fallbacks_step_down_in_order_until_it_fits) {
    BudgetConfig c = default_budget(LaunchMode::Application, 24 * kMiB);
    // Exactly 384 MiB of texture cache too much: the first step (768 -> 384) is enough.
    const uint64_t limit = c.total() + kHeadroom - 384 * kMiB;
    BudgetPlan p = plan_budget(c, limit, LaunchMode::Application);
    CHECK(p.fits);
    CHECK(p.fallbacks.size() == 1);
    CHECK(p.fallbacks.size() == 1 && p.fallbacks[0] == "textures 768->384 MiB");
    CHECK(p.caps.textures == 384 * kMiB && p.caps.rings == c.rings);
    // Needing more than the textures can give: textures go to their floor, then the rings shrink.
    p = plan_budget(c, c.total() + kHeadroom - 800 * kMiB, LaunchMode::Application);
    CHECK(p.fits);
    CHECK(p.caps.textures == 64 * kMiB);
    CHECK(p.caps.rings < c.rings);
    CHECK(p.caps.targets == c.targets);   // not reached
    CHECK(p.planned <= p.limit);
    CHECK(p.fallbacks.size() >= 3);
    CHECK(p.summary().find("fits=1") == 0);
}

TEST(floors_are_never_crossed_and_over_budget_explains_itself) {
    const BudgetConfig c = default_budget(LaunchMode::Applet, 24 * kMiB);
    const BudgetFloors f;
    CHECK(c.textures == f.textures && c.rings == f.rings && c.targets == f.targets && c.zpack == f.zpack);
    const BudgetPlan p = plan_budget(c, kAppletLimitDefault, LaunchMode::Applet);
    CHECK(!p.fits);   // the fixed part alone (guest window, code, system) is beyond an applet's pool
    CHECK(p.caps.textures == f.textures && p.caps.rings == f.rings && p.caps.targets == f.targets);
    CHECK(p.error.find("applet") != std::string::npos);
    CHECK(p.error.find("application mode") != std::string::npos);
    CHECK(p.summary().find("fits=0") == 0);
    // A non-power-of-two floor: halving stops at the floor, not below it.
    BudgetConfig odd = default_budget(LaunchMode::Application);
    odd.textures = 100 * kMiB;
    const BudgetPlan q = plan_budget(odd, 1, LaunchMode::Application);
    CHECK(!q.fits && q.caps.textures == f.textures && q.caps.zpack == f.zpack);
    CHECK(q.error.find("Close other software") != std::string::npos);
}

TEST(applet_fits_when_the_console_reports_more) {
    // Some setups give a library applet more memory (hbloader's applet_heap_* settings); the same plan then fits.
    const BudgetConfig c = default_budget(LaunchMode::Applet, 24 * kMiB);
    const BudgetPlan p = plan_budget(c, 1024 * kMiB, LaunchMode::Applet);
    CHECK(p.fits && p.fallbacks.empty());
}

TEST(caps_below_the_floor_are_raised_to_it) {
    BudgetConfig c = default_budget(LaunchMode::Application);
    c.textures = 0;
    c.targets = 0;                 // 0 would read as "renderer default" downstream
    c.rings = 1 * kMiB;
    c.zpack = 0;
    const BudgetFloors f;
    for (uint64_t limit : {uint64_t(0), kApplicationLimitDefault, uint64_t(1)}) {
        const BudgetPlan p = plan_budget(c, limit, LaunchMode::Application);
        CHECK(p.caps.textures == f.textures && p.caps.targets == f.targets);
        CHECK(p.caps.rings == f.rings && p.caps.zpack == f.zpack);
    }
}
