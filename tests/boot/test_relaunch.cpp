// SPDX-License-Identifier: GPL-3.0-or-later
// Same-title relaunch helpers of the game NRO (src/switch/boot/relaunch.hpp). Synthetic arguments only.
#include <cstdio>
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
    if (failures) return 1;
    std::printf("test_relaunch: ok\n");
    return 0;
}
