// SPDX-License-Identifier: GPL-3.0-or-later
// Zero-copy present, GPU side (ADR 0025 amendment 5, GFX-13; overlay on the GPU, F3 / M6-4). Records into a target image
// a backend hands out (present::GpuTarget: a swapchain image on the Switch, an offscreen image on the host):
//   1. the renderer's GpuFrame blitted (scaled) into the whole target, or a clear when there is no game frame yet; with
//      Filter::Fsr and a frame smaller than the picture, AMD FidelityFX FSR1 instead (EASU upscale into an image of the
//      picture size, then RCAS sharpening into the target; opt-in, Performance preset only, Settings "Upscaling");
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
#include "compositor.hpp"
#include "vk_renderer.hpp"

namespace ngb::pgraph {

class VkCompositor final : public Compositor {
public:
    using Compositor::record;
    using Compositor::Filter;
    using Compositor::Picture;
    static constexpr float kFsrSharpnessDefault = 0.25f;   // RCAS stops (AMD FSR1 sample default; 0 = strongest)
    static constexpr std::uint32_t kSlots = 4;   // >= every backend's frames in flight

    VkCompositor() = default;
    ~VkCompositor() override { close(); }
    VkCompositor(const VkCompositor&) = delete;
    VkCompositor& operator=(const VkCompositor&) = delete;

    bool open(const VkShared& dev);
    void close() override;
    bool is_open() const override { return dev_ != VK_NULL_HANDLE; }


    // Records the frame into t (image in TRANSFER_DST_OPTIMAL on entry). `src` may be null (then `clear` fills the
    // target). `dl` may be empty (then no render pass is recorded). *out says the layout the target is left in.
    bool record(const present::GpuTarget& t, const GpuFrame* src, const overlay::DrawList& dl, overlay::Color clear,
                Filter filter, present::GpuTargetState* out, const Picture* picture = nullptr);
    // The seam's form: the kept frame as integer handles (GpuFrameHandle carries a VkImage, VkImageView, VkFormat, VkImageLayout).
    bool record(const present::GpuTarget& t, const GpuFrameHandle* src, const overlay::DrawList& dl, overlay::Color clear,
                Filter filter, present::GpuTargetState* out, const Picture* picture) override;

    const std::string& error() const override { return err_; }
    std::uint64_t glyph_uploads() const { return glyph_uploads_; }
    std::uint64_t quads() const { return quads_; }
    // FSR1 (Filter::Fsr): RCAS sharpness in stops (clamped to 0..2), frames upscaled with it so far, and why it is off
    // for good when its objects could not be created (then Filter::Fsr records the Linear blit).
    void set_fsr_sharpness(float stops) override { fsr_sharp_ = stops < 0.0f ? 0.0f : stops > 2.0f ? 2.0f : stops; }
    float fsr_sharpness() const override { return fsr_sharp_; }
    std::uint64_t fsr_frames() const override { return fsr_frames_; }
    const std::string& fsr_error() const override { return fsr_err_; }
    // Stable 30: create the FSR objects (shader modules, both pipelines, the intermediate image) on the next recorded
    // frame even while the filter is Linear, so a later switch to Filter::Fsr compiles nothing during play.
    void set_fsr_prewarm(bool on) override { fsr_prewarm_ = on; }
    bool fsr_ready() const override { return easu_pipe_ != VK_NULL_HANDLE && rcas_pipe_ != VK_NULL_HANDLE; }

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
    std::uint32_t memory_type(std::uint32_t bits, VkMemoryPropertyFlags want) const;
    bool fsr_open();
    void fsr_close();
    bool fsr_fail(const char* step, VkResult r);
    bool fsr_pipeline(VkRenderPass rp, VkShaderModule fs, VkPipeline* out);
    bool fsr_mid(int w, int h);
    bool fsr_prepare(const present::GpuTarget& t, int w, int h);
    void fsr_record(VkCommandBuffer cmd, const present::GpuTarget& t, const GpuFrame& src, int px0, int py0, int px1, int py1);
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

    // FSR1, created on the first Filter::Fsr frame. One intermediate image (EASU output, picture size): every frame's
    // passes are on the one queue, and the render pass dependencies order a frame's EASU write after the previous
    // frame's RCAS read. One EASU descriptor set per slot (the source image changes each frame).
    bool fsr_failed_ = false;
    bool fsr_prewarm_ = false;   // set_fsr_prewarm: build the FSR objects on a Linear frame
    std::string fsr_err_;
    float fsr_sharp_ = kFsrSharpnessDefault;
    std::uint64_t fsr_frames_ = 0;
    VkSampler fsr_linear_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout fsr_dsl_ = VK_NULL_HANDLE;
    VkDescriptorPool fsr_dpool_ = VK_NULL_HANDLE;
    VkDescriptorSet easu_set_[kSlots] = {};
    VkDescriptorSet rcas_set_ = VK_NULL_HANDLE;
    VkPipelineLayout fsr_pl_ = VK_NULL_HANDLE;
    VkShaderModule fsr_vs_ = VK_NULL_HANDLE, easu_fs_ = VK_NULL_HANDLE, rcas_fs_ = VK_NULL_HANDLE;
    VkRenderPass easu_rp_ = VK_NULL_HANDLE;
    VkPipeline easu_pipe_ = VK_NULL_HANDLE;
    VkPipeline rcas_pipe_ = VK_NULL_HANDLE;   // against rp_ (target format); dropped with it
    VkImage mid_ = VK_NULL_HANDLE;
    VkDeviceMemory mid_mem_ = VK_NULL_HANDLE;
    VkImageView mid_view_ = VK_NULL_HANDLE;
    VkFramebuffer mid_fb_ = VK_NULL_HANDLE;
    int mid_w_ = 0, mid_h_ = 0;
};

}  // namespace ngb::pgraph
