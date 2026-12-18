// SPDX-License-Identifier: GPL-3.0-or-later
// Zero-copy present, GPU side (ADR 0025 amendment 5, GFX-13; overlay on the GPU, F3 / M6-4). Records into a target image
// a backend hands out (present::GpuTarget: a swapchain image on the Switch, an offscreen image on the host):
//   1. the renderer's GpuFrame blitted (scaled) into the whole target, or a clear when there is no game frame yet;
//   2. the overlay DrawList (rectangles and the overlay's 8x16 bitmap font) drawn on top with straight-alpha blending,
//      the same maths as the software rasteriser (src/overlay/raster.cpp) up to rounding.
// No CPU pixel touches the frame. Portable Vulkan 1.0, entry points through vkGetInstanceProcAddr like vk_renderer.
// One thread (the presenter's). Per-slot vertex and glyph staging buffers: the backend guarantees the slot's previous
// submit is complete when record() is called.
#pragma once
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "../overlay/drawlist.hpp"
#include "../present/presenter.hpp"
#include "vk_renderer.hpp"

namespace ngb::pgraph {

class VkCompositor {
public:
    enum class Filter : std::uint8_t { Nearest, Linear };
    static constexpr std::uint32_t kSlots = 4;   // >= every backend's frames in flight

    VkCompositor() = default;
    ~VkCompositor() { close(); }
    VkCompositor(const VkCompositor&) = delete;
    VkCompositor& operator=(const VkCompositor&) = delete;

    bool open(const VkShared& dev);
    void close();
    bool is_open() const { return dev_ != VK_NULL_HANDLE; }

    // Where the game picture lands on the target (half-open pixel rectangle). Null = the whole target. A smaller rectangle
    // is a 4:3 pillarbox for a game booted without widescreen; the rest of the target is cleared first.
    struct Picture { int x0, y0, x1, y1; };

    // Records the frame into t (image in TRANSFER_DST_OPTIMAL on entry). `src` may be null (then `clear` fills the
    // target). `dl` may be empty (then no render pass is recorded). *out says the layout the target is left in.
    bool record(const present::GpuTarget& t, const GpuFrame* src, const overlay::DrawList& dl, overlay::Color clear,
                Filter filter, present::GpuTargetState* out, const Picture* picture = nullptr);

    const std::string& error() const { return err_; }
    std::uint64_t glyph_uploads() const { return glyph_uploads_; }
    std::uint64_t quads() const { return quads_; }

private:
    struct Vtx {
        float x, y, u, v;
        std::uint32_t rgba;
    };
    struct Buf {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void* map = nullptr;
        VkDeviceSize size = 0;
    };
    struct Target {
        VkImageView view = VK_NULL_HANDLE;
        VkFramebuffer fb = VK_NULL_HANDLE;
    };

    bool fail(const char* step, VkResult r);
    bool make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, Buf* b);
    void free_buffer(Buf& b);
    bool make_pipeline(VkFormat fmt);
    void drop_targets();
    Target* target_for(const present::GpuTarget& t);
    int glyph_slot(std::uint32_t cp, std::vector<std::uint32_t>* uploads);
    void build(const overlay::DrawList& dl, std::vector<Vtx>* v, std::vector<std::uint32_t>* uploads);

#define NGB_CO_INSTANCE_FNS(X) X(GetPhysicalDeviceMemoryProperties) X(GetDeviceProcAddr)
#define NGB_CO_DEVICE_FNS(X)                                                                                           \
    X(DeviceWaitIdle) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory)      \
    X(BindImageMemory) X(CreateImageView) X(DestroyImageView) X(CreateBuffer) X(DestroyBuffer)                          \
    X(GetBufferMemoryRequirements) X(BindBufferMemory) X(MapMemory) X(UnmapMemory) X(CreateRenderPass)                 \
    X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateShaderModule) X(DestroyShaderModule)        \
    X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateGraphicsPipelines) X(DestroyPipeline)                      \
    X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) X(DestroyDescriptorPool)         \
    X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreateSampler) X(DestroySampler) X(CmdPipelineBarrier)          \
    X(CmdBlitImage) X(CmdClearColorImage) X(CmdCopyBufferToImage) X(CmdBeginRenderPass) X(CmdEndRenderPass)             \
    X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdBindVertexBuffers) X(CmdDraw) X(CmdSetViewport) X(CmdSetScissor)   \
    X(CmdPushConstants)
#define NGB_CO_DECLARE(fn) PFN_vk##fn fn = nullptr;
    struct Fns {
        NGB_CO_INSTANCE_FNS(NGB_CO_DECLARE)
        NGB_CO_DEVICE_FNS(NGB_CO_DECLARE)
    } vk_;
#undef NGB_CO_DECLARE

    std::string err_;
    VkDevice dev_ = VK_NULL_HANDLE;
    std::mutex* qlock_ = nullptr;
    VkPhysicalDeviceMemoryProperties memp_{};
    // Font atlas: R8, kAtlasCols x kAtlasRows glyph cells of 8x16; cell 0 is solid (rectangles).
    VkImage atlas_ = VK_NULL_HANDLE;
    VkDeviceMemory atlas_mem_ = VK_NULL_HANDLE;
    VkImageView atlas_view_ = VK_NULL_HANDLE;
    VkImageLayout atlas_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    std::unordered_map<std::uint32_t, int> glyphs_;   // code point -> cell (cell 0 = solid)
    int next_cell_ = 1;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
    VkDescriptorPool dpool_ = VK_NULL_HANDLE;
    VkDescriptorSet set_ = VK_NULL_HANDLE;
    VkPipelineLayout pl_ = VK_NULL_HANDLE;
    VkShaderModule vs_ = VK_NULL_HANDLE, fs_ = VK_NULL_HANDLE;
    VkFormat fmt_ = VK_FORMAT_UNDEFINED;   // format of rp_ / pipe_
    VkRenderPass rp_ = VK_NULL_HANDLE;
    VkPipeline pipe_ = VK_NULL_HANDLE;
    Buf vtx_[kSlots], glyph_staging_[kSlots];
    std::map<VkImage, Target> targets_;
    std::uint64_t generation_ = 0;
    std::uint64_t glyph_uploads_ = 0, quads_ = 0;
};

}  // namespace ngb::pgraph
