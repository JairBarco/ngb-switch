// SPDX-License-Identifier: GPL-3.0-or-later
// Rules from the Vulkan specification (https://registry.khronos.org/vulkan/specs/latest/html/vkspec.html):
// dynamic rendering and synchronization2 are core in 1.3 (still gated by their feature bits) and otherwise come from
// VK_KHR_dynamic_rendering / VK_KHR_synchronization2; push descriptors are core in 1.4, otherwise VK_KHR_push_descriptor;
// anisotropy is the samplerAnisotropy feature with maxSamplerAnisotropy as the limit (the renderer plan wants 16x).
#include "vk_caps.hpp"

#include <algorithm>
#include <cstdio>

namespace ngb::present {

static bool has_ext(const VkDeviceInfo& d, const char* name) {
    return std::find(d.extensions.begin(), d.extensions.end(), name) != d.extensions.end();
}

static std::string ver_str(std::uint32_t core) {
    char b[16];
    std::snprintf(b, sizeof b, "core %u.%u", (core >> 22) & 0x7f, (core >> 12) & 0x3ff);
    return b;
}

// A feature that is core from `core` on and otherwise needs `ext`; in both cases the feature bit must be set.
static CapResult gated(const char* name, const VkDeviceInfo& d, std::uint32_t core, const char* ext, bool bit) {
    CapResult r; r.name = name;
    if (d.api_version >= core) r.source = CapSource::Core;
    else if (has_ext(d, ext)) r.source = CapSource::Extension;
    if (r.source == CapSource::Missing) {
        r.detail = std::string("needs ") + ver_str(core) + " or " + ext;
        return r;
    }
    r.ok = bit;
    r.detail = r.source == CapSource::Core ? ver_str(core) : std::string(ext);
    if (!bit) r.detail += ", feature bit off";
    return r;
}

VkCapsReport evaluate_vk_caps(const VkDeviceInfo& d) {
    VkCapsReport rep;
    rep.caps.push_back(gated("dynamic_rendering", d, vk_api(1, 3), "VK_KHR_dynamic_rendering", d.dynamic_rendering));
    rep.caps.push_back(gated("synchronization2", d, vk_api(1, 3), "VK_KHR_synchronization2", d.synchronization2));

    CapResult pd; pd.name = "push_descriptor";
    if (d.api_version >= vk_api(1, 4)) { pd.ok = true; pd.source = CapSource::Core; pd.detail = ver_str(vk_api(1, 4)); }
    else if (has_ext(d, "VK_KHR_push_descriptor")) { pd.ok = true; pd.source = CapSource::Extension; pd.detail = "VK_KHR_push_descriptor"; }
    else pd.detail = "needs core 1.4 or VK_KHR_push_descriptor";
    rep.caps.push_back(pd);

    CapResult an; an.name = "anisotropy";
    char b[96];
    if (d.sampler_anisotropy) {
        an.source = CapSource::Core;
        an.ok = d.max_sampler_anisotropy >= 1.0f;
        std::snprintf(b, sizeof b, "max %gx%s", static_cast<double>(d.max_sampler_anisotropy),
                      d.max_sampler_anisotropy < 16.0f ? ", below the 16x the settings offer" : "");
        an.detail = b;
    } else {
        an.detail = "samplerAnisotropy feature off";
    }
    rep.caps.push_back(an);

    rep.all_ok = true;
    for (const CapResult& c : rep.caps) rep.all_ok = rep.all_ok && c.ok;
    return rep;
}

std::string format_vk_caps(const VkCapsReport& r) {
    std::string out;
    for (const CapResult& c : r.caps) {
        out += "VK_CAP ";
        out += c.name;
        out += c.ok ? "=ok (" : "=missing (";
        out += c.detail;
        out += ")\n";
    }
    out += r.all_ok ? "VK_CAPS all_ok=1\n" : "VK_CAPS all_ok=0\n";
    return out;
}

std::string summarize_vk_caps(const VkCapsReport& r) {
    std::string out;
    for (const CapResult& c : r.caps) {
        out += c.name;
        out += c.ok ? "=ok " : "=missing ";
    }
    out += r.all_ok ? "all_ok=1" : "all_ok=0";
    return out;
}

std::string summarize_vk_features(const VkDeviceInfo& d) {
    auto has = [&](const char* e) {
        for (const std::string& x : d.extensions) if (x == e) return true;
        return false;
    };
    auto b = [](bool v) { return v ? "1" : "0"; };
    std::string out = std::string("eds1=") + b(d.eds1) + " eds2=" + b(d.eds2) + " eds2_logic_op=" + b(d.eds2_logic_op) +
                      " eds2_patch_control=" + b(d.eds2_patch_control) + " eds3=" + b(!d.eds3_features.empty());
    out += " eds3_bits=";
    if (d.eds3_features.empty()) out += "none";
    for (size_t i = 0; i < d.eds3_features.size(); ++i) out += (i ? "," : "") + d.eds3_features[i];
    out += std::string(" shader_object=") + b(d.shader_object) + " graphics_pipeline_library=" + b(d.graphics_pipeline_library) +
           " push_descriptor=" + b(has("VK_KHR_push_descriptor")) + " dynamic_rendering=" + b(d.dynamic_rendering) +
           " timeline_semaphore=" + b(d.timeline_semaphore) + " exts_total=" + std::to_string(d.extensions.size());
    out += " ext_eds=";
    out += has("VK_EXT_extended_dynamic_state") ? "1" : "0";
    out += has("VK_EXT_extended_dynamic_state2") ? "1" : "0";
    out += has("VK_EXT_extended_dynamic_state3") ? "1" : "0";
    return out;
}

}  // namespace ngb::present
