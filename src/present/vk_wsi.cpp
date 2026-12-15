// SPDX-License-Identifier: GPL-3.0-or-later
// Result handling follows the Vulkan specification's WSI chapter (https://registry.khronos.org/vulkan/specs/latest/html/
// vkspec.html#vkAcquireNextImageKHR, #vkQueuePresentKHR): SUBOPTIMAL is a success code, OUT_OF_DATE means the swapchain
// can no longer present and must be recreated, TIMEOUT / NOT_READY mean no image was acquired.
#include "vk_wsi.hpp"

#include <algorithm>

namespace ngb::present::vkwsi {

int pick_surface_format(const std::vector<SurfaceFormat>& formats) {
    for (std::size_t i = 0; i < formats.size(); ++i)
        if (formats[i].format == kFormatR8G8B8A8Unorm && formats[i].color_space == kColorSpaceSrgbNonlinear)
            return static_cast<int>(i);
    return -1;
}

Extent swapchain_extent(Extent want, const SurfaceLimits& lim) {
    Extent e = want;
    e.w = std::max(lim.min_extent.w, std::min(lim.max_extent.w, e.w));
    e.h = std::max(lim.min_extent.h, std::min(lim.max_extent.h, e.h));
    return e;
}

std::uint32_t swapchain_image_count(const SurfaceLimits& lim) {
    std::uint32_t n = std::max<std::uint32_t>(3, lim.min_images);
    if (lim.max_images != 0) n = std::min(n, lim.max_images);
    return n;
}

Step after_acquire(std::int32_t r) {
    switch (r) {
    case kSuccess:
    case kSuboptimal: return Step::Continue;
    case kOutOfDate: return Step::Recreate;
    case kTimeout:
    case kNotReady: return Step::Skip;
    default: return Step::Fail;
    }
}

Step after_present(std::int32_t r) {
    switch (r) {
    case kSuccess: return Step::Continue;
    case kSuboptimal:
    case kOutOfDate: return Step::Recreate;
    default: return Step::Fail;
    }
}

const char* step_name(Step s) {
    switch (s) {
    case Step::Continue: return "continue";
    case Step::Recreate: return "recreate";
    case Step::Skip: return "skip";
    case Step::Fail: return "fail";
    }
    return "?";
}

std::uint64_t frame_bytes(Extent e) {
    if (e.w <= 0 || e.h <= 0) return 0;
    return static_cast<std::uint64_t>(e.w) * static_cast<std::uint64_t>(e.h) * 4u;
}

}  // namespace ngb::present::vkwsi
