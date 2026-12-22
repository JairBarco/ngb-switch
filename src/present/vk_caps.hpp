// SPDX-License-Identifier: GPL-3.0-or-later
// Vulkan capability probe, evaluation half (ROADMAP M1): decides from what a device reports whether the four features
// the renderer plan relies on are usable: dynamic rendering, synchronization2, push descriptors and sampler anisotropy.
// No Vulkan headers here on purpose: the plain devkitA64 image has no Vulkan headers (ADR 0024). The query half
// (vkEnumerateDeviceExtensionProperties, vkGetPhysicalDeviceFeatures2) lives in the NXVK backend
// (src/switch/present_vk/vk_backend.cpp) and the probe NRO (src/switch/vkprobe) and only fills VkDeviceInfo. Host tests
// feed synthetic device descriptions.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ngb::present {

// Vulkan's VK_MAKE_API_VERSION(0, major, minor, patch) packing.
constexpr std::uint32_t vk_api(std::uint32_t major, std::uint32_t minor, std::uint32_t patch = 0) {
    return (major << 22) | (minor << 12) | patch;
}

struct VkDeviceInfo {
    std::string device_name;
    std::uint32_t api_version = 0;
    std::vector<std::string> extensions;    // device extension names
    // Feature bits as returned through VkPhysicalDeviceVulkan13Features or the matching extension feature structs.
    bool dynamic_rendering = false;
    bool synchronization2 = false;
    bool sampler_anisotropy = false;        // VkPhysicalDeviceFeatures::samplerAnisotropy
    float max_sampler_anisotropy = 0.0f;    // VkPhysicalDeviceLimits::maxSamplerAnisotropy
    bool texture_compression_bc = false;    // VkPhysicalDeviceFeatures::textureCompressionBC (DXT as BC1-3, MEM-7)
    // Boot probe (R7, report only; nothing here is enabled on the device): feature bits of the structs the extension
    // list offers, "name" in eds3_features for every extendedDynamicState3* bit that is set.
    bool eds1 = false, eds2 = false, eds2_logic_op = false, eds2_patch_control = false;
    bool shader_object = false, graphics_pipeline_library = false, timeline_semaphore = false;
    std::vector<std::string> eds3_features;
};

enum class CapSource : std::uint8_t { Core, Extension, Missing };

struct CapResult {
    const char* name = "";  // "dynamic_rendering", "synchronization2", "push_descriptor", "anisotropy"
    bool ok = false;
    CapSource source = CapSource::Missing;
    std::string detail;    // e.g. "core 1.3", "VK_KHR_push_descriptor", "max 16x", "feature bit off"
};

struct VkCapsReport {
    std::vector<CapResult> caps;
    bool all_ok = false;
};

VkCapsReport evaluate_vk_caps(const VkDeviceInfo& d);
// One line for the VK_FEATURES milestone: extended dynamic state 1/2/3 (with sub-features), shader_object,
// graphics_pipeline_library, push_descriptor, dynamic_rendering, timeline_semaphore, and the extension count / names
// of interest ("eds1=1 eds2=0 ... exts=NN").
std::string summarize_vk_features(const VkDeviceInfo& d);
// One "VK_CAP <name>=<ok|missing> (<detail>)" line per capability, then "VK_CAPS all_ok=<0|1>".
std::string format_vk_caps(const VkCapsReport& r);
// The same on one line for a milestone: "dynamic_rendering=ok synchronization2=ok push_descriptor=missing ... all_ok=0".
std::string summarize_vk_caps(const VkCapsReport& r);

}  // namespace ngb::present
