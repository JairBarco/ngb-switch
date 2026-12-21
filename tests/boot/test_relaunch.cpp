// SPDX-License-Identifier: GPL-3.0-or-later
// Same-title relaunch helpers of the game NRO (src/switch/boot/relaunch.hpp). Synthetic arguments only.
#include <cstdio>
#include <cstring>
#include <string>

#include "relaunch.hpp"

namespace {
int failures = 0;
#define CHECK(c) \
    do { \
        if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } \
    } while (0)
}  // namespace

int main() {
    using namespace ngb::boot;
    char a0[] = "sdmc:/switch/ngb/ngb-switch.nro", r1[] = "--ngb-relaunch=1", r9[] = "--ngb-relaunch=9",
         bad[] = "--ngb-relaunch=x", two[] = "--ngb-relaunch=12", other[] = "--foo";
    {
        char* v[] = {a0};
        CHECK(relaunch_count(1, v) == 0);
    }
    {
        char* v[] = {a0, other, r1};
        CHECK(relaunch_count(3, v) == 1);
    }
    {
        char* v[] = {a0, r9};
        CHECK(relaunch_count(2, v) == kMaxRelaunch);  // clamped: a forged count never relaunches again
    }
    {
        char* v[] = {a0, bad};
        CHECK(relaunch_count(2, v) == 0);
        char* w[] = {a0, two};
        CHECK(relaunch_count(2, w) == 0);
    }
    CHECK(should_relaunch(true, 0) && should_relaunch(true, kMaxRelaunch - 1));
    CHECK(!should_relaunch(true, kMaxRelaunch) && !should_relaunch(false, 0));
    CHECK(next_load_argv(a0, 0) == "\"sdmc:/switch/ngb/ngb-switch.nro\" --ngb-relaunch=1");
    CHECK(next_load_argv("sdmc:/a b/x.nro", 2) == "\"sdmc:/a b/x.nro\" --ngb-relaunch=3");
    CHECK(next_load_argv("", 0).empty() && next_load_argv("sdmc:/a\"b.nro", 0).empty());
    // Three relaunches at most: the count each boot sees, from a fresh start.
    int boots = 1, c = 0;
    while (should_relaunch(true, c)) { ++boots; ++c; }
    CHECK(boots == 1 + kMaxRelaunch);
    CHECK(!gpu_load_meter_off(false, 18));   // console: meter on
    CHECK(gpu_load_meter_off(true, 18));     // flag file
    CHECK(gpu_load_meter_off(false, 3));     // emulator without firmware reports 3.0.0
    CHECK(!gpu_load_meter_off(false, 6));
    CHECK(relaunch_action(false, true) == RelaunchAction::None);
    CHECK(relaunch_action(false, false) == RelaunchAction::None);
    CHECK(relaunch_action(true, true) == RelaunchAction::Relaunch);
    CHECK(relaunch_action(true, false) == RelaunchAction::ExitWithMessage);   // never waits forever
    CHECK(std::strstr(kSetupDoneMessage, "start Ninja Gaiden Black again") != nullptr);
    CHECK(kSetupDoneShowMs >= 3000 && kSetupDoneShowMs <= 10000);
    // The restart notice and the pending marker.
    CHECK(kRelaunchShowMs >= 2500 && kRelaunchShowMs <= 4000);
    CHECK(std::strstr(kRelaunchMessage, "First-time setup complete") && std::strstr(kRelaunchMessage, "restarting"));
    CHECK(start_check(0, false) == StartCheck::Normal && start_check(2, false) == StartCheck::Normal);
    CHECK(start_check(1, true) == StartCheck::ChainOk && start_check(kMaxRelaunch, true) == StartCheck::ChainOk);
    CHECK(start_check(0, true) == StartCheck::ChainFailed);
    {
        const char* t = std::getenv("TMPDIR");
        const std::string dir = t && *t ? t : "/tmp";
        const std::string path = relaunch_marker_path(dir);
        CHECK(path == dir + "/relaunch-pending");
        remove_relaunch_marker(path);
        CHECK(!relaunch_marker_exists(path));
        CHECK(write_relaunch_marker(path, 1) && relaunch_marker_exists(path));
        // One whole chain: the first process writes the marker; the second starts with the argument and clears it.
        CHECK(start_check(1, relaunch_marker_exists(path)) == StartCheck::ChainOk);
        remove_relaunch_marker(path);
        CHECK(start_check(1, relaunch_marker_exists(path)) == StartCheck::Normal);
        // A dropped chain: the next start has no argument and the marker is there; consuming it lets the next start boot.
        CHECK(write_relaunch_marker(path, 1));
        CHECK(start_check(0, relaunch_marker_exists(path)) == StartCheck::ChainFailed);
        remove_relaunch_marker(path);
        CHECK(start_check(0, relaunch_marker_exists(path)) == StartCheck::Normal);
        CHECK(!write_relaunch_marker("/nonexistent-dir-for-test/relaunch-pending", 1));
    }
    {   // The setup-finished exit is a notice, never the failure screen; real failures still are.
        CHECK(!splash_failed(true, true, true));
        CHECK(!splash_failed(false, false, false));
        CHECK(splash_failed(true, false, false) && splash_failed(false, true, false));
    }
    if (failures) return 1;
    std::printf("test_relaunch: ok\n");
    return 0;
}
