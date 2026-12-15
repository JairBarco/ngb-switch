// SPDX-License-Identifier: GPL-3.0-or-later
// Vulkan capability probe evaluation on synthetic device descriptions (no driver, no Vulkan headers).
#define NGB_TEST_NAME "vk_caps"
#include "../platform/check.hpp"

#include <string>

#include "../../src/present/vk_caps.hpp"

using namespace ngb::present;

static const CapResult* cap(const VkCapsReport& r, const std::string& n) {
    for (const CapResult& c : r.caps) if (n == c.name) return &c;
    return nullptr;
}

TEST(vulkan13_device_with_everything) {
    VkDeviceInfo d;
    d.api_version = vk_api(1, 3, 280);
    d.extensions = {"VK_KHR_swapchain", "VK_KHR_push_descriptor"};
    d.dynamic_rendering = d.synchronization2 = d.sampler_anisotropy = true;
    d.max_sampler_anisotropy = 16.0f;
    VkCapsReport r = evaluate_vk_caps(d);
    CHECK(r.all_ok);
    CHECK(r.caps.size() == 4);
    CHECK(cap(r, "dynamic_rendering")->source == CapSource::Core);
    CHECK(cap(r, "push_descriptor")->source == CapSource::Extension);
    CHECK(format_vk_caps(r) ==
          "VK_CAP dynamic_rendering=ok (core 1.3)\n"
          "VK_CAP synchronization2=ok (core 1.3)\n"
          "VK_CAP push_descriptor=ok (VK_KHR_push_descriptor)\n"
          "VK_CAP anisotropy=ok (max 16x)\n"
          "VK_CAPS all_ok=1\n");
    CHECK(summarize_vk_caps(r) == "dynamic_rendering=ok synchronization2=ok push_descriptor=ok anisotropy=ok all_ok=1");
}

TEST(vulkan12_device_needs_extensions) {
    VkDeviceInfo d;
    d.api_version = vk_api(1, 2);
    d.extensions = {"VK_KHR_dynamic_rendering", "VK_KHR_synchronization2", "VK_KHR_push_descriptor"};
    d.dynamic_rendering = d.synchronization2 = d.sampler_anisotropy = true;
    d.max_sampler_anisotropy = 16.0f;
    VkCapsReport r = evaluate_vk_caps(d);
    CHECK(r.all_ok);
    CHECK(cap(r, "dynamic_rendering")->source == CapSource::Extension);
    CHECK(cap(r, "synchronization2")->detail == "VK_KHR_synchronization2");
}

TEST(missing_extension_and_feature_bit_off) {
    VkDeviceInfo d;
    d.api_version = vk_api(1, 1);
    d.extensions = {"VK_KHR_dynamic_rendering"};
    d.dynamic_rendering = false;   // extension listed but feature not enabled
    VkCapsReport r = evaluate_vk_caps(d);
    CHECK(!r.all_ok);
    CHECK(!cap(r, "dynamic_rendering")->ok);
    CHECK(cap(r, "dynamic_rendering")->detail == "VK_KHR_dynamic_rendering, feature bit off");
    CHECK(cap(r, "synchronization2")->source == CapSource::Missing);
    CHECK(cap(r, "synchronization2")->detail == "needs core 1.3 or VK_KHR_synchronization2");
    CHECK(!cap(r, "push_descriptor")->ok);
    CHECK(!cap(r, "anisotropy")->ok);
    CHECK(format_vk_caps(r).find("VK_CAPS all_ok=0\n") != std::string::npos);
}

TEST(vulkan14_push_descriptor_core_and_low_aniso) {
    VkDeviceInfo d;
    d.api_version = vk_api(1, 4);
    d.dynamic_rendering = d.synchronization2 = d.sampler_anisotropy = true;
    d.max_sampler_anisotropy = 8.0f;
    VkCapsReport r = evaluate_vk_caps(d);
    CHECK(r.all_ok);
    CHECK(cap(r, "push_descriptor")->source == CapSource::Core);
    CHECK(cap(r, "push_descriptor")->detail == "core 1.4");
    CHECK(cap(r, "anisotropy")->detail == "max 8x, below the 16x the settings offer");
}
