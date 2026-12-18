// SPDX-License-Identifier: GPL-3.0-or-later
// Opt-in overclock: the profile table, apply/restore against the fake clock backend, and every exit path.
#define NGB_TEST_NAME "platform_overclock"
#include "check.hpp"

#include <string>

#include "../../src/platform/overclock.hpp"

using namespace ngb::platform;

namespace {
constexpr uint32_t kStockCpu = 1020000000u, kStockGpu = 768000000u;
bool is_stock(const FakeClockBackend& f, uint32_t cpu = kStockCpu, uint32_t gpu = kStockGpu) { return f.cpu_hz == cpu && f.gpu_hz == gpu; }
}  // namespace

TEST(table_is_modest_and_inside_documented_ranges) {
    CHECK(kOverclockTable[0].profile == OverclockProfile::Off && kOverclockTable[1].profile == OverclockProfile::Mild &&
          kOverclockTable[2].profile == OverclockProfile::Boosted);
    const ClockTarget off = overclock_target(OverclockProfile::Off, OpMode::Docked);
    CHECK(off.cpu_hz == 0 && off.gpu_hz == 0);
    for (OpMode m : {OpMode::Docked, OpMode::Handheld}) {
        const ClockTarget cap = m == OpMode::Docked ? kSafeMaxDocked : kSafeMaxHandheld;
        ClockTarget prev{0, 0};
        for (OverclockProfile p : {OverclockProfile::Mild, OverclockProfile::Boosted}) {
            const ClockTarget t = overclock_target(p, m);
            CHECK(t.cpu_hz > 0 && t.gpu_hz > 0);
            CHECK(t.cpu_hz <= cap.cpu_hz && t.gpu_hz <= cap.gpu_hz);
            CHECK(t.cpu_hz <= kDocumentedCpuMaxHz && t.gpu_hz <= kDocumentedGpuMaxHz);
            CHECK(t.cpu_hz >= prev.cpu_hz && t.gpu_hz >= prev.gpu_hz);  // Boosted never below Mild
            prev = t;
        }
    }
    // Every profile is genuinely ABOVE the rates the system holds in application mode (console finding 2026-12-18): docked CPU 1020 /
    // GPU 768, handheld CPU 1020 / GPU up to 460.8 MHz. Never past the SoC's own ceilings (CPU 1785 boost, handheld GPU 768 docked max).
    constexpr uint32_t kHandheldStockGpu = 460800000u;
    for (OverclockProfile p : {OverclockProfile::Mild, OverclockProfile::Boosted}) {
        const ClockTarget d = overclock_target(p, OpMode::Docked), h = overclock_target(p, OpMode::Handheld);
        CHECK(d.cpu_hz > kStockCpu && d.gpu_hz > kStockGpu);
        CHECK(h.cpu_hz > kStockCpu && h.gpu_hz > kHandheldStockGpu);
        CHECK(h.cpu_hz <= d.cpu_hz && h.gpu_hz <= d.gpu_hz);   // handheld never above docked
    }
    CHECK(overclock_target(OverclockProfile::Boosted, OpMode::Handheld).gpu_hz <= 768000000u);
}

TEST(ceilings_clamp_a_bad_table_entry) {
    // overclock_target clamps against the ceilings; the table entries themselves must already be within them.
    for (const OverclockEntry& e : kOverclockTable) {
        CHECK(e.docked.cpu_hz <= kSafeMaxDocked.cpu_hz && e.docked.gpu_hz <= kSafeMaxDocked.gpu_hz);
        CHECK(e.handheld.cpu_hz <= kSafeMaxHandheld.cpu_hz && e.handheld.gpu_hz <= kSafeMaxHandheld.gpu_hz);
    }
    CHECK(kSafeMaxHandheld.cpu_hz <= kSafeMaxDocked.cpu_hz && kSafeMaxHandheld.gpu_hz < kSafeMaxDocked.gpu_hz);
}

TEST(nothing_is_applied_until_a_profile_is_selected) {
    FakeClockBackend f;
    {
        OverclockController c(f);
        CHECK(c.active() == OverclockProfile::Off && !c.changed());
        CHECK(f.calls.empty());          // constructing the controller (launch) touches nothing
        c.restore();
        CHECK(f.calls.empty());          // and restoring with nothing changed touches nothing either
    }
    CHECK(f.calls.empty() && is_stock(f));
}

TEST(select_applies_the_table_and_off_restores) {
    FakeClockBackend f;
    OverclockController c(f);
    CHECK(c.select(OverclockProfile::Mild, OpMode::Docked));
    CHECK(c.active() == OverclockProfile::Mild);
    CHECK(f.cpu_hz == kOverclockTable[1].docked.cpu_hz && f.gpu_hz == kOverclockTable[1].docked.gpu_hz);
    CHECK(c.stock_cpu_hz() == kStockCpu && c.stock_gpu_hz() == kStockGpu);
    // Mild to Boosted keeps the first stock reading.
    CHECK(c.select(OverclockProfile::Boosted, OpMode::Docked));
    CHECK(f.cpu_hz == kOverclockTable[2].docked.cpu_hz && c.stock_cpu_hz() == kStockCpu);
    CHECK(c.select(OverclockProfile::Off, OpMode::Docked));
    CHECK(c.active() == OverclockProfile::Off && is_stock(f));
}

TEST(handheld_uses_lower_values) {
    FakeClockBackend f;
    f.cpu_hz = 1020000000u;
    f.gpu_hz = 307200000u;  // a handheld-style stock GPU
    OverclockController c(f);
    CHECK(c.select(OverclockProfile::Boosted, OpMode::Handheld));
    CHECK(f.cpu_hz == kOverclockTable[2].handheld.cpu_hz && f.gpu_hz == kOverclockTable[2].handheld.gpu_hz);
    CHECK(f.cpu_hz <= kOverclockTable[2].docked.cpu_hz && f.gpu_hz < kOverclockTable[2].docked.gpu_hz);
    c.restore();
    CHECK(is_stock(f, 1020000000u, 307200000u));
}

TEST(never_lowers_a_clock_below_stock) {
    FakeClockBackend f;
    f.cpu_hz = 1581000000u;  // the system already runs the CPU faster than Mild's target
    OverclockController c(f);
    CHECK(c.select(OverclockProfile::Mild, OpMode::Docked));
    CHECK(f.cpu_hz == 1581000000u);          // untouched
    CHECK(f.gpu_hz == kOverclockTable[1].docked.gpu_hz);
    c.restore();
    CHECK(f.cpu_hz == 1581000000u && f.gpu_hz == kStockGpu);
}

TEST(restore_on_every_exit_path) {
    // 1. explicit exit
    { FakeClockBackend f; OverclockController c(f); c.select(OverclockProfile::Boosted, OpMode::Docked); c.on_exit(); CHECK(is_stock(f) && !c.changed()); }
    // 2. suspend / sleep
    { FakeClockBackend f; OverclockController c(f); c.select(OverclockProfile::Mild, OpMode::Docked); c.on_suspend(); CHECK(is_stock(f) && c.active() == OverclockProfile::Off); }
    // 3. destructor (normal return from main, exceptions unwinding)
    { FakeClockBackend f; { OverclockController c(f); c.select(OverclockProfile::Boosted, OpMode::Docked); CHECK(!is_stock(f)); } CHECK(is_stock(f)); }
    // 4. crash path: only the registered emergency hook can run
    { FakeClockBackend f; OverclockController c(f); overclock_set_emergency(&c); c.select(OverclockProfile::Boosted, OpMode::Handheld);
      CHECK(!is_stock(f)); overclock_emergency_restore(); CHECK(is_stock(f)); overclock_set_emergency(nullptr); overclock_emergency_restore(); }
    // 5. applet events: HOME / sleep (Background), library applet (OutOfFocus) and the exit request all restore
    {
        struct Case { AppletEvent e; };
        const AppletEvent evs[] = {AppletEvent::focus_changed(Focus::Background), AppletEvent::focus_changed(Focus::OutOfFocus), AppletEvent::exit_request()};
        for (const AppletEvent& e : evs) {
            FakeClockBackend f;
            OverclockController c(f);
            AppletMachine m(OpMode::Docked);
            c.select(OverclockProfile::Boosted, OpMode::Docked);
            CHECK(!is_stock(f));
            const Actions a = m.on_event(e, 100);
            CHECK(overclock_must_restore(a));
            if (overclock_must_restore(a)) c.restore();
            CHECK(is_stock(f));
        }
        // Coming back into focus restores nothing and applies nothing: the profile stays Off until selected again.
        FakeClockBackend f;
        OverclockController c(f);
        AppletMachine m(OpMode::Docked);
        m.on_event(AppletEvent::focus_changed(Focus::Background), 0);
        const Actions back = m.on_event(AppletEvent::focus_changed(Focus::InFocus), 10);
        CHECK(!overclock_must_restore(back) && f.calls.empty() && c.active() == OverclockProfile::Off);
    }
}

TEST(dock_change_reapplies_with_the_new_mode) {
    FakeClockBackend f;
    OverclockController c(f);
    c.select(OverclockProfile::Mild, OpMode::Handheld);
    CHECK(f.cpu_hz == kOverclockTable[1].handheld.cpu_hz);
    // The clocks are still the ones we set (the system has not moved them): they go back to stock, stock is read again and the
    // docked row is applied.
    f.gpu_hz = 768000000u;   // docked stock GPU as the system sets it; the CPU stays at the value we set
    f.calls.clear();
    CHECK(c.on_mode_change(OpMode::Docked));
    CHECK(c.active() == OverclockProfile::Mild && f.cpu_hz == kOverclockTable[1].docked.cpu_hz && f.gpu_hz == kOverclockTable[1].docked.gpu_hz);
    CHECK(c.stock_gpu_hz() == 768000000u && c.stock_cpu_hz() == kStockCpu);   // the new reading, not the handheld one
    c.restore();
    CHECK(is_stock(f));
    // The system moved both clocks itself: the old stock is NOT written back over its new values.
    FakeClockBackend g;
    g.gpu_hz = 307200000u;
    OverclockController d(g);
    d.select(OverclockProfile::Boosted, OpMode::Handheld);
    g.cpu_hz = 1020000000u;
    g.gpu_hz = 537600000u;
    g.calls.clear();
    CHECK(d.on_mode_change(OpMode::Docked));
    for (const auto& call : g.calls) CHECK(call.hz == kOverclockTable[2].docked.cpu_hz || call.hz == kOverclockTable[2].docked.gpu_hz);
    CHECK(g.cpu_hz == kOverclockTable[2].docked.cpu_hz && d.stock_gpu_hz() == 537600000u);
    d.restore();
    CHECK(is_stock(g, 1020000000u, 537600000u));
    // Off stays off across a mode change.
    FakeClockBackend h;
    OverclockController o(h);
    CHECK(o.on_mode_change(OpMode::Docked) && h.calls.empty());
}

TEST(failures_leave_stock_clocks_and_report) {
    {   // cannot read the current clocks: nothing is set
        FakeClockBackend f; f.fail_get = true;
        OverclockController c(f);
        std::string err;
        CHECK(!c.select(OverclockProfile::Mild, OpMode::Docked, &err) && !err.empty());
        CHECK(f.calls.empty() && c.active() == OverclockProfile::Off);
    }
    {   // the GPU refuses after the CPU was raised: the CPU goes back to stock
        FakeClockBackend f; f.fail_set_gpu = true;
        OverclockController c(f);
        std::string err;
        CHECK(!c.select(OverclockProfile::Boosted, OpMode::Docked, &err) && !err.empty());
        CHECK(is_stock(f) && c.active() == OverclockProfile::Off && !c.changed());
    }
    {   // restore refused once, then succeeds: a retry from the exit path still gets back to stock
        FakeClockBackend f;
        OverclockController c(f);
        c.select(OverclockProfile::Boosted, OpMode::Docked);
        f.fail_set_cpu = true;
        CHECK(!c.restore() && c.changed());
        f.fail_set_cpu = false;
        CHECK(c.restore() && is_stock(f) && !c.changed());
    }
}

// ---- effective clocks, OS re-assert and status (console finding 2026-12-18) -----------------------------------------------

TEST(handheld_profiles_change_a_real_handheld_system) {
    // The case that "changed nothing" on the console: handheld, GPU already at 460.8 MHz.
    for (OverclockProfile p : {OverclockProfile::Mild, OverclockProfile::Boosted}) {
        FakeClockBackend f;
        f.gpu_hz = 460800000u;
        OverclockController c(f);
        CHECK(c.select(p, OpMode::Handheld));
        const ClockTarget t = overclock_target(p, OpMode::Handheld);
        CHECK(f.cpu_hz == t.cpu_hz && f.gpu_hz == t.gpu_hz && f.cpu_hz > kStockCpu && f.gpu_hz > 460800000u);
        CHECK(c.stock_gpu_hz() == 460800000u);   // the stock reading is kept for the log and the restore
        const OverclockStatus st = c.status();
        CHECK(st.holds() && st.stock_cpu == kStockCpu && st.stock_gpu == 460800000u);
        CHECK(overclock_status_text(st).find("overclock active: CPU ") == 0);
        c.restore();
        CHECK(f.cpu_hz == kStockCpu && f.gpu_hz == 460800000u);
    }
}

TEST(verify_reasserts_after_the_os_moves_a_clock) {
    FakeClockBackend f;
    f.gpu_hz = 460800000u;
    OverclockController c(f);
    c.select(OverclockProfile::Boosted, OpMode::Handheld);
    f.calls.clear();
    CHECK(!c.verify(OpMode::Handheld) && f.calls.empty());       // nothing moved: no writes
    f.os_sets(kStockCpu, 384000000u);                            // apm performance mode change: the OS resets both
    CHECK(c.verify(OpMode::Handheld));
    const ClockTarget t = overclock_target(OverclockProfile::Boosted, OpMode::Handheld);
    CHECK(f.cpu_hz == t.cpu_hz && f.gpu_hz == t.gpu_hz);
    CHECK(c.stock_gpu_hz() == 384000000u && c.status().reasserts == 2);   // the OS value is the new stock
    CHECK(!c.verify(OpMode::Handheld));
    c.restore();
    CHECK(f.cpu_hz == kStockCpu && f.gpu_hz == 384000000u);      // stock = what the OS holds now, not the stale reading
    CHECK(!c.verify(OpMode::Handheld) && c.active() == OverclockProfile::Off);
}

TEST(verify_never_lowers_a_clock_the_os_raised) {
    FakeClockBackend f;
    OverclockController c(f);
    c.select(OverclockProfile::Mild, OpMode::Docked);
    f.os_sets(1785000000u, kStockGpu);       // boost mode: the OS raises the CPU above Mild's target
    f.calls.clear();
    CHECK(c.verify(OpMode::Docked));
    CHECK(f.cpu_hz == 1785000000u);          // untouched
    CHECK(f.gpu_hz == kOverclockTable[1].docked.gpu_hz);
    c.restore();
    CHECK(f.cpu_hz == 1785000000u && f.gpu_hz == kStockGpu);
}

TEST(verify_failure_is_reported_and_stock_is_still_restorable) {
    FakeClockBackend f;
    OverclockController c(f);
    c.select(OverclockProfile::Mild, OpMode::Docked);
    f.os_sets(kStockCpu, kStockGpu);
    f.fail_set_cpu = true;
    c.verify(OpMode::Docked);
    CHECK(c.status().error == "rc=0xFAKE" && overclock_status_text(c.status()).find("failed rc=0xFAKE") != std::string::npos);
    f.fail_set_cpu = false;
    CHECK(c.restore() && f.cpu_hz == kStockCpu && f.gpu_hz == kStockGpu);
}

TEST(status_text_reports_rejection_and_unchanged_clocks) {
    {   // the console refuses the set call: failed rc=..., profile stays Off
        FakeClockBackend f;
        f.fail_set_cpu = true;
        OverclockController c(f);
        std::string err;
        CHECK(!c.select(OverclockProfile::Mild, OpMode::Docked, &err) && err == "rc=0xFAKE");
        CHECK(overclock_status_text(c.status()) == "overclock failed rc=0xFAKE");
        f.fail_set_cpu = false;
        CHECK(c.select(OverclockProfile::Off, OpMode::Docked) && overclock_status_text(c.status()).empty());
    }
    {   // the call returns success but the clock does not move (the system ignores it): said plainly
        struct Stubborn : FakeClockBackend {
            bool set_hz(ClockDomain, uint32_t) override { return true; }
        } f;
        OverclockController c(f);
        CHECK(c.select(OverclockProfile::Mild, OpMode::Docked));
        const std::string t = overclock_status_text(c.status());
        CHECK(t.find("not applied") != std::string::npos);
    }
    OverclockStatus none;
    CHECK(overclock_status_text(none).empty());
}
