// SPDX-License-Identifier: GPL-3.0-or-later
// Vulkan presenter backend on NXVK. Written from the Vulkan specification and NXVK's own documentation and WSI
// (https://github.com/PalindromicBreadLoaf/nxvk at c3abea1e: switch/README.md "Calling", src/vulkan/wsi/wsi_switch.c);
// no NXVK code is copied. Compiled by ./Makefile only with NGB_VULKAN=1.
#include "vk_backend.hpp"

#include <stdlib.h>
#include <string.h>

#include "vk_wsi.hpp"

// NXVK has no loader on Horizon: the ICD is linked in (nxvk.pc forces this symbol with -u) and is the only entry point.
extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char* name);

namespace ngb::sw {

namespace wsi = present::vkwsi;

// vk_wsi.hpp mirrors these so the policy can be host-tested without Vulkan headers.
static_assert(wsi::kSuccess == VK_SUCCESS && wsi::kNotReady == VK_NOT_READY && wsi::kTimeout == VK_TIMEOUT, "VkResult");
static_assert(wsi::kSuboptimal == VK_SUBOPTIMAL_KHR && wsi::kOutOfDate == VK_ERROR_OUT_OF_DATE_KHR, "VkResult");
static_assert(wsi::kSurfaceLost == VK_ERROR_SURFACE_LOST_KHR && wsi::kDeviceLost == VK_ERROR_DEVICE_LOST, "VkResult");
static_assert(wsi::kFormatR8G8B8A8Unorm == VK_FORMAT_R8G8B8A8_UNORM && wsi::kFormatR8G8B8A8Srgb == VK_FORMAT_R8G8B8A8_SRGB,
              "VkFormat");
static_assert(wsi::kFormatB8G8R8A8Unorm == VK_FORMAT_B8G8R8A8_UNORM, "VkFormat");
static_assert(wsi::kColorSpaceSrgbNonlinear == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, "VkColorSpaceKHR");

namespace {

constexpr std::uint64_t kWaitNs = 1000000000ull;   // 1 s: a fence or acquire this late means a hung GPU or compositor

const VkImageSubresourceRange kColorRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

std::uint32_t pick_memory_type(const VkPhysicalDeviceMemoryProperties& mp, std::uint32_t bits, VkMemoryPropertyFlags want) {
    for (std::uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

}  // namespace

bool VkBackend::fail(const char* step, VkResult r) {
    fail_step_ = step;
    rc_ = r;
    return false;
}

bool VkBackend::create_instance() {
    // NVK refuses non-conformant hardware (the Tegra X1 is one) unless this is set; NXVK's README sets it in every app.
    setenv("NVK_I_WANT_A_BROKEN_VULKAN_DRIVER", "1", 0);
    auto CreateInstance =
        reinterpret_cast<PFN_vkCreateInstance>(vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!CreateInstance) return fail("no-vkCreateInstance", VK_ERROR_INITIALIZATION_FAILED);
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "ngb-switch";
    app.applicationVersion = 1;
    app.pEngineName = "ngb-switch";
    app.engineVersion = 1;
    app.apiVersion = VK_API_VERSION_1_3;
    const char* exts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_NN_VI_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = 2;
    ici.ppEnabledExtensionNames = exts;
    const VkResult r = CreateInstance(&ici, nullptr, &inst_);
    if (r != VK_SUCCESS) {
        inst_ = VK_NULL_HANDLE;
        return fail("vkCreateInstance", r);
    }
    return true;
}

bool VkBackend::load_instance_fns() {
#define NGB_VK_LOAD(fn)                                                                                   \
    vk_.fn = reinterpret_cast<PFN_vk##fn>(vk_icdGetInstanceProcAddr(inst_, "vk" #fn));                  \
    if (!vk_.fn) return fail("missing-vk" #fn, VK_ERROR_INITIALIZATION_FAILED);
    NGB_VK_INSTANCE_FNS(NGB_VK_LOAD)
#undef NGB_VK_LOAD
    return true;
}

bool VkBackend::load_device_fns() {
#define NGB_VK_LOAD(fn)                                                                                   \
    vk_.fn = reinterpret_cast<PFN_vk##fn>(vk_.GetDeviceProcAddr(dev_, "vk" #fn));                         \
    if (!vk_.fn) return fail("missing-vk" #fn, VK_ERROR_INITIALIZATION_FAILED);
    NGB_VK_DEVICE_FNS(NGB_VK_LOAD)
#undef NGB_VK_LOAD
    return true;
}

bool VkBackend::pick_physical_device() {
    std::uint32_t n = 1;
    VkResult r = vk_.EnumeratePhysicalDevices(inst_, &n, &phys_);   // the Switch has one GPU
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0 || phys_ == VK_NULL_HANDLE)
        return fail("vkEnumeratePhysicalDevices", r != VK_SUCCESS ? r : VK_ERROR_INITIALIZATION_FAILED);

    VkPhysicalDeviceProperties props;
    vk_.GetPhysicalDeviceProperties(phys_, &props);
    vk_.GetPhysicalDeviceMemoryProperties(phys_, &memp_);
    info_ = present::VkDeviceInfo{};
    info_.device_name = props.deviceName;
    info_.api_version = props.apiVersion;
    info_.max_sampler_anisotropy = props.limits.maxSamplerAnisotropy;

    std::uint32_t next = 0;
    vk_.EnumerateDeviceExtensionProperties(phys_, nullptr, &next, nullptr);
    if (next) {
        VkExtensionProperties* exts = static_cast<VkExtensionProperties*>(calloc(next, sizeof(VkExtensionProperties)));
        if (!exts) return fail("out-of-memory", VK_ERROR_OUT_OF_HOST_MEMORY);
        vk_.EnumerateDeviceExtensionProperties(phys_, nullptr, &next, exts);
        info_.extensions.reserve(next);
        for (std::uint32_t i = 0; i < next; ++i) info_.extensions.emplace_back(exts[i].extensionName);
        free(exts);
    }

    // Feature bits the capability probe evaluates: through the 1.3 struct when the device is 1.3, else the KHR structs.
    const bool core13 = props.apiVersion >= VK_API_VERSION_1_3;
    VkPhysicalDeviceVulkan13Features f13{};
    f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceDynamicRenderingFeaturesKHR fdr{};
    fdr.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR;
    VkPhysicalDeviceSynchronization2FeaturesKHR fs2{};
    fs2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR;
    fs2.pNext = &fdr;
    VkPhysicalDeviceFeatures2 f2{};
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = core13 ? static_cast<void*>(&f13) : static_cast<void*>(&fs2);
    vk_.GetPhysicalDeviceFeatures2(phys_, &f2);
    // R7 probe: extended dynamic state 1/2/3, shader object, pipeline library, timeline semaphores. A feature struct is
    // chained only when its extension is listed (an unknown struct in the chain is invalid), and the probe is its own
    // query so the one above is unchanged.
    auto listed = [&](const char* e) {
        for (const std::string& x : info_.extensions) if (x == e) return true;
        return false;
    };
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT e1{};
    e1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT;
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT e2{};
    e2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT;
#if VK_HEADER_VERSION >= 246
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT e3{};
    e3.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT;
    VkPhysicalDeviceShaderObjectFeaturesEXT so{};
    so.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT;
#endif
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl{};
    gpl.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT;
    VkPhysicalDeviceTimelineSemaphoreFeatures ts{};
    ts.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
    VkPhysicalDeviceFeatures2 p2{};
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    void** tail = &p2.pNext;
    auto chain = [&](bool on, auto& st) {
        if (!on) return;
        *tail = &st;
        tail = &st.pNext;
    };
    const bool has_e1 = listed("VK_EXT_extended_dynamic_state"), has_e2 = listed("VK_EXT_extended_dynamic_state2"),
               has_e3 = listed("VK_EXT_extended_dynamic_state3"), has_so = listed("VK_EXT_shader_object"),
               has_gpl = listed("VK_EXT_graphics_pipeline_library"),
               has_ts = core13 || listed("VK_KHR_timeline_semaphore");
    (void)has_e3;
    (void)has_so;
    chain(has_e1, e1);
    chain(has_e2, e2);
#if VK_HEADER_VERSION >= 246
    chain(has_e3, e3);
    chain(has_so, so);
#endif
    chain(has_gpl, gpl);
    chain(has_ts, ts);
    if (p2.pNext) vk_.GetPhysicalDeviceFeatures2(phys_, &p2);
    info_.eds1 = has_e1 && e1.extendedDynamicState;
    info_.eds2 = has_e2 && e2.extendedDynamicState2;
    info_.eds2_logic_op = has_e2 && e2.extendedDynamicState2LogicOp;
    info_.eds2_patch_control = has_e2 && e2.extendedDynamicState2PatchControlPoints;
#if VK_HEADER_VERSION >= 246
    info_.shader_object = has_so && so.shaderObject;
#endif
    info_.graphics_pipeline_library = has_gpl && gpl.graphicsPipelineLibrary;
    info_.timeline_semaphore = has_ts && ts.timelineSemaphore;
#if VK_HEADER_VERSION >= 246
    if (has_e3) {
#define NGB_EDS3(b) if (e3.extendedDynamicState3##b) info_.eds3_features.emplace_back(#b);
        NGB_EDS3(TessellationDomainOrigin) NGB_EDS3(DepthClampEnable) NGB_EDS3(PolygonMode)
        NGB_EDS3(RasterizationSamples) NGB_EDS3(SampleMask) NGB_EDS3(AlphaToCoverageEnable) NGB_EDS3(AlphaToOneEnable)
        NGB_EDS3(LogicOpEnable) NGB_EDS3(ColorBlendEnable) NGB_EDS3(ColorBlendEquation) NGB_EDS3(ColorWriteMask)
        NGB_EDS3(RasterizationStream) NGB_EDS3(ConservativeRasterizationMode) NGB_EDS3(DepthClipEnable)
        NGB_EDS3(SampleLocationsEnable) NGB_EDS3(ColorBlendAdvanced) NGB_EDS3(ProvokingVertexMode)
        NGB_EDS3(LineRasterizationMode) NGB_EDS3(LineStippleEnable) NGB_EDS3(DepthClipNegativeOneToOne)
#undef NGB_EDS3
    }
#endif
    info_.dynamic_rendering = core13 ? f13.dynamicRendering : fdr.dynamicRendering;
    info_.synchronization2 = core13 ? f13.synchronization2 : fs2.synchronization2;
    info_.sampler_anisotropy = f2.features.samplerAnisotropy;
    info_.texture_compression_bc = f2.features.textureCompressionBC;
    return true;
}

bool VkBackend::create_surface() {
    NWindow* win = nwindowGetDefault();
    if (!win) return fail("no-default-nwindow", VK_ERROR_INITIALIZATION_FAILED);
    // The window reports 1280x720 until told otherwise, and NXVK sizes the first swapchain's buffers from the create
    // info while checking acquires against the window's size: set it now, while no buffers are registered (libnx
    // native_window.h). Recreations set it inside vkCreateSwapchainKHR(oldSwapchain).
    if (R_FAILED(nwindowSetDimensions(win, static_cast<u32>(ext_.w), static_cast<u32>(ext_.h))))
        return fail("nwindowSetDimensions", VK_ERROR_INITIALIZATION_FAILED);
    VkViSurfaceCreateInfoNN sci{};
    sci.sType = VK_STRUCTURE_TYPE_VI_SURFACE_CREATE_INFO_NN;
    sci.window = win;
    const VkResult r = vk_.CreateViSurfaceNN(inst_, &sci, nullptr, &surface_);
    if (r != VK_SUCCESS) {
        surface_ = VK_NULL_HANDLE;
        return fail("vkCreateViSurfaceNN", r);
    }
    return true;
}

bool VkBackend::create_device() {
    std::uint32_t nq = 0;
    vk_.GetPhysicalDeviceQueueFamilyProperties(phys_, &nq, nullptr);
    VkQueueFamilyProperties qf[8];
    if (nq > 8) nq = 8;
    vk_.GetPhysicalDeviceQueueFamilyProperties(phys_, &nq, qf);
    qfi_ = UINT32_MAX;
    for (std::uint32_t i = 0; i < nq && qfi_ == UINT32_MAX; ++i) {
        VkBool32 present = VK_FALSE;
        vk_.GetPhysicalDeviceSurfaceSupportKHR(phys_, i, surface_, &present);
        if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) qfi_ = i;
    }
    if (qfi_ == UINT32_MAX) return fail("no-graphics-present-queue", VK_ERROR_FEATURE_NOT_PRESENT);

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = qfi_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    // NGB_PGRAPH_DYNSTATE=1 (off by default): VK_EXT_extended_dynamic_state with its feature, for the shared renderer
    // (pipeline variants cut: cull/depth/stencil state per draw). Only when the boot probe saw the feature.
    const char* dyn_env = std::getenv("NGB_PGRAPH_DYNSTATE");
    eds1_enabled_ = info_.eds1 && dyn_env && dyn_env[0] == '1';
    const char* exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, "VK_EXT_extended_dynamic_state"};
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds_f{};
    eds_f.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT;
    eds_f.extendedDynamicState = VK_TRUE;
    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = eds1_enabled_ ? 2 : 1;
    dci.ppEnabledExtensionNames = exts;
    if (eds1_enabled_) dci.pNext = &eds_f;
    // Anisotropic filtering for the renderer on this device (F2), when the GPU offers it (pick_physical_device()).
    VkPhysicalDeviceFeatures feats{};
    feats.samplerAnisotropy = info_.sampler_anisotropy ? VK_TRUE : VK_FALSE;
    // DXT sampled as BC1-3 by the renderer on this device (MEM-7). rc4 never enabled it here, so the shared-device
    // renderer saw texture_bc=false and decoded every DXT texture to RGBA8 on the CPU (tex_bc=0 in RENDERER_STATS).
    // NGB_PGRAPH_BC=0 keeps it off (A/B and fallback).
    const char* bc_env = std::getenv("NGB_PGRAPH_BC");
    bc_enabled_ = info_.texture_compression_bc && !(bc_env && bc_env[0] == '0');
    feats.textureCompressionBC = bc_enabled_ ? VK_TRUE : VK_FALSE;
    dci.pEnabledFeatures = &feats;
    const VkResult r = vk_.CreateDevice(phys_, &dci, nullptr, &dev_);
    if (r != VK_SUCCESS) {
        dev_ = VK_NULL_HANDLE;
        return fail("vkCreateDevice", r);
    }
    if (!load_device_fns()) return false;
    dev_fns_ = true;
    vk_.GetDeviceQueue(dev_, qfi_, 0, &queue_);
    return true;
}

bool VkBackend::create_frame_objects() {
    VkCommandPoolCreateInfo cpi{};
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = qfi_;
    VkResult r = vk_.CreateCommandPool(dev_, &cpi, nullptr, &pool_);
    if (r != VK_SUCCESS) {
        pool_ = VK_NULL_HANDLE;
        return fail("vkCreateCommandPool", r);
    }
    for (Slot& s : slots_) {
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = pool_;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if ((r = vk_.AllocateCommandBuffers(dev_, &ai, &s.cmd)) != VK_SUCCESS) return fail("vkAllocateCommandBuffers", r);
        VkFenceCreateInfo fi{};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if ((r = vk_.CreateFence(dev_, &fi, nullptr, &s.fence)) != VK_SUCCESS) return fail("vkCreateFence", r);
        VkSemaphoreCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if ((r = vk_.CreateSemaphore(dev_, &si, nullptr, &s.acquired)) != VK_SUCCESS) return fail("vkCreateSemaphore", r);
    }
    return true;
}

void VkBackend::free_staging(Slot& s) {
    if (s.staging_map) vk_.UnmapMemory(dev_, s.staging_mem);
    if (s.staging) vk_.DestroyBuffer(dev_, s.staging, nullptr);
    if (s.staging_mem) vk_.FreeMemory(dev_, s.staging_mem, nullptr);
    s.staging_map = nullptr;
    s.staging = VK_NULL_HANDLE;
    s.staging_mem = VK_NULL_HANDLE;
    s.staging_size = 0;
}

void VkBackend::destroy_frame_objects() {
    for (Slot& s : slots_) {
        free_staging(s);
        if (s.fence) vk_.DestroyFence(dev_, s.fence, nullptr);
        if (s.acquired) vk_.DestroySemaphore(dev_, s.acquired, nullptr);
        s = Slot{};
    }
    if (pool_) vk_.DestroyCommandPool(dev_, pool_, nullptr);   // frees the command buffers
    pool_ = VK_NULL_HANDLE;
}

// Host-visible staging for one RGBA8 frame; grown when docked needs more. Called after the slot's fence wait, so the
// previous buffer is no longer read by the GPU.
bool VkBackend::ensure_staging(Slot& s, VkDeviceSize bytes) {
    if (s.staging && s.staging_size >= bytes) return true;
    free_staging(s);
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult r = vk_.CreateBuffer(dev_, &bi, nullptr, &s.staging);
    if (r != VK_SUCCESS) {
        s.staging = VK_NULL_HANDLE;
        return fail("vkCreateBuffer", r);
    }
    VkMemoryRequirements req;
    vk_.GetBufferMemoryRequirements(dev_, s.staging, &req);
    std::uint32_t type = pick_memory_type(memp_, req.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    s.staging_coherent = type != UINT32_MAX;
    if (type == UINT32_MAX) type = pick_memory_type(memp_, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (type == UINT32_MAX) {
        free_staging(s);
        return fail("no-host-visible-memory", VK_ERROR_FEATURE_NOT_PRESENT);
    }
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    if ((r = vk_.AllocateMemory(dev_, &ai, nullptr, &s.staging_mem)) != VK_SUCCESS) {
        s.staging_mem = VK_NULL_HANDLE;
        free_staging(s);
        return fail("vkAllocateMemory", r);
    }
    if ((r = vk_.BindBufferMemory(dev_, s.staging, s.staging_mem, 0)) != VK_SUCCESS ||
        (r = vk_.MapMemory(dev_, s.staging_mem, 0, VK_WHOLE_SIZE, 0, &s.staging_map)) != VK_SUCCESS) {
        s.staging_map = nullptr;
        free_staging(s);
        return fail("staging-bind-map", r);
    }
    s.staging_size = bytes;
    return true;
}

bool VkBackend::create_swapchain(present::Extent e) {
    VkSurfaceCapabilitiesKHR caps;
    VkResult r = vk_.GetPhysicalDeviceSurfaceCapabilitiesKHR(phys_, surface_, &caps);
    if (r != VK_SUCCESS) return fail("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", r);
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return fail("swapchain-no-transfer-dst", VK_ERROR_FEATURE_NOT_PRESENT);

    std::uint32_t nf = 0;
    vk_.GetPhysicalDeviceSurfaceFormatsKHR(phys_, surface_, &nf, nullptr);
    VkSurfaceFormatKHR fmts[16];
    if (nf > 16) nf = 16;
    vk_.GetPhysicalDeviceSurfaceFormatsKHR(phys_, surface_, &nf, fmts);
    std::vector<wsi::SurfaceFormat> cand;
    for (std::uint32_t i = 0; i < nf; ++i) cand.push_back({fmts[i].format, fmts[i].colorSpace});
    const int fi = wsi::pick_surface_format(cand);
    if (fi < 0) return fail("no-rgba8-unorm-surface-format", VK_ERROR_FORMAT_NOT_SUPPORTED);
    format_ = fmts[fi].format;
    color_space_ = fmts[fi].colorSpace;

    wsi::SurfaceLimits lim;
    const bool any = caps.currentExtent.width == 0xFFFFFFFFu;
    lim.current = any ? present::Extent{-1, -1}
                      : present::Extent{static_cast<int>(caps.currentExtent.width),
                                        static_cast<int>(caps.currentExtent.height)};
    lim.min_extent = {static_cast<int>(caps.minImageExtent.width), static_cast<int>(caps.minImageExtent.height)};
    lim.max_extent = {static_cast<int>(caps.maxImageExtent.width), static_cast<int>(caps.maxImageExtent.height)};
    lim.min_images = caps.minImageCount;
    lim.max_images = caps.maxImageCount;
    const present::Extent ext = wsi::swapchain_extent(e, lim);
    if (ext != e) return fail("surface-extent-limits", VK_ERROR_INITIALIZATION_FAILED);   // frames are exactly e

    VkSwapchainCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = surface_;
    sci.minImageCount = wsi::swapchain_image_count(lim);
    sci.imageFormat = format_;
    sci.imageColorSpace = color_space_;
    sci.imageExtent = {static_cast<std::uint32_t>(ext.w), static_cast<std::uint32_t>(ext.h)};
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;   // always available; IMMEDIATE is a frame-pacing setting for later
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = swapchain_;
    VkSwapchainKHR fresh = VK_NULL_HANDLE;
    r = vk_.CreateSwapchainKHR(dev_, &sci, nullptr, &fresh);
    // The old swapchain is retired either way (spec: oldSwapchain is retired even when creation fails); the caller has
    // waited for the device to be idle, so it and its per-image semaphores can go now.
    destroy_swapchain();
    if (r != VK_SUCCESS) return fail("vkCreateSwapchainKHR", r);
    swapchain_ = fresh;

    std::uint32_t n = kMaxImages;
    r = vk_.GetSwapchainImagesKHR(dev_, swapchain_, &n, images_);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n == 0) return fail("vkGetSwapchainImagesKHR", r);
    image_count_ = n;
    for (std::uint32_t i = 0; i < n; ++i) {
        VkSemaphoreCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if ((r = vk_.CreateSemaphore(dev_, &si, nullptr, &rendered_[i])) != VK_SUCCESS)
            return fail("vkCreateSemaphore", r);
    }
    apply_swap_interval();   // NXVK reset it to 1 (FIFO) in vkCreateSwapchainKHR
    return true;
}

bool VkBackend::apply_swap_interval() {
    NWindow* win = nwindowGetDefault();
    return win && R_SUCCEEDED(nwindowSetSwapInterval(win, static_cast<u32>(interval_)));
}

bool VkBackend::set_swap_interval(int n) {
    interval_ = n < 1 ? 1 : n;
    if (!swapchain_) return true;   // applied when the swapchain is created
    return apply_swap_interval();
}

void VkBackend::destroy_swapchain() {
    for (std::uint32_t i = 0; i < kMaxImages; ++i) {
        if (rendered_[i]) vk_.DestroySemaphore(dev_, rendered_[i], nullptr);
        rendered_[i] = VK_NULL_HANDLE;
        images_[i] = VK_NULL_HANDLE;
    }
    image_count_ = 0;
    if (swapchain_) vk_.DestroySwapchainKHR(dev_, swapchain_, nullptr);   // NXVK releases the NWindow's buffers
    swapchain_ = VK_NULL_HANDLE;
}

bool VkBackend::recreate(present::Extent e) {
    {
        QueueGuard q(qlock_);
        vk_.DeviceWaitIdle(dev_);
    }
    // Acquire semaphores may be left signalled by a frame dropped after its acquire; start them fresh.
    for (Slot& s : slots_) {
        if (s.acquired) vk_.DestroySemaphore(dev_, s.acquired, nullptr);
        s.acquired = VK_NULL_HANDLE;
        VkSemaphoreCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        const VkResult r = vk_.CreateSemaphore(dev_, &si, nullptr, &s.acquired);
        if (r != VK_SUCCESS) return fail("vkCreateSemaphore", r);
    }
    recreate_pending_ = false;
    if (!create_swapchain(e)) return false;
    ext_ = e;
    ++recreations_;
    return true;
}

bool VkBackend::open(present::Extent e) {
    close();
    fail_step_ = "";
    rc_ = VK_SUCCESS;
    ext_ = e;
    if (e.w <= 0 || e.h <= 0) return fail("bad-extent", VK_ERROR_INITIALIZATION_FAILED);
    if (!create_instance() || !load_instance_fns() || !pick_physical_device() || !create_surface() ||
        !create_device() || !create_frame_objects() || !create_swapchain(e)) {
        const char* step = fail_step_;
        const VkResult r = rc_;
        close();
        fail_step_ = step;   // keep the first failure for the log
        rc_ = r;
        return false;
    }
    return true;
}

bool VkBackend::resize(present::Extent e) {
    if (!dev_ || e.w <= 0 || e.h <= 0) return fail("resize-not-open", VK_ERROR_INITIALIZATION_FAILED);
    return recreate(e);
}

// One frame: wait for the slot, acquire, record (clear or upload) with the layout transitions, submit, present.
bool VkBackend::frame(Op op, present::Color c, const present::Image* img, const present::GpuRecorder* rec) {
    dropped_ = false;
    if (!swapchain_) return fail("no-swapchain", VK_ERROR_INITIALIZATION_FAILED);
    if (recreate_pending_ && !recreate(ext_)) return false;
    Slot& s = slots_[frame_no_ % kInFlight];
    VkResult r = vk_.WaitForFences(dev_, 1, &s.fence, VK_TRUE, kWaitNs);
    if (r != VK_SUCCESS) return fail("vkWaitForFences", r);

    const VkDeviceSize bytes = wsi::frame_bytes(ext_);
    if (op == Op::Upload) {
        if (!img || img->w != ext_.w || img->h != ext_.h || img->rgba.size() != bytes)
            return fail("frame-size-mismatch", VK_ERROR_INITIALIZATION_FAILED);
        if (!ensure_staging(s, bytes)) return false;
        memcpy(s.staging_map, img->rgba.data(), bytes);
        if (!s.staging_coherent) {
            VkMappedMemoryRange mr{};
            mr.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
            mr.memory = s.staging_mem;
            mr.size = VK_WHOLE_SIZE;
            vk_.FlushMappedMemoryRanges(dev_, 1, &mr);
        }
    }

    std::uint32_t idx = 0;
    for (int attempt = 0;; ++attempt) {
        r = vk_.AcquireNextImageKHR(dev_, swapchain_, kWaitNs, s.acquired, VK_NULL_HANDLE, &idx);
        const wsi::Step st = wsi::after_acquire(r);
        if (st == wsi::Step::Continue) break;
        if (st == wsi::Step::Skip) {                                    // frame dropped, swapchain kept
            fail("acquire-timeout", r);
            dropped_ = true;
            return false;
        }
        if (st == wsi::Step::Fail || attempt > 0) return fail("vkAcquireNextImageKHR", r);
        if (!recreate(ext_)) return false;                              // OUT_OF_DATE: once, then retry
    }
    if (idx >= image_count_) return fail("acquire-bad-index", VK_ERROR_UNKNOWN);

    vk_.ResetCommandBuffer(s.cmd, 0);
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk_.BeginCommandBuffer(s.cmd, &bi);

    // The whole image is rewritten (blit, clear or upload): the old contents are discarded (UNDEFINED). The source stage is the stage the
    // acquire semaphore is waited at, which orders the transition after the presentation engine let go of the image.
    VkImageMemoryBarrier to_dst{};
    to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_dst.srcAccessMask = 0;
    to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_dst.image = images_[idx];
    to_dst.subresourceRange = kColorRange;
    vk_.CmdPipelineBarrier(s.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &to_dst);

    present::GpuTargetState st;
    st.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    st.stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    st.access = VK_ACCESS_TRANSFER_WRITE_BIT;
    if (op == Op::Gpu) {
        present::GpuTarget t;
        t.cmd = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(s.cmd));
        t.image = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(images_[idx]));
        t.format = static_cast<std::uint32_t>(format_);
        t.extent = ext_;
        t.slot = static_cast<std::uint32_t>(frame_no_ % kInFlight);
        t.generation = recreations_;
        if (!(*rec)(t, &st)) {
            // An acquired image can only be returned by presenting it: present it black (the acquire semaphore and
            // the image are consumed) and report the frame as failed.
            VkClearColorValue cv{};
            cv.float32[3] = 1.0f;
            vk_.CmdClearColorImage(s.cmd, images_[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &kColorRange);
            st.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            st.stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            st.access = VK_ACCESS_TRANSFER_WRITE_BIT;
            rec_failed_ = true;
        }
    } else if (op == Op::Clear) {
        VkClearColorValue cv{};
        cv.float32[0] = c.r / 255.0f;
        cv.float32[1] = c.g / 255.0f;
        cv.float32[2] = c.b / 255.0f;
        cv.float32[3] = 1.0f;
        vk_.CmdClearColorImage(s.cmd, images_[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &kColorRange);
    } else {
        VkBufferImageCopy region{};
        region.bufferOffset = 0;
        region.bufferRowLength = 0;   // tightly packed rows of ext_.w pixels
        region.bufferImageHeight = 0;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageOffset = {0, 0, 0};
        region.imageExtent = {static_cast<std::uint32_t>(ext_.w), static_cast<std::uint32_t>(ext_.h), 1};
        vk_.CmdCopyBufferToImage(s.cmd, s.staging, images_[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }

    VkImageMemoryBarrier to_present = to_dst;
    to_present.srcAccessMask = st.access;
    to_present.dstAccessMask = 0;
    to_present.oldLayout = static_cast<VkImageLayout>(st.layout);
    to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vk_.CmdPipelineBarrier(s.cmd, st.stage, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1,
                           &to_present);
    if ((r = vk_.EndCommandBuffer(s.cmd)) != VK_SUCCESS) return fail("vkEndCommandBuffer", r);

    // Reset only now: an earlier failure must not leave the slot's fence unsignalled (the next wait would time out).
    vk_.ResetFences(dev_, 1, &s.fence);
    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &s.acquired;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s.cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &rendered_[idx];
    {
        QueueGuard q(qlock_);
        r = vk_.QueueSubmit(queue_, 1, &si, s.fence);
    }
    if (r != VK_SUCCESS) return fail("vkQueueSubmit", r);

    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rendered_[idx];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &idx;
    {
        QueueGuard q(qlock_);
        r = vk_.QueuePresentKHR(queue_, &pi);
    }
    ++frame_no_;
    switch (wsi::after_present(r)) {
    case wsi::Step::Continue: return true;
    case wsi::Step::Recreate:
        recreate_pending_ = true;           // next frame recreates at ext_
        dropped_ = r != VK_SUBOPTIMAL_KHR;  // SUBOPTIMAL was shown; OUT_OF_DATE was not (dropped, not failed)
        return r == VK_SUBOPTIMAL_KHR;
    default: return fail("vkQueuePresentKHR", r);
    }
}

bool VkBackend::submit(const present::Image& img) { return frame(Op::Upload, present::Color{}, &img); }

bool VkBackend::clear_present(present::Color c) { return frame(Op::Clear, c, nullptr); }

bool VkBackend::submit_gpu(const present::GpuRecorder& rec) {
    rec_failed_ = false;
    const bool ok = frame(Op::Gpu, present::Color{}, nullptr, &rec);
    // A recorder failure still presented (a black frame) but is reported as a failed GPU frame.
    if (rec_failed_) fail("gpu-recorder", VK_ERROR_UNKNOWN);
    return ok && !rec_failed_;
}

void VkBackend::drop_display() {
    if (!dev_ || !dev_fns_) return;
    {
        QueueGuard q(qlock_);
        vk_.DeviceWaitIdle(dev_);   // may report DEVICE_LOST; the objects are destroyed either way
    }
    destroy_swapchain();
    if (surface_ && vk_.DestroySurfaceKHR) vk_.DestroySurfaceKHR(inst_, surface_, nullptr);
    surface_ = VK_NULL_HANDLE;
}

void VkBackend::close() {
    if (dev_) {
        if (dev_fns_) {
            {
                QueueGuard q(qlock_);
                vk_.DeviceWaitIdle(dev_);
            }
            destroy_frame_objects();
            destroy_swapchain();
        }
        // A device whose entry points did not all resolve owns nothing yet: just destroy it.
        auto DestroyDevice = vk_.DestroyDevice ? vk_.DestroyDevice
                                               : reinterpret_cast<PFN_vkDestroyDevice>(
                                                     vk_.GetDeviceProcAddr(dev_, "vkDestroyDevice"));
        if (DestroyDevice) DestroyDevice(dev_, nullptr);
    }
    if (surface_ && vk_.DestroySurfaceKHR) vk_.DestroySurfaceKHR(inst_, surface_, nullptr);
    if (inst_) {
        auto DestroyInstance = vk_.DestroyInstance ? vk_.DestroyInstance
                                                   : reinterpret_cast<PFN_vkDestroyInstance>(
                                                         vk_icdGetInstanceProcAddr(inst_, "vkDestroyInstance"));
        if (DestroyInstance) DestroyInstance(inst_, nullptr);
    }
    dev_fns_ = false;
    dev_ = VK_NULL_HANDLE;
    queue_ = VK_NULL_HANDLE;
    surface_ = VK_NULL_HANDLE;
    inst_ = VK_NULL_HANDLE;
    phys_ = VK_NULL_HANDLE;
    qfi_ = UINT32_MAX;
    vk_ = Fns{};
    frame_no_ = 0;
    recreate_pending_ = false;
}

PFN_vkGetInstanceProcAddr VkBackend::instance_proc_addr() {
    return reinterpret_cast<PFN_vkGetInstanceProcAddr>(&vk_icdGetInstanceProcAddr);
}

}  // namespace ngb::sw
