// SPDX-License-Identifier: GPL-3.0-or-later
// Swapchain policy of the Vulkan presenter backend (src/present/vk_wsi.*) on synthetic surface descriptions, plus the
// presenter's GPU-clear path on the NullBackend. No driver, no Vulkan headers.
#define NGB_TEST_NAME "vk_wsi"
#include "../platform/check.hpp"

#include <string>

#include "../../src/present/presenter.hpp"
#include "../../src/present/vk_wsi.hpp"

using namespace ngb::present;
using namespace ngb::present::vkwsi;

TEST(format_rgba8_unorm_only) {
    // NXVK's list (src/vulkan/wsi/wsi_switch.c at c3abea1e): R8G8B8A8_UNORM, R8G8B8A8_SRGB.
    CHECK(pick_surface_format({{kFormatR8G8B8A8Unorm, kColorSpaceSrgbNonlinear}, {kFormatR8G8B8A8Srgb, 0}}) == 0);
    CHECK(pick_surface_format({{kFormatR8G8B8A8Srgb, 0}, {kFormatR8G8B8A8Unorm, 0}}) == 1);
    CHECK(pick_surface_format({{kFormatR8G8B8A8Srgb, 0}, {kFormatB8G8R8A8Unorm, 0}}) == -1);
    CHECK(pick_surface_format({{kFormatR8G8B8A8Unorm, 1000104001}}) == -1);   // not sRGB nonlinear
    CHECK(pick_surface_format({}) == -1);
}

TEST(extent_is_the_presenters_clamped) {
    SurfaceLimits lim;
    lim.current = Extent{1280, 720};   // NWindow default before the backend sets 1920x1080
    CHECK(swapchain_extent(Extent{1920, 1080}, lim) == (Extent{1920, 1080}));
    CHECK(swapchain_extent(Extent{1280, 720}, lim) == (Extent{1280, 720}));
    lim.max_extent = Extent{1600, 900};
    CHECK(swapchain_extent(Extent{1920, 1080}, lim) == (Extent{1600, 900}));
    lim.min_extent = Extent{2000, 1000};
    lim.max_extent = Extent{4096, 4096};
    CHECK(swapchain_extent(Extent{1920, 1080}, lim) == (Extent{2000, 1080}));
}

TEST(image_count_three_within_limits) {
    SurfaceLimits lim;
    lim.min_images = 3;
    lim.max_images = 3;   // NXVK
    CHECK(swapchain_image_count(lim) == 3);
    lim.min_images = 2;
    lim.max_images = 0;
    CHECK(swapchain_image_count(lim) == 3);
    lim.max_images = 2;
    CHECK(swapchain_image_count(lim) == 2);
    lim.min_images = 4;
    lim.max_images = 8;
    CHECK(swapchain_image_count(lim) == 4);
}

TEST(acquire_and_present_results) {
    CHECK(after_acquire(kSuccess) == Step::Continue);
    CHECK(after_acquire(kSuboptimal) == Step::Continue);
    CHECK(after_acquire(kOutOfDate) == Step::Recreate);
    CHECK(after_acquire(kTimeout) == Step::Skip);
    CHECK(after_acquire(kNotReady) == Step::Skip);
    CHECK(after_acquire(kSurfaceLost) == Step::Fail);
    CHECK(after_acquire(kDeviceLost) == Step::Fail);
    CHECK(after_present(kSuccess) == Step::Continue);
    CHECK(after_present(kSuboptimal) == Step::Recreate);
    CHECK(after_present(kOutOfDate) == Step::Recreate);
    CHECK(after_present(kSurfaceLost) == Step::Fail);
    CHECK(std::string(step_name(Step::Recreate)) == "recreate");
}

TEST(frame_bytes_per_mode) {
    CHECK(frame_bytes(extent_for(OutputMode::Handheld)) == 1280ull * 720 * 4);
    CHECK(frame_bytes(extent_for(OutputMode::Docked)) == 1920ull * 1080 * 4);
    CHECK(frame_bytes(Extent{0, 720}) == 0);
}

TEST(presenter_clear_uses_gpu_clear_when_backend_has_one) {
    NullBackend nb;
    nb.gpu_clear = true;
    Presenter p(nb);
    CHECK(p.open(OutputMode::Docked));
    CHECK(p.clear(Color{16, 24, 40, 7}));
    CHECK(p.stats().frames == 1);
    CHECK(p.stats().gpu_clears == 1);
    CHECK(nb.submits == 0);
    CHECK(nb.events.back() == "clear 1920x1080 rgb=101828");
    p.begin_frame(Color{});
    CHECK(!p.clear(Color{}));   // not inside a frame
    CHECK(p.end_frame());
    p.close();
    CHECK(!p.clear(Color{}));   // not when closed
}

TEST(presenter_clear_falls_back_to_a_composed_frame) {
    NullBackend nb;   // no GPU clear
    Presenter p(nb);
    CHECK(p.open(OutputMode::Handheld));
    CHECK(p.clear(Color{1, 2, 3, 0}));
    CHECK(p.stats().frames == 1);
    CHECK(p.stats().gpu_clears == 0);
    CHECK(nb.submits == 1);
    CHECK(nb.last.at(640, 360) == (Color{1, 2, 3, 255}));   // alpha forced opaque
}
