// SPDX-License-Identifier: GPL-3.0-or-later
// The crash-loop guard for an experimental renderer (src/platform/renderer_guard.hpp).
#define NGB_TEST_NAME "platform_renderer_guard"
#include "check.hpp"

#include <cstdio>
#include <string>
#include <unistd.h>

#include "../../src/platform/renderer_guard.hpp"

using ngb::platform::RendererGuard;
using ngb::platform::RendererDecision;
using ngb::platform::decide_renderer;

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

// decide_renderer: the guard covers deko3d however it was asked for, and an env override cannot cause a crash loop.
TEST(decide_renderer_default_is_vulkan_and_unguarded) {
    const RendererDecision d = decide_renderer(nullptr, false, false);
    CHECK(!d.deko3d && !d.guarded && !d.fell_back && !d.consume_marker);
    CHECK(!decide_renderer("", false, false).deko3d);
    const RendererDecision v = decide_renderer("vulkan", true, false);   // the env wins over the setting
    CHECK(!v.deko3d && !v.guarded && !v.fell_back);
}

TEST(decide_renderer_deko3d_from_the_setting_or_the_env_is_guarded) {
    const RendererDecision s = decide_renderer(nullptr, true, false);
    CHECK(s.deko3d && s.guarded && !s.fell_back);
    const RendererDecision e = decide_renderer("deko3d", false, false);
    CHECK(e.deko3d && e.guarded && !e.fell_back);   // the env asks: the same marker protects the boot
}

TEST(decide_renderer_after_a_crash_goes_back_to_vulkan_for_setting_and_env) {
    const RendererDecision s = decide_renderer(nullptr, true, true);   // setting asked, last launch ended early
    CHECK(!s.deko3d && !s.guarded && s.fell_back && !s.env_ignored && s.consume_marker);   // consumed: the settings are rewritten
    const RendererDecision e = decide_renderer("deko3d", false, true);   // env asked
    CHECK(!e.deko3d && !e.guarded && e.fell_back && e.env_ignored);
    CHECK(!e.consume_marker);   // kept: the next boot ignores the env again instead of crashing on alternate boots
    const RendererDecision both = decide_renderer("deko3d", true, true);
    CHECK(both.fell_back && both.env_ignored && !both.consume_marker && !both.deko3d);
}

TEST(decide_renderer_a_stale_marker_is_cleaned_when_deko3d_is_no_longer_wanted) {
    const RendererDecision a = decide_renderer("vulkan", true, true);
    CHECK(!a.deko3d && !a.fell_back && a.consume_marker);
    const RendererDecision b = decide_renderer(nullptr, false, true);
    CHECK(!b.deko3d && !b.fell_back && b.consume_marker);
}

TEST(marker_present_does_not_consume_it) {
    const std::string path = "renderer_guard_test.marker";
    std::remove(path.c_str());
    RendererGuard g(path);
    CHECK(!g.marker_present());
    CHECK(g.arm() && g.marker_present() && g.marker_present() && exists(path));
    RendererGuard next(path);
    CHECK(next.marker_present() && next.previous_launch_crashed() && !next.marker_present());
}
