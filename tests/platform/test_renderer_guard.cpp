// SPDX-License-Identifier: GPL-3.0-or-later
// The crash-loop guard for an experimental renderer (src/platform/renderer_guard.hpp).
#define NGB_TEST_NAME "platform_renderer_guard"
#include "check.hpp"

#include <cstdio>
#include <string>
#include <unistd.h>

#include "../../src/platform/renderer_guard.hpp"

using ngb::platform::RendererGuard;

static bool exists(const std::string& p) { return access(p.c_str(), F_OK) == 0; }

TEST(a_launch_that_reaches_the_first_frame_leaves_nothing_behind) {
    const std::string path = "renderer_guard_test.marker";
    std::remove(path.c_str());
    {
        RendererGuard g(path);
        CHECK(!g.previous_launch_crashed());
        CHECK(g.arm() && g.armed() && exists(path));
        g.disarm();   // first game frame
        CHECK(!g.armed() && !exists(path));
        g.disarm();   // idempotent
    }
    RendererGuard next(path);
    CHECK(!next.previous_launch_crashed());
}

TEST(a_launch_that_ends_early_is_seen_once_by_the_next_one) {
    const std::string path = "renderer_guard_test.marker";
    std::remove(path.c_str());
    {
        RendererGuard g(path);
        CHECK(g.arm());
        // crash: no disarm, no destructor work
    }
    RendererGuard next(path);
    CHECK(next.previous_launch_crashed());     // fall back this time
    CHECK(!exists(path));                       // consumed: the launch after that may try again
    CHECK(!next.previous_launch_crashed());
    std::remove(path.c_str());
}

TEST(disarm_without_arm_does_not_touch_another_launchs_marker) {
    const std::string path = "renderer_guard_test.marker";
    std::remove(path.c_str());
    RendererGuard owner(path);
    CHECK(owner.arm());
    RendererGuard bystander(path);   // a Vulkan launch never armed: its disarm must not delete the marker
    bystander.disarm();
    CHECK(exists(path));
    owner.disarm();
    CHECK(!exists(path));
}

TEST(an_unwritable_marker_path_runs_unguarded) {
    RendererGuard g("/nonexistent-dir-ngb/marker");
    CHECK(!g.arm() && !g.armed());
    g.disarm();
    CHECK(!g.previous_launch_crashed());
}
