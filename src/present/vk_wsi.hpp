// SPDX-License-Identifier: GPL-3.0-or-later
// Swapchain policy for the Vulkan presenter backend (ADR 0024 follow-up): which surface format, extent and image count
// to ask for, and what to do with each vkAcquireNextImageKHR / vkQueuePresentKHR result. Portable and free of Vulkan
// headers, like vk_caps.*, so the host tests cover it; the Switch backend (src/switch/present_vk) static_asserts that
// the numeric constants below equal the ones in <vulkan/vulkan_core.h>.
#pragma once
#include <cstdint>
#include <vector>

#include "presenter.hpp"

namespace ngb::present::vkwsi {

// VkResult values used here (Vulkan specification, "Return Codes").
constexpr std::int32_t kSuccess = 0;
constexpr std::int32_t kNotReady = 1;
constexpr std::int32_t kTimeout = 2;
constexpr std::int32_t kSuboptimal = 1000001003;      // VK_SUBOPTIMAL_KHR
constexpr std::int32_t kOutOfDate = -1000001004;      // VK_ERROR_OUT_OF_DATE_KHR
constexpr std::int32_t kSurfaceLost = -1000000000;    // VK_ERROR_SURFACE_LOST_KHR
constexpr std::int32_t kDeviceLost = -4;              // VK_ERROR_DEVICE_LOST

// VkFormat / VkColorSpaceKHR values.
constexpr std::int32_t kFormatR8G8B8A8Unorm = 37;
constexpr std::int32_t kFormatR8G8B8A8Srgb = 43;
constexpr std::int32_t kFormatB8G8R8A8Unorm = 44;
constexpr std::int32_t kColorSpaceSrgbNonlinear = 0;

struct SurfaceFormat {
    std::int32_t format = 0;
    std::int32_t color_space = 0;
};

// Index of the format to use, or -1. The presenter's frames are RGBA8 bytes that are already sRGB-encoded (the overlay
// rasteriser writes display values), so only R8G8B8A8_UNORM with the sRGB colour space is accepted: an _SRGB format would
// encode them twice and a BGRA format would need a swizzle on upload. NXVK offers R8G8B8A8_UNORM and _SRGB.
int pick_surface_format(const std::vector<SurfaceFormat>& formats);

struct SurfaceLimits {
    Extent current{-1, -1};      // currentExtent; -1 (0xFFFFFFFF in Vulkan) when the surface lets the swapchain decide
    Extent min_extent{1, 1};
    Extent max_extent{16384, 16384};
    std::uint32_t min_images = 0;
    std::uint32_t max_images = 0;   // 0: no limit
};

// The presenter owns the size (1280x720 handheld, 1920x1080 docked): ask for `want` clamped to the surface limits. On
// NXVK currentExtent is the NWindow's size, which the backend sets to `want` before the first swapchain and which
// vkCreateSwapchainKHR(oldSwapchain) sets on a recreation, so the two agree.
Extent swapchain_extent(Extent want, const SurfaceLimits& lim);

// Three images (one on screen, one queued, one being drawn) clamped to the surface limits. NXVK reports exactly 3.
std::uint32_t swapchain_image_count(const SurfaceLimits& lim);

enum class Step : std::uint8_t {
    Continue,        // use the image / the present went through
    Recreate,        // recreate the swapchain at the presenter's extent; the frame is dropped (acquire) or done (present)
    Skip,            // drop this frame, keep the swapchain (timeouts)
    Fail,            // device or surface lost: the backend is unusable
};

// vkAcquireNextImageKHR: SUBOPTIMAL still returns a usable image, so present it and let the present result decide.
Step after_acquire(std::int32_t vk_result);
// vkQueuePresentKHR: SUBOPTIMAL and OUT_OF_DATE both ask for a new swapchain at the next frame.
Step after_present(std::int32_t vk_result);

const char* step_name(Step s);

// Bytes of one RGBA8 frame of `e` (staging buffer size for the upload path).
std::uint64_t frame_bytes(Extent e);

}  // namespace ngb::present::vkwsi
