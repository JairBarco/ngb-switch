// SPDX-License-Identifier: GPL-3.0-or-later
// Switch display backend on Vulkan through NXVK (Mesa NVK on Horizon, pinned at c3abea1e; ADR 0024 follow-up). NXVK is
// a static ICD with no loader: every entry point comes from vk_icdGetInstanceProcAddr / vkGetDeviceProcAddr. The surface
// is VK_NN_vi_surface over libnx's default NWindow; the swapchain has NXVK's 3 images, FIFO.
//
// Frames: clear_present() records vkCmdClearColorImage on the swapchain image (no CPU composition); submit() uploads the
// presenter's RGBA8 frame through a host-visible staging buffer with vkCmdCopyBufferToImage. Two frames in flight.
// resize() recreates the swapchain with oldSwapchain (NXVK releases the NWindow buffers and sets its new size).
//
// Built only with `make NGB_VULKAN=1` in the NXVK toolchain image (docker/). CI compiles and links it; it has not run on a
// console or an emulator yet (unverified).
#pragma once
#define VK_NO_PROTOTYPES
#include <switch.h>
#include <mutex>
#include <vulkan/vulkan.h>

#include "presenter.hpp"
#include "vk_caps.hpp"

namespace ngb::sw {

class VkBackend : public present::Backend {
public:
    VkBackend() = default;
    ~VkBackend() override { close(); }
    VkBackend(const VkBackend&) = delete;
    VkBackend& operator=(const VkBackend&) = delete;

    const char* name() const override { return "nxvk"; }
    // Instance, physical device, device, surface on nwindowGetDefault(), swapchain at e, per-frame objects.
    bool open(present::Extent e) override;
    bool resize(present::Extent e) override;
    bool submit(const present::Image& frame) override;
    bool clear_present(present::Color c) override;
    // Zero-copy present (ADR 0025 amendment 6): the recorder writes the acquired swapchain image itself (a blit of the
    // renderer's snapshot plus the overlay, src/pgraph/vk_compositor); no staging upload.
    bool submit_gpu(const present::GpuRecorder& rec) override;
    bool gpu_capable() const override { return dev_ != VK_NULL_HANDLE; }
    // FIFO swap interval on the NWindow (ADR 0031). NXVK's vkCreateSwapchainKHR sets the window's interval itself (1 for
    // FIFO, 0 for IMMEDIATE: wsi_switch_surface_create_swapchain calls nwindowSetSwapInterval), so the backend applies
    // the chosen value again after every swapchain creation.
    bool set_swap_interval(int n) override;
    int swap_interval() const { return interval_; }
    void close() override;
    // R-06: releases the swapchain and the surface (NWindow free for another backend) but keeps the device and its
    // queue for a renderer that may still use them; close() later destroys the rest.
    void drop_display();

    // Diagnostics for the milestone log: the step that failed last and its VkResult.
    const char* fail_step() const { return fail_step_; }
    VkResult last_result() const { return rc_; }
    bool device_ok() const { return dev_ != VK_NULL_HANDLE; }
    // What the device reported (filled by open() once the physical device is chosen): name, API version, extensions
    // and the feature bits evaluate_vk_caps() reads (the capability probe's query half).
    const present::VkDeviceInfo& device_info() const { return info_; }
    std::uint32_t queue_family() const { return qfi_; }
    std::uint32_t image_count() const { return image_count_; }
    std::uint64_t recreations() const { return recreations_; }   // includes OUT_OF_DATE / SUBOPTIMAL recreations

    // Handles for a renderer that shares this device (VkNvRenderer::open_shared, ADR 0025; the game NRO). Valid while
    // open. The queue is externally synchronised (Vulkan spec): a second user serialises its submits with every
    // Presenter call that reaches this backend (src/switch/boot/game_frames.hpp, GameFrames::queue_lock).
    VkInstance instance() const { return inst_; }
    VkPhysicalDevice physical_device() const { return phys_; }
    VkDevice device() const { return dev_; }
    VkQueue queue() const { return queue_; }
    bool anisotropy_enabled() const { return dev_ != VK_NULL_HANDLE && info_.sampler_anisotropy; }
    // textureCompressionBC enabled on the device (the GPU offers it and NGB_PGRAPH_BC is not "0").
    bool texture_bc_enabled() const { return dev_ != VK_NULL_HANDLE && bc_enabled_; }
    bool eds1_enabled() const { return dev_ != VK_NULL_HANDLE && eds1_enabled_; }   // NGB_PGRAPH_DYNSTATE
    static PFN_vkGetInstanceProcAddr instance_proc_addr();   // NXVK's static ICD entry (vk_icdGetInstanceProcAddr)
    // The lock every user of the shared queue holds around vkQueueSubmit / vkQueuePresentKHR / vkDeviceWaitIdle only
    // (R-06): fence waits and the acquire (the vsync wait) run without it, so the renderer never waits for vsync.
    void set_queue_lock(std::mutex* m) { qlock_ = m; }
    // R-06: the last failure means the device cannot continue (DEVICE_LOST, OUT_OF_*_MEMORY).
    bool fatal() const {
        return rc_ == VK_ERROR_DEVICE_LOST || rc_ == VK_ERROR_OUT_OF_DEVICE_MEMORY || rc_ == VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    // The last frame returned false only because it was dropped for a recoverable reason (acquire timeout, or
    // OUT_OF_DATE at present: the swapchain is recreated by the next frame). Not a failure of the present path.
    bool frame_dropped() const { return dropped_; }

private:
    static constexpr std::uint32_t kInFlight = 2;
    static constexpr std::uint32_t kMaxImages = 8;

    struct Slot {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkSemaphore acquired = VK_NULL_HANDLE;
        VkBuffer staging = VK_NULL_HANDLE;
        VkDeviceMemory staging_mem = VK_NULL_HANDLE;
        void* staging_map = nullptr;
        VkDeviceSize staging_size = 0;
        bool staging_coherent = true;
    };

    enum class Op : std::uint8_t { Clear, Upload, Gpu };

    bool fail(const char* step, VkResult r);
    bool load_instance_fns();
    bool load_device_fns();
    bool create_instance();
    bool pick_physical_device();
    bool create_device();
    bool create_surface();
    bool create_swapchain(present::Extent e);
    void destroy_swapchain();
    bool create_frame_objects();
    void destroy_frame_objects();
    bool ensure_staging(Slot& s, VkDeviceSize bytes);
    void free_staging(Slot& s);
    bool recreate(present::Extent e);
    bool frame(Op op, present::Color c, const present::Image* img, const present::GpuRecorder* rec = nullptr);

    // Entry points, resolved at open().
#define NGB_VK_INSTANCE_FNS(X)                                                                                         \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceFeatures2)        \
    X(GetPhysicalDeviceMemoryProperties) X(GetPhysicalDeviceQueueFamilyProperties) X(EnumerateDeviceExtensionProperties) \
    X(CreateDevice) X(GetDeviceProcAddr) X(CreateViSurfaceNN) X(DestroySurfaceKHR) X(GetPhysicalDeviceSurfaceSupportKHR) \
    X(GetPhysicalDeviceSurfaceCapabilitiesKHR) X(GetPhysicalDeviceSurfaceFormatsKHR)
#define NGB_VK_DEVICE_FNS(X)                                                                                           \
    X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(CreateSwapchainKHR) X(DestroySwapchainKHR)                  \
    X(GetSwapchainImagesKHR) X(AcquireNextImageKHR) X(QueuePresentKHR) X(QueueSubmit) X(CreateCommandPool)             \
    X(DestroyCommandPool) X(AllocateCommandBuffers) X(ResetCommandBuffer) X(BeginCommandBuffer) X(EndCommandBuffer)     \
    X(CmdPipelineBarrier) X(CmdClearColorImage) X(CmdCopyBufferToImage) X(CreateFence) X(DestroyFence)                 \
    X(WaitForFences) X(ResetFences) X(CreateSemaphore) X(DestroySemaphore) X(CreateBuffer) X(DestroyBuffer)             \
    X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) X(MapMemory) X(UnmapMemory)      \
    X(FlushMappedMemoryRanges)
#define NGB_VK_DECLARE(fn) PFN_vk##fn fn = nullptr;
    struct Fns {
        NGB_VK_INSTANCE_FNS(NGB_VK_DECLARE)
        NGB_VK_DEVICE_FNS(NGB_VK_DECLARE)
    } vk_;
#undef NGB_VK_DECLARE

    VkInstance inst_ = VK_NULL_HANDLE;
    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memp_{};
    std::uint32_t qfi_ = UINT32_MAX;
    VkDevice dev_ = VK_NULL_HANDLE;
    bool dev_fns_ = false;   // every NGB_VK_DEVICE_FNS entry point resolved
    VkQueue queue_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFormat format_ = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR color_space_ = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkImage images_[kMaxImages] = {};
    VkSemaphore rendered_[kMaxImages] = {};   // per swapchain image: signalled by the submit, waited by the present
    std::uint32_t image_count_ = 0;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    Slot slots_[kInFlight];
    std::uint64_t frame_no_ = 0;
    std::uint64_t recreations_ = 0;
    bool recreate_pending_ = false;
    present::Extent ext_;
    present::VkDeviceInfo info_;
    const char* fail_step_ = "";
    VkResult rc_ = VK_SUCCESS;
    std::mutex* qlock_ = nullptr;
    bool bc_enabled_ = false, eds1_enabled_ = false;
    bool rec_failed_ = false;
    bool dropped_ = false;
    int interval_ = 1;
    bool apply_swap_interval();
    struct QueueGuard {
        std::mutex* m;
        explicit QueueGuard(std::mutex* mm) : m(mm) { if (m) m->lock(); }
        ~QueueGuard() { if (m) m->unlock(); }
    };
};

}  // namespace ngb::sw
