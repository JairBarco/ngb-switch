// SPDX-License-Identifier: GPL-3.0-or-later
// Host presenter backend on Vulkan (macOS: MoltenVK; CI: lavapipe), the stand-in for the Switch VkBackend's swapchain so
// the zero-copy present path (snapshot -> blit -> GPU overlay) runs and is tested on the Mac. It shares the renderer's
// device and queue (VkShared, same queue lock), owns kImages offscreen "swapchain" images and a frame-in-flight slot
// per image, and implements both present::Backend paths with the same image transitions as VkBackend:
//   submit_gpu(): UNDEFINED -> TRANSFER_DST, the recorder, -> TRANSFER_SRC ("present"), submit with the slot fence;
//   submit():     the CPU fallback, an upload through a staging buffer (as VkBackend::submit).
// Nothing is read back unless read_last() is called (the host harness only reads the frames it writes as PNG).
#pragma once
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <string>

#include "../present/presenter.hpp"
#include "vk_renderer.hpp"

namespace ngb::pgraph {

class VkOffscreenBackend final : public present::Backend {
public:
    static constexpr std::uint32_t kImages = 2;
    explicit VkOffscreenBackend(const VkShared& dev, VkFormat format = VK_FORMAT_B8G8R8A8_UNORM)
        : d_(dev), format_(format) {}
    ~VkOffscreenBackend() override { close(); }

    const char* name() const override { return "vk-offscreen"; }
    bool open(present::Extent e) override;
    bool resize(present::Extent e) override;
    bool submit(const present::Image& frame) override;
    bool submit_gpu(const present::GpuRecorder& rec) override;
    bool gpu_capable() const override { return true; }
    void close() override;

    // Waits for the last presented frame and reads it back (RGBA8, alpha forced opaque as a display would show it).
    bool read_last(present::Image* out);
    const std::string& error() const { return err_; }
    VkFormat format() const { return format_; }

private:
    struct Slot {
        VkImage img = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        bool pending = false;
    };
    bool fail(const char* step, VkResult r);
    bool create_images(present::Extent e);
    void destroy_images();
    bool wait(Slot& s);
    bool host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer* b, VkDeviceMemory* m, void** map);
    bool frame(const present::GpuRecorder& rec);
    VkResult submit_locked(VkCommandBuffer cmd, VkFence f);

#define NGB_OS_FNS(X)                                                                                                  \
    X(DeviceWaitIdle) X(QueueSubmit) X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers)              \
    X(ResetCommandBuffer) X(BeginCommandBuffer) X(EndCommandBuffer) X(CmdPipelineBarrier) X(CmdCopyBufferToImage)       \
    X(CmdCopyImageToBuffer) X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) X(CreateImage) X(DestroyImage) \
    X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindImageMemory) X(CreateBuffer) X(DestroyBuffer)   \
    X(GetBufferMemoryRequirements) X(BindBufferMemory) X(MapMemory) X(UnmapMemory)
#define NGB_OS_DECLARE(fn) PFN_vk##fn fn = nullptr;
    struct Fns {
        PFN_vkGetDeviceProcAddr GetDeviceProcAddr = nullptr;
        PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
        NGB_OS_FNS(NGB_OS_DECLARE)
    } vk_;
#undef NGB_OS_DECLARE

    VkShared d_;
    VkFormat format_;
    VkPhysicalDeviceMemoryProperties memp_{};
    VkCommandPool pool_ = VK_NULL_HANDLE;
    Slot slots_[kImages];
    VkBuffer staging_ = VK_NULL_HANDLE;   // CPU path upload / read_last download (one at a time, waited)
    VkDeviceMemory staging_mem_ = VK_NULL_HANDLE;
    void* staging_map_ = nullptr;
    VkDeviceSize staging_size_ = 0;
    present::Extent ext_;
    std::uint64_t frame_no_ = 0, generation_ = 0;
    int last_ = -1;
    bool open_ = false;
    std::string err_;
};

}  // namespace ngb::pgraph
