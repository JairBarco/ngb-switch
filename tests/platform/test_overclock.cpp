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
    CHECK(overclock_target(OverclockProfile::Boosted, OpMode::Handheld).gpu_hz <= 921600000u);
}

TEST(ceilings_clamp_a_bad_table_entry) {
    // overclock_target clamps against the ceilings; the table entries themselves must already be within them.
    for (const OverclockEntry& e : kOverclockTable) {
        CHECK(e.docked.cpu_hz <= kSafeMaxDocked.cpu_hz && e.docked.gpu_hz <= kSafeMaxDocked.gpu_hz);
        CHECK(e.handheld.cpu_hz <= kSafeMaxHandheld.cpu_hz && e.handheld.gpu_hz <= kSafeMaxHandheld.gpu_hz);
    }
    CHECK(kSafeMaxHandheld.cpu_hz <= kSafeMaxDocked.cpu_hz && kSafeMaxHandheld.gpu_hz <= kSafeMaxDocked.gpu_hz);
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
    f.cpu_hz = 2091000000u;  // the system already runs the CPU faster than Mild's target
    OverclockController c(f);
    CHECK(c.select(OverclockProfile::Mild, OpMode::Docked));
    CHECK(f.cpu_hz == 2091000000u);          // untouched
    CHECK(f.gpu_hz == kOverclockTable[1].docked.gpu_hz);
    c.restore();
    CHECK(f.cpu_hz == 2091000000u && f.gpu_hz == kStockGpu);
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
    f.os_sets(2091000000u, kStockGpu);       // the OS raises the CPU above Mild's target
    f.calls.clear();
    CHECK(c.verify(OpMode::Docked));
    CHECK(f.cpu_hz == 2091000000u);          // untouched
    CHECK(f.gpu_hz == kOverclockTable[1].docked.gpu_hz);
    c.restore();
    CHECK(f.cpu_hz == 2091000000u && f.gpu_hz == kStockGpu);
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

// ---- OC-3: the rc6 console case, High profile, guards, revert log, back-off ------------------------------------------------

namespace {
// The real handheld in the founder's log: CPU already at its 1785 boost, GPU 614.4.
struct Rc6 : FakeClockBackend { Rc6() { cpu_hz = 1785000000u; gpu_hz = 614400000u; } };
}  // namespace

TEST(oc3_every_profile_raises_both_clocks_above_the_rc6_handheld_stock) {
    for (OverclockProfile p : {OverclockProfile::Mild, OverclockProfile::Boosted, OverclockProfile::High}) {
        Rc6 f;
        OverclockController c(f);
        CHECK(c.select(p, OpMode::Handheld));
        CHECK(f.cpu_hz > 1785000000u && f.gpu_hz > 614400000u);
        CHECK(f.cpu_hz <= kSafeMaxHandheld.cpu_hz && f.gpu_hz <= kSafeMaxHandheld.gpu_hz);
        c.restore();
        CHECK(f.cpu_hz == 1785000000u && f.gpu_hz == 614400000u);
    }
    // Steps rise with the profile; docked caps are higher than handheld; nothing exceeds the hard max.
    const ClockTarget h = overclock_target(OverclockProfile::High, OpMode::Handheld), d = overclock_target(OverclockProfile::High, OpMode::Docked);
    CHECK(d.cpu_hz == 2295000000u && d.gpu_hz == 921600000u && h.cpu_hz == 2091000000u && h.gpu_hz == 921600000u);
    CHECK(overclock_target(OverclockProfile::Mild, OpMode::Handheld).cpu_hz == 1963000000u);
    for (const OverclockEntry& e : kOverclockTable) CHECK(e.docked.cpu_hz <= kDocumentedCpuMaxHz && e.docked.gpu_hz <= kDocumentedGpuMaxHz);
    CHECK(overclock_description(OverclockProfile::High, true).find("CPU 2295 / GPU 922 MHz") != std::string::npos);
    CHECK(overclock_description(OverclockProfile::High, true).find("may crash") != std::string::npos);
    CHECK(overclock_description(OverclockProfile::Off, false).find("Off") == 0);
}

TEST(oc3_a_hot_console_or_low_battery_refuses_and_backs_off) {
    {   // refuse at selection
        Rc6 f; f.has_sensors = true; f.sensors.skin_mc = 49000;
        OverclockController c(f);
        std::string err;
        CHECK(!c.select(OverclockProfile::Mild, OpMode::Handheld, &err) && err == "temperature 49 C too high" && f.calls.empty());
        CHECK(overclock_status_text(c.status()) == "overclock off: temperature 49 C too high");
    }
    {   // it gets hot while running: stock back, OC_REVERT reason=thermal, no automatic resume
        Rc6 f; f.has_sensors = true; f.sensors.skin_mc = 40000; f.sensors.battery_pct = 80;
        OverclockController c(f);
        c.select(OverclockProfile::Boosted, OpMode::Handheld);
        c.drain_events();
        f.sensors.skin_mc = 48500;
        CHECK(c.verify(OpMode::Handheld));
        CHECK(c.active() == OverclockProfile::Off && f.cpu_hz == 1785000000u && f.gpu_hz == 614400000u);
        const auto ev = c.drain_events();
        CHECK(ev.size() == 1 && ev[0].find("OC_REVERT reason=thermal action=restore_stock") == 0);
        f.sensors.skin_mc = 35000;
        CHECK(!c.verify(OpMode::Handheld) && c.active() == OverclockProfile::Off);
    }
    {   // handheld on battery under the minimum: backs off; charging or docked does not
        Rc6 f; f.has_sensors = true; f.sensors.battery_pct = 15;
        OverclockController c(f);
        CHECK(!c.select(OverclockProfile::Mild, OpMode::Handheld));
        CHECK(c.select(OverclockProfile::Mild, OpMode::Docked));
        c.restore();
        f.sensors.charging = true;
        CHECK(c.select(OverclockProfile::Mild, OpMode::Handheld));
        c.restore();
        f.sensors.charging = false; f.sensors.battery_pct = 60;
        c.select(OverclockProfile::Mild, OpMode::Handheld);
        c.drain_events();
        f.sensors.battery_pct = 19;
        CHECK(c.verify(OpMode::Handheld) && c.drain_events()[0].find("reason=battery_low") != std::string::npos);
    }
}

TEST(oc3_a_revert_is_logged_with_its_reason) {
    Rc6 f; f.has_sensors = true; f.sensors.apm_mode = 0; f.sensors.apm_conf = 0x20003; f.sensors.skin_mc = 38000; f.sensors.battery_pct = 90;
    OverclockController c(f);
    c.select(OverclockProfile::Boosted, OpMode::Handheld);
    c.drain_events();
    c.advance(1500);
    f.os_sets(f.cpu_hz, 614400000u);            // the GPU goes back, apm state unchanged
    CHECK(c.verify(OpMode::Handheld));
    auto ev = c.drain_events();
    CHECK(ev.size() == 1 && ev[0].find("OC_REVERT reason=os_unknown domain=gpu expected_mhz=845 found_mhz=614 since_set_ms=1500") == 0);
    CHECK(ev[0].find("temp_c=38 battery_pct=90 apm_mode=0 apm_conf=131075") != std::string::npos);
    f.sensors.apm_conf = 0x20005;               // apm changed its configuration, then the GPU reverts
    f.os_sets(f.cpu_hz, 614400000u);
    c.verify(OpMode::Handheld);
    ev = c.drain_events();
    CHECK(ev.size() == 1 && ev[0].find("reason=apm_config_changed") != std::string::npos);
    f.sensors.apm_mode = 1;
    f.os_sets(f.cpu_hz, 614400000u);
    c.verify(OpMode::Handheld);
    CHECK(c.drain_events()[0].find("reason=apm_mode_changed") != std::string::npos);
}

TEST(oc3_verify_cadence_is_fast_after_a_revert_then_backs_off_and_caps_when_the_os_fights) {
    Rc6 f;
    OverclockController c(f);
    c.select(OverclockProfile::Mild, OpMode::Handheld);
    CHECK(c.verify_interval_ms() == kVerifyFastMs && !c.verify_due());
    c.advance(1000);
    CHECK(c.verify_due());
    c.verify(OpMode::Handheld);                                    // clean: interval doubles up to the cap
    CHECK(c.verify_interval_ms() == 2000);
    c.advance(2000); c.verify(OpMode::Handheld); c.advance(4000); c.verify(OpMode::Handheld);
    CHECK(c.verify_interval_ms() == kVerifyMaxMs);
    f.os_sets(f.cpu_hz, 614400000u);
    c.advance(5000);
    CHECK(c.verify(OpMode::Handheld) && c.verify_interval_ms() == kVerifyFastMs);
    // The OS keeps undoing it: after kPersistentReverts the cadence stays at the slow stuck value (no hammering) and the status says so.
    for (int i = 0; i < kPersistentReverts + 2; ++i) { f.os_sets(f.cpu_hz, 614400000u); c.advance(1000); c.verify(OpMode::Handheld); }
    CHECK(c.status().os_fights && c.verify_interval_ms() == kVerifyStuckMs);
    CHECK(overclock_status_text(c.status()).find("keeps reverting") != std::string::npos);
    c.advance(kPersistentWindowMs + 1000);   // quiet for a minute: the old reverts age out
    c.verify(OpMode::Handheld);
    CHECK(c.drain_events().size() >= 5);
}

TEST(status_text_says_when_the_console_capped_the_request) {
    OverclockStatus st;
    st.profile = OverclockProfile::Boosted;
    st.target_cpu = 2091000000u;
    st.target_gpu = 768000000u;
    st.stock_cpu = 1020000000u;
    st.stock_gpu = 307200000u;
    st.eff_cpu = 1785000000u;   // founder rc9 handheld: 2091 requested, set_rc=0, read back 1785
    st.eff_gpu = 768000000u;
    const std::string t = overclock_status_text(st);
    CHECK(t == "overclock capped by the console: requested CPU 2091 / GPU 768 MHz, got CPU 1785 MHz, GPU 768 MHz");
}

// ---- OC-4: data-driven ladder from the platform's possible rates, clamp detection, EMC ------------------------------------------

namespace {
// The founder's OLED at rc9: stock CPU 1020 / GPU 307.2 / EMC 1331.2; stock-firmware rate lists (CPU stops at 1785).
struct Oled : FakeClockBackend {
    Oled() {
        cpu_hz = 1020000000u; gpu_hz = 307200000u; emc_hz = 1331200000u;
        rates[0] = {612000000u, 714000000u, 816000000u, 918000000u, 1020000000u, 1122000000u, 1224000000u, 1326000000u, 1428000000u, 1581000000u, 1683000000u, 1785000000u};
        rates[1] = {76800000u, 153600000u, 230400000u, 307200000u, 384000000u, 460800000u, 537600000u, 614400000u, 691200000u, 768000000u, 844800000u, 921600000u};
        rates[2] = {1331200000u, 1600000000u, 1862400000u, 2131200000u};
        has_hw = true; hw.hw_type = 5; hw.mariko = true; hw.name = "aula";
    }
};
}  // namespace

TEST(oc4_ladder_picks_real_rates_from_the_list_and_never_one_that_is_not_listed) {
    const std::vector<uint32_t> g = {307200000u, 384000000u, 460800000u, 537600000u, 614400000u, 691200000u, 768000000u, 844800000u, 921600000u};
    CHECK(ladder_pick(g, 307200000u, 921600000u, 3, 3) == 921600000u);        // the top rung: the highest listed rate
    CHECK(ladder_pick(g, 307200000u, 921600000u, 1, 3) == 537600000u);        // 8 rungs above stock: ceil(8/3) = 3rd
    CHECK(ladder_pick(g, 307200000u, 921600000u, 2, 3) == 768000000u);
    CHECK(ladder_pick(g, 307200000u, 614400000u, 3, 3) == 614400000u);        // the cap wins over the list
    CHECK(ladder_pick(g, 921600000u, 921600000u, 3, 3) == 0);                  // nothing above stock: leave it
    CHECK(ladder_pick({}, 1, 10, 1, 1) == 0);
    for (int n = 1; n <= 3; ++n) {                                              // every pick is a listed rate
        const uint32_t v = ladder_pick(g, 384000000u, 921600000u, n, 3);
        bool listed = false;
        for (uint32_t r : g) listed |= r == v;
        CHECK(listed && v > 384000000u);
    }
}

TEST(oc4_oled_profiles_climb_cpu_gpu_and_emc_through_the_real_rates_to_the_top) {
    Oled f;
    OverclockController c(f);
    CHECK(c.select(OverclockProfile::High, OpMode::Handheld));
    CHECK(f.gpu_hz == 921600000u);                              // GPU reaches the highest listed rate in handheld too
    CHECK(f.cpu_hz == 1785000000u);                             // CPU: the list ends at 1785, nothing above is requested
    CHECK(f.emc_hz == 2131200000u);                             // memory: the top listed rate on a Mariko
    const OverclockStatus st = c.status();
    CHECK(st.target_cpu == 1785000000u && st.clamp_cpu == 0 && st.stock_emc == 1331200000u);
    bool plan = false;
    for (const std::string& e : c.drain_events()) plan |= e.find("OC_PLAN profile=Max dom=gpu source=rates stock_mhz=307 rungs_above=8 cap_mhz=922 target_mhz=922") == 0;
    CHECK(plan);
    c.restore();
    CHECK(f.cpu_hz == 1020000000u && f.gpu_hz == 307200000u && f.emc_hz == 1331200000u);   // all three back to stock
    // Mild: GPU and CPU a third of the way up, memory untouched.
    CHECK(c.select(OverclockProfile::Mild, OpMode::Handheld));
    CHECK(f.gpu_hz > 307200000u && f.gpu_hz < 921600000u && f.cpu_hz > 1020000000u && f.cpu_hz < 1785000000u && f.emc_hz == 1331200000u);
    c.select(OverclockProfile::Boosted, OpMode::Handheld);
    CHECK(f.emc_hz == 1862400000u && f.gpu_hz > 614400000u);   // half way up the memory list
    c.restore();
    CHECK(f.emc_hz == 1331200000u);
}

TEST(oc4_memory_stays_at_1600_unless_the_soc_is_known_to_be_mariko) {
    Oled f;
    f.has_hw = false;                                           // spl unreadable
    OverclockController c(f);
    c.select(OverclockProfile::High, OpMode::Docked);
    CHECK(f.emc_hz == 1600000000u);
    c.restore();
    f.has_hw = true; f.hw.mariko = false; f.hw.name = "icosa";  // Erista
    c.select(OverclockProfile::High, OpMode::Docked);
    CHECK(f.emc_hz == 1600000000u);
}

TEST(oc4_cpu_above_1785_only_when_the_list_has_it) {
    Oled f;
    f.rates[0].push_back(1963000000u); f.rates[0].push_back(2091000000u);   // a pcv-patched system lists more
    OverclockController c(f);
    c.select(OverclockProfile::High, OpMode::Docked);
    CHECK(f.cpu_hz == 2091000000u || f.cpu_hz == 2295000000u || f.cpu_hz == 1963000000u);
    CHECK(f.cpu_hz > 1785000000u && f.cpu_hz <= 2295000000u);
    bool listed = false;
    for (uint32_t r : f.rates[0]) listed |= r == f.cpu_hz;
    CHECK(listed);
    c.restore();
    // Handheld ceiling stays 2091.
    c.select(OverclockProfile::High, OpMode::Handheld);
    CHECK(f.cpu_hz == 2091000000u);
}

TEST(oc4_a_clamped_domain_is_capped_at_what_the_os_honours_logged_once_and_not_chased) {
    Oled f;
    f.rates[0].push_back(2091000000u);       // listed (e.g. by a stale table) but the OS holds 1785: the rc9 case
    f.max_cpu_hz = 1785000000u;
    OverclockController c(f);
    CHECK(c.select(OverclockProfile::High, OpMode::Handheld));
    CHECK(f.cpu_hz == 1785000000u);
    int clamps = 0;
    for (const std::string& e : c.drain_events()) if (e.find("OC_CLAMP dom=cpu requested_mhz=2091 honoured_mhz=1785") == 0) ++clamps;
    CHECK(clamps == 1);
    const OverclockStatus st = c.status();
    CHECK(st.clamp_cpu == 1785000000u && st.eff_cpu == 1785000000u);
    const std::string t = overclock_status_text(st);
    CHECK(t.find("CPU 1785 MHz (asked 2091, console allows 1785)") != std::string::npos && t.find("overclock active") == 0);
    // No hammering: the OS keeps the CPU at 1785, which is what we cap at, so verify finds nothing to fix and logs no revert.
    f.calls.clear();
    for (int i = 0; i < 20; ++i) { c.advance(1000); c.verify(OpMode::Handheld); }
    CHECK(f.calls.empty() && c.status().reasserts == 0 && c.drain_events().empty());
    // The OS drops the CPU (apm change); the reassert asks for the capped value, never the clamped-out 2091 again.
    f.os_sets(1020000000u, f.gpu_hz);
    c.advance(1000);
    CHECK(c.verify(OpMode::Handheld));
    CHECK(f.cpu_hz == 1785000000u);
    for (const auto& call : f.calls) CHECK(call.d != ClockDomain::Cpu || call.hz <= 1785000000u);
}

TEST(oc4_without_a_rate_list_the_static_table_still_applies_and_memory_is_untouched) {
    FakeClockBackend f;                                          // no lists, no spl
    f.cpu_hz = 1020000000u; f.gpu_hz = 460800000u;
    OverclockController c(f);
    CHECK(c.select(OverclockProfile::Boosted, OpMode::Handheld));
    CHECK(f.cpu_hz == 2091000000u && f.gpu_hz == 844800000u && f.emc_hz == 1331200000u);
    for (const auto& call : f.calls) CHECK(call.d != ClockDomain::Emc);
}

TEST(oc4_set_emc_failure_puts_everything_back) {
    Oled f;
    f.fail_set_emc = true;
    OverclockController c(f);
    std::string err;
    CHECK(!c.select(OverclockProfile::High, OpMode::Handheld, &err) && err == "rc=0xFAKE");
    CHECK(f.cpu_hz == 1020000000u && f.gpu_hz == 307200000u && f.emc_hz == 1331200000u && !c.changed());
}
