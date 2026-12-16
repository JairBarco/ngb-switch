// SPDX-License-Identifier: GPL-3.0-or-later
// gfx::NvRenderer on Vulkan (first renderer slice, ADR 0025). Portable Vulkan 1.0 code with every entry point loaded
// through vkGetInstanceProcAddr, so the same file runs on the macOS host (Khronos loader + MoltenVK, portability
// enumeration; ADR 0019 option b) and on the Switch (NXVK's static ICD: pass its vk_icdGetInstanceProcAddr and the
// device VkBackend opened, ADR 0024).
//
// Shape: one offscreen RGBA8 image per colour surface (keyed by colour offset), one render pass (load/store), a
// pipeline per blend/colour-mask state, the game-independent uber combiner shader (src/gfx/shaders/uber_combiner.frag,
// with t0-t3 sampled from bindings 1-4: src/pgraph/shaders/make_pgraph_frag.sh), host-visible rings for vertices
// and combiner state, textures uploaded once per content hash. Work is recorded into one command buffer and submitted
// on read() (flip) or when a ring fills; read() waits and copies the surface back. Slow but simple: bring-up only.
// Slice 2: one depth/stencil image per zeta surface (keyed by zeta offset; D16 for Z16, D24S8 or D32S8 for Z24S8,
// whichever the device supports), a second render pass with the depth attachment, depth/stencil/cull state in the
// pipeline key, the alpha test in the fragment shader (push constants). Not implemented yet: custom border colours,
// MSAA. Mipmapped textures upload their whole chain; the sampler takes the stage's min/mag/mip filters.
#pragma once
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "../gfx/nv_renderer.hpp"

#include <array>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace ngb::pgraph {

// A presented colour surface kept on the GPU (readback-free present, slice 2d): a copy of the surface in an image the
// renderer owns, left in TRANSFER_SRC_OPTIMAL. The copy is submitted (not waited for) on the shared queue before the
// frame is handed out, so a consumer on the same queue orders after it with a pipeline barrier alone: no fence wait and
// no semaphore (ADR 0025 amendment 5). R8G8B8A8_UNORM; alpha is the surface's alpha, which an opaque display ignores.
// Valid until kPresentImages further snapshots have been taken; snapshot(..., avoid) never reuses the image a consumer
// still holds.
struct GpuFrame {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    int w = 0, h = 0;
    std::uint64_t seq = 0;
    bool has_alpha = false;  // the surface format carries alpha (else force it opaque when it matters)
};

struct VkShared {
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    std::uint32_t queue_family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    // The queue is externally synchronised (Vulkan spec): every user of a shared queue passes the same mutex, held only
    // around vkQueueSubmit / vkQueuePresentKHR / vkDeviceWaitIdle (never across a fence wait or an acquire).
    std::mutex* queue_lock = nullptr;
    bool anisotropy = false;   // samplerAnisotropy was enabled on the device
    bool texture_bc = false;   // textureCompressionBC was enabled (DXT sampled as BC1-3, MEM-7)
};

class VkNvRenderer final : public gfx::NvRenderer {
public:
    VkNvRenderer() = default;
    ~VkNvRenderer() override { close(); }
    VkNvRenderer(const VkNvRenderer&) = delete;
    VkNvRenderer& operator=(const VkNvRenderer&) = delete;

    // Creates its own instance and device through `gipa` (host: the loader's vkGetInstanceProcAddr). Enables
    // VK_KHR_portability_enumeration / VK_KHR_portability_subset when present (MoltenVK).
    bool open(PFN_vkGetInstanceProcAddr gipa);
    // Uses a device someone else owns (Switch: VkBackend's). The device must stay alive until close().
    bool open_shared(const VkShared& s);
    void close();

    void clear(const gfx::NvSurface& s, const gfx::IRect& rect, const gfx::Vec4& rgba, unsigned channel_mask) override;
    void clear_zs(const gfx::NvSurface& s, const gfx::IRect& rect, bool depth, float d, bool stencil, std::uint8_t st) override;
    void draw(const gfx::NvSurface& s, const gfx::NvDrawState& st, const std::vector<gfx::NvVertex>& tris) override;
    void draw_indexed(const gfx::NvSurface& s, const gfx::NvDrawState& st, const std::vector<gfx::NvVertex>& verts,
                      const std::vector<std::uint32_t>& idx) override;
    bool read(const gfx::NvSurface& s, gfx::Image* out) override;
    // Fixed-function transform on the GPU (ADR 0028): the FF uber vertex shader (shaders/pgraph_ff.vert) reads the
    // guest's attribute bytes from the vertex ring (as a storage buffer) and the FF state from the UBO ring.
    // set_gpu_ff(false) keeps the CPU transform (A/B on the harness: NGB_PGRAPH_CPU_FF=1; tests run both).
    bool gpu_ff() const override { return gpu_ff_ && ok_; }
    void set_gpu_ff(bool on) { gpu_ff_ = on; }
    // Tests: false draws with the unspecialised FF shader (every flag read from the UBO) instead of a variant.
    void set_ff_specialise(bool on) { ff_specialise_ = on; }
    void draw_ff(const gfx::NvSurface& s, const gfx::NvDrawState& st, const gfx::NvFfDraw& d) override;
    // Internal resolution and anisotropic filtering (F2). A scale change re-creates each render target at its next use
    // (its contents are lost: the title's next clear repaints it); an anisotropy change only selects other samplers.
    void set_quality(const gfx::NvQuality& q) override;
    const gfx::NvQuality& quality() const { return quality_; }
    int samples() const { return static_cast<int>(samples_); }   // MSAA in effect (1 = off)
    float max_anisotropy() const { return max_aniso_; }

    // Readback-free present: copies the surface into the next present image on the GPU and waits for the work
    // (no image-to-buffer copy, no CPU pixel copy). False if the surface was never drawn.
    // Readback-free present: copies the surface into a present image on the GPU and submits it without waiting (no
    // image-to-buffer copy, no CPU pixel copy). `avoid` is an image a consumer still holds (never reused). False if the
    // surface was never drawn.
    bool snapshot(const gfx::NvSurface& s, GpuFrame* out, VkImage avoid = VK_NULL_HANDLE);
    // Test/debug: reads a snapshot back to the CPU.
    bool read_snapshot(const GpuFrame& f, gfx::Image* out);
    static constexpr int kPresentImages = 3;

    // The device (own or shared) for a presenter on the same queue (host: the offscreen backend).
    VkShared shared() const;
    // R-06: a VkResult that means the device cannot continue (DEVICE_LOST, OUT_OF_DEVICE_MEMORY, OUT_OF_HOST_MEMORY)
    // was seen; the caller switches to the CPU renderer.
    bool fatal() const override { return fatal_ != VK_SUCCESS; }
    VkResult fatal_result() const { return fatal_; }
    // Tests: the next submit fails with `r` as if the driver had returned it.
    void inject_fault(VkResult r) { inject_ = r; }

    const std::string& error() const { return err_; }
    const std::string& device_name() const { return dev_name_; }
    std::uint64_t submits() const { return submits_; }
    std::uint64_t pipelines() const { return pipes_.size(); }
    std::uint64_t textures() const { return textures_.size(); }
    std::uint64_t descriptor_set_reuses() const { return dset_hits_; }
    std::uint64_t rt_samples() const { return rt_samples_; }   // texture stages served by a render target
    // GPU-side work counters (item 5 triage): render passes begun, image barriers, vertex bytes uploaded, submits
    // forced by a full ring.
    struct WorkCounters {
        std::uint64_t passes = 0, barriers = 0, vertex_bytes = 0, ring_flushes = 0, draws = 0;
        std::uint64_t ff_draws = 0, ff_state_writes = 0;   // GPU fixed-function draws; FF state blocks written
        double pipeline_ms = 0, pipeline_max_ms = 0, fence_wait_max_ms = 0;   // pipeline creation; longest fence wait
        // GPU time of the completed submits (timestamp queries at the start and end of each command buffer; local
        // measurement, ADR 0028). gpu_timed is false when the device has no graphics timestamps.
        double gpu_ms = 0;
        std::uint64_t gpu_submits = 0;
        bool gpu_timed = false;
        std::uint64_t ring_grows = 0, targets_evicted = 0, target_peak_bytes = 0;
        // Texture cache (MEM-7): peak bytes, evictions, textures uploaded as BC1-3, uploads; device memory of every allocation
        // the renderer made (rings, targets, textures) and its peak; staging rings shrunk back after a burst.
        std::uint64_t tex_peak_bytes = 0, textures_evicted = 0, tex_bc = 0, tex_uploads = 0;
        std::uint64_t device_peak_bytes = 0, staging_shrinks = 0;
    };
    // Memory (console budget, amendment 10): host-visible ring bytes of both submit contexts, and the bytes of render
    // targets, multisampled targets and zeta buffers.
    std::uint64_t ring_bytes() const;
    std::uint64_t target_bytes() const;
    // Render-target budget: at a flip, targets unused for two frames are evicted, least recently used first, while
    // the total is over the budget (and any target unused for 1800 frames). Default 192 MiB.
    void set_target_budget(std::uint64_t bytes) { target_budget_ = bytes; }
    // Texture cache (MEM-7, the knob for the memory plan): device bytes of cached textures are kept under the budget.
    // Textures not used in this or the previous frame are evicted least recently used first, when a new texture would
    // go over the budget and at each flip (any unused for 1800 frames goes regardless); a texture sampled again is
    // uploaded again. Only a frame whose own textures exceed the budget can go over it (soft for that frame). Evicted
    // images a submitted batch may still read are destroyed once its fence has signalled, without waiting.
    // Default 256 MiB (MEMORY_BUDGET.md application cap).
    void set_texture_budget(std::uint64_t bytes) { tex_budget_ = bytes; }
    std::uint64_t texture_budget() const { return tex_budget_; }
    std::uint64_t texture_bytes() const { return tex_bytes_; }
    // Evicted textures whose memory is not freed yet (their last batch is still on the GPU).
    std::uint64_t texture_retired_bytes() const { return graveyard_bytes_; }
    // Device memory the renderer allocated (all heaps) and whether DXT is kept compressed.
    std::uint64_t device_bytes() const { return dev_bytes_; }
    bool texture_bc() const override { return bc_ok_ && ok_; }
    const WorkCounters& work() const { return work_; }

private:
    struct Buffer {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void* map = nullptr;
        VkDeviceSize size = 0, used = 0;
        VkDeviceSize alloc = 0;   // device memory allocated
        std::uint32_t low = 0;    // consecutive resets with less than a quarter used (staging shrink, MEM-7)
    };
    struct Img {
        VkImage img = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFramebuffer fb = VK_NULL_HANDLE;
        int w = 0, h = 0;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
        VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
        bool ms_dirty = false;   // multisampled colour target drawn since its last resolve
        std::uint64_t last_use = 0;   // flip count when last drawn or sampled (render targets, zeta buffers, textures)
        VkDeviceSize alloc = 0;       // device memory allocated
        int levels = 1;               // mip levels
        std::uint64_t serial = 0;     // textures: the submit (1-based count) of the last batch that used it
        std::map<VkImageView, VkFramebuffer> fbz;  // colour targets: framebuffers with a zeta view
    };
    // blend enable, sfactor, dfactor, equation, colour mask, depth/stencil/raster bits, zeta format (0 = none),
    // samples per pixel, vertex stage (0 = pre-transformed vertices, else NvFfVariant::key() of the FF shader).
    using PipeKey = std::tuple<bool, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint64_t, unsigned,
                               unsigned, std::uint32_t>;

    bool fail(const char* step, VkResult r);
    bool init_common();
    bool create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, Buffer* b);
    void destroy_buffer(Buffer& b);
    bool create_image(int w, int h, VkImageUsageFlags usage, Img* im, VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM, int levels = 1,
                      VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT);
    // The image draws go to: the multisampled colour target when MSAA is on (resolved into target() at a flip), else
    // target() itself.
    Img* draw_target(const gfx::NvSurface& s);
    bool resolve(const gfx::NvSurface& s);
    void destroy_image(Img& im);
    std::uint32_t memory_type(std::uint32_t bits, VkMemoryPropertyFlags want);
    Img* target(const gfx::NvSurface& s);
    Img* zeta(const gfx::NvSurface& s);
    VkFormat zeta_vk_format(unsigned zeta_format) const;
    bool begin_pass(Img* tgt, Img* z);
    VkPipeline pipeline(const PipeKey& k);
    VkSampler sampler(const gfx::NvTexStage& st, int levels);
    Img* texture(const gfx::NvTexture& t);
    bool upload_levels(Img& im, const gfx::NvTexture& t);
    void evict_textures(std::uint64_t need);
    void retire(Img& im);
    void reap_graveyard();
    void shrink_staging(Buffer& b);
    struct Dead {
        Img im;
        std::uint64_t serial = 0;
    };
    std::vector<Dead> graveyard_;   // evicted textures waiting for their last batch
    std::uint64_t completed_ = 0;   // every submit up to this count has completed
    std::uint64_t tex_budget_ = 256ull << 20, tex_bytes_ = 0, dev_bytes_ = 0, graveyard_bytes_ = 0;
    bool bc_ok_ = false, bc_feature_ = false;
    Img* rt_source(const gfx::NvRtSource& rt);
    std::uint64_t rt_samples_ = 0;
    WorkCounters work_;
    std::uint64_t flips_ = 0, target_budget_ = 192ull << 20;
    bool grow_ring(Buffer& b, VkDeviceSize need, VkDeviceSize cap, VkBufferUsageFlags usage);
    void evict_targets();
    static std::uint64_t img_bytes(const Img& im);
    bool begin_cmd();
    void end_pass();
    void barrier(Img& im, VkImageLayout to);
    // Submit contexts (double-buffered): flush() submits the recording context and switches to the other one, waiting
    // only for that one's previous submit; wait_idle() also waits for the one just submitted.
    bool flush();
    bool wait_idle();
    void swap_ctx();
    void reset_rings();
    VkResult queue_submit(const VkSubmitInfo& si, VkFence f);
    // idx null: `verts` is a triangle list. ff: a GPU fixed-function draw (verts unused, idx = ff->idx).
    void draw_internal(const gfx::NvSurface& s, const gfx::NvDrawState& st, const std::vector<gfx::NvVertex>& verts,
                       const std::vector<std::uint32_t>* idx = nullptr, const gfx::NvFfDraw* ff = nullptr);

#define NGB_PG_INSTANCE_FNS(X)                                                                                         \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) X(GetPhysicalDeviceMemoryProperties) \
    X(GetPhysicalDeviceQueueFamilyProperties) X(EnumerateDeviceExtensionProperties) X(CreateDevice) X(GetDeviceProcAddr) \
    X(GetPhysicalDeviceFormatProperties)
#define NGB_PG_DEVICE_FNS(X)                                                                                           \
    X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(QueueSubmit) X(QueueWaitIdle) X(CreateCommandPool)           \
    X(DestroyCommandPool) X(AllocateCommandBuffers) X(ResetCommandBuffer) X(BeginCommandBuffer) X(EndCommandBuffer)     \
    X(CmdPipelineBarrier) X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) X(CmdCopyImage) X(CmdResolveImage) X(CmdBeginRenderPass) X(CmdEndRenderPass)    \
    X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdBindVertexBuffers) X(CmdBindIndexBuffer) X(CmdDraw) X(CmdDrawIndexed) X(CmdSetViewport) X(CmdSetScissor) X(CmdSetBlendConstants) \
    X(CmdPushConstants) X(CmdClearColorImage) X(CmdClearDepthStencilImage) X(CmdClearAttachments) X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences)            \
    X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory)                     \
    X(BindBufferMemory) X(MapMemory) X(UnmapMemory) X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements)       \
    X(BindImageMemory) X(CreateImageView) X(DestroyImageView) X(CreateSampler) X(DestroySampler) X(CreateRenderPass)    \
    X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) X(CreateShaderModule) X(DestroyShaderModule)        \
    X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateGraphicsPipelines) X(DestroyPipeline)                      \
    X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) X(DestroyDescriptorPool)         \
    X(ResetDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreateQueryPool) X(DestroyQueryPool)    \
    X(CmdResetQueryPool) X(CmdWriteTimestamp) X(GetQueryPoolResults)
#define NGB_PG_DECLARE(fn) PFN_vk##fn fn = nullptr;
    struct Fns {
        NGB_PG_INSTANCE_FNS(NGB_PG_DECLARE)
        NGB_PG_DEVICE_FNS(NGB_PG_DECLARE)
    } vk_;
#undef NGB_PG_DECLARE

    bool own_ = false, ok_ = false;
    std::string err_, dev_name_;
    PFN_vkGetInstanceProcAddr gipa_ = nullptr;
    VkInstance inst_ = VK_NULL_HANDLE;
    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties memp_{};
    VkDeviceSize ubo_align_ = 256;
    VkDevice dev_ = VK_NULL_HANDLE;
    std::uint32_t qfi_ = 0;
    VkQueue queue_ = VK_NULL_HANDLE;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    bool pending_ = false;  // the current context's last submit has not been waited for
    bool recording_ = false;
    Img* pass_ = nullptr;  // target of the open render pass
    Img* pass_z_ = nullptr;  // its zeta attachment (null: colour-only pass)
    VkRenderPass rp_ = VK_NULL_HANDLE;
    VkFormat fmt_z24s8_ = VK_FORMAT_UNDEFINED;
    std::map<std::uint64_t, VkRenderPass> rpz_;   // keyed by depth format | samples << 32
    // Colour (+ depth/stencil when zf is not UNDEFINED) at `samples`; rp_ is the 1x colour-only pass.
    VkRenderPass render_pass_for(VkFormat zf, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT);
    VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
    VkPipelineLayout pl_ = VK_NULL_HANDLE;
    VkDescriptorPool dpool_ = VK_NULL_HANDLE;
    std::uint32_t dsets_used_ = 0;
    VkShaderModule vs_ = VK_NULL_HANDLE, fs_ = VK_NULL_HANDLE, ffvs_ = VK_NULL_HANDLE;
    bool gpu_ff_ = true, ff_specialise_ = true;
    std::vector<gfx::NvVertex> no_verts_;
    VkDeviceSize last_ffoff_ = ~VkDeviceSize(0);   // FF state block last written in the current context's UBO ring
    std::array<std::uint32_t, gfx::kNvFfStateWords> last_ff_{};
    Buffer vtx_, idx_, ubo_, staging_, readback_;
    struct DescKey {
        VkImageView view[4] = {};
        VkSampler smp[4] = {};
        bool operator==(const DescKey& o) const {
            for (int i = 0; i < 4; ++i)
                if (view[i] != o.view[i] || smp[i] != o.smp[i]) return false;
            return true;
        }
    };
    struct DescKeyHash {
        std::size_t operator()(const DescKey& k) const {
            std::uint64_t h = 0x9e3779b97f4a7c15ull;
            for (int i = 0; i < 4; ++i) {
                h = (h ^ reinterpret_cast<std::uintptr_t>(k.view[i])) * 0x100000001b3ull;
                h = (h ^ reinterpret_cast<std::uintptr_t>(k.smp[i])) * 0x100000001b3ull;
            }
            return static_cast<std::size_t>(h ^ (h >> 29));
        }
    };
    using DescCache = std::unordered_map<DescKey, VkDescriptorSet, DescKeyHash>;
    DescCache dcache_;   // sets of the current context's pool (cleared with it)
    std::vector<std::uint32_t> words_, last_words_;
    static constexpr VkDeviceSize kNoOffset = ~VkDeviceSize(0);
    VkDeviceSize last_uoff_ = kNoOffset;
    // What the current command buffer / pass has bound (skips redundant binds).
    VkPipeline bound_pipe_ = VK_NULL_HANDLE;
    VkDescriptorSet bound_set_ = VK_NULL_HANDLE;
    std::uint32_t bound_uoff_[3] = {~0u, ~0u, ~0u};
    float bound_info_[28] = {};
    bool bound_info_ok_ = false, bound_vp_ = false, bound_sc_ok_ = false, bound_vtx_ = false, bound_idx_ = false, bound_bc_ok_ = false;
    std::uint32_t bound_bc_ = 0;   // NV097_SET_BLEND_COLOR (ARGB) last set as the blend constants
    VkRect2D bound_sc_{};
    std::uint64_t dset_hits_ = 0;
    void forget_binds(bool command_buffer);
    struct Ctx {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        Buffer vtx, idx, ubo, staging;
        VkDescriptorPool dpool = VK_NULL_HANDLE;
        std::uint32_t dsets_used = 0;
        bool pending = false;
        VkQueryPool qpool = VK_NULL_HANDLE;
        bool timed = false;
        DescCache dcache;
    } spare_;  // the other submit context (its resources swap with the current members in swap_ctx())
    std::mutex* qlock_ = nullptr;
    VkQueryPool qpool_ = VK_NULL_HANDLE;   // the recording context's two timestamps (start, end)
    bool timed_ = false;                    // its command buffer wrote them
    double ts_period_ns_ = 0;
    void collect_gpu_time(VkQueryPool qp, bool* timed);
    bool aniso_ = false;
    float max_aniso_ = 1.0f;
    gfx::NvQuality quality_;
    // Render-target size for a guest surface at the current scale (clamped to 1..4096).
    int scaled(int guest) const;
    VkResult fatal_ = VK_SUCCESS, inject_ = VK_SUCCESS;
    Img dummy_;
    // Render targets and zeta buffers are keyed by guest offset and guest size: titles reuse one offset at several
    // sizes within a frame (an effect chain), and re-creating the image on every size change waited for the GPU each
    // time (amendment 9).
    static std::uint64_t skey(std::uint32_t offset, int w, int h) {
        return static_cast<std::uint64_t>(offset) << 26 ^ static_cast<std::uint64_t>(w & 0x1FFF) << 13 ^
               static_cast<std::uint64_t>(h & 0x1FFF);
    }
    std::map<std::uint64_t, Img> targets_;
    std::map<std::uint64_t, Img> mstargets_;   // multisampled colour, per colour offset (MSAA on)
    VkSampleCountFlagBits samples_ = VK_SAMPLE_COUNT_1_BIT;   // from quality_.msaa and the device limits
    VkSampleCountFlags ms_supported_ = VK_SAMPLE_COUNT_1_BIT;
    std::map<std::uint64_t, Img> zetas_;
    Img present_[kPresentImages];
    std::uint64_t present_seq_ = 0;
    bool copy_to_buffer(Img& im, gfx::Image* out);
    std::map<PipeKey, VkPipeline> pipes_;
    std::map<std::uint32_t, VkSampler> samplers_;
    std::unordered_map<std::uint64_t, Img> textures_;
    std::uint64_t submits_ = 0;
};

}  // namespace ngb::pgraph
