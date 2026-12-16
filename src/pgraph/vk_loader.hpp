// SPDX-License-Identifier: GPL-3.0-or-later
// Host only: finds the Khronos Vulkan loader at run time (dlopen), so nothing links against Vulkan at build time and
// nothing is vendored. macOS: Homebrew's vulkan-loader (with molten-vk as the driver); Linux: libvulkan.so.1.
#pragma once
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>

namespace ngb::pgraph {

inline PFN_vkGetInstanceProcAddr load_vulkan_loader() {
    static const char* const names[] = {"libvulkan.1.dylib", "/opt/homebrew/lib/libvulkan.1.dylib",
                                        "/usr/local/lib/libvulkan.1.dylib", "libvulkan.so.1", "libvulkan.so"};
    for (const char* n : names)
        if (void* h = dlopen(n, RTLD_NOW | RTLD_LOCAL))
            if (void* f = dlsym(h, "vkGetInstanceProcAddr")) return reinterpret_cast<PFN_vkGetInstanceProcAddr>(f);
    return nullptr;
}

}  // namespace ngb::pgraph
