// SPDX-License-Identifier: GPL-3.0-or-later
// Host stand-in for deko3d on Vulkan (deko3d.h, dkshim.hpp; docs/research/DEKO3D-SHIM.md). Test and harness builds
// only. What it models, as deko3d documents it: memory blocks with CPU and GPU addresses (every buffer the GPU reads
// is named by a GPU address and resolved here, bounds-checked), images placed in image memory blocks (reusing the
// memory kills the old image), descriptor sets that are plain memory the GPU reads (with a descriptor cache that only
// a DkInvalidateFlags_Descriptors barrier drops), command lists that stay valid until dkCmdBufClear, per-draw state
// with no pipeline objects (the shim builds and caches VkPipelines behind it), queues that run asynchronously until
// dkQueueWaitIdle. Errors go to the device's cbDebug, as deko3d reports them.
// What it cannot model: DKSH code (the SPIR-V of the same GLSL runs instead), Maxwell image layouts and sizes, the
// driver's own validation, timing, memory limits.
#include "deko3d.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../vk_loader.hpp"
#include "dkshim.hpp"
#include "dkshim_clear_frag_spv.h"
#include "dkshim_clear_vert_spv.h"
#include "spirv_reflect.hpp"

using namespace ngb::dkshim;

namespace {

#define DKSHIM_VK_GLOBAL(X) X(vkCreateInstance) X(vkEnumerateInstanceExtensionProperties) X(vkEnumerateInstanceLayerProperties)
#define DKSHIM_VK_INSTANCE(X)                                                                                                \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFormatProperties) X(vkGetPhysicalDeviceFeatures)             \
    X(vkEnumerateDeviceExtensionProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr)
#define DKSHIM_VK_DEVICE(X)                                                                                                  \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkDeviceWaitIdle) X(vkCreateBuffer)       \
    X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory)           \
    X(vkMapMemory) X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory)                  \
    X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateSampler) X(vkDestroySampler) X(vkCreateShaderModule)                \
    X(vkDestroyShaderModule) X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreatePipelineLayout)        \
    X(vkDestroyPipelineLayout) X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) X(vkCreateDescriptorPool)                   \
    X(vkDestroyDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreateCommandPool)                 \
    X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCmdBeginRendering) \
    X(vkCmdEndRendering) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdBindVertexBuffers)     \
    X(vkCmdBindIndexBuffer) X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdSetViewport) X(vkCmdSetScissor)                          \
    X(vkCmdSetBlendConstants) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) X(vkCmdSetStencilReference)         \
    X(vkCmdClearAttachments) X(vkCmdPipelineBarrier) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) X(vkCmdBlitImage) X(vkCmdResolveImage) X(vkCmdSetDepthBias) X(vkCmdCopyImage)  \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkGetFenceStatus) X(vkCreateQueryPool) X(vkDestroyQueryPool)   \
    X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp) X(vkGetQueryPoolResults) X(vkCmdFillBuffer)

struct Vk {
#define DKSHIM_DECL(f) PFN_##f f = nullptr;
    DKSHIM_VK_GLOBAL(DKSHIM_DECL) DKSHIM_VK_INSTANCE(DKSHIM_DECL) DKSHIM_VK_DEVICE(DKSHIM_DECL)
#undef DKSHIM_DECL
};

constexpr char kTag[8] = {'N', 'G', 'B', 'S', 'H', 'I', 'M', 0};
constexpr std::uint32_t kCodeMagic = 0x43424750;   // "PGBC"
constexpr std::uint32_t kImgDescMagic = 0x4D494B44, kSmpDescMagic = 0x4D534B44;   // "DKIM", "DKSM"
constexpr std::uint32_t kPushBytes = 128;          // the Vulkan minimum maxPushConstantsSize
constexpr int kSlots = 32;

struct ProgramEntry {
    Program p;
    Reflection refl;
    std::uint64_t serial = 0;
};

struct Global {
    std::mutex mu;
    std::map<std::string, ProgramEntry> programs;
    std::uint64_t program_serial = 0;
    PFN_vkGetInstanceProcAddr loader = nullptr;
    Stats stats;
};
Global& g() {
    static Global gl;
    return gl;
}

bool is_depth(DkImageFormat f) { return f == DkImageFormat_Z16 || f == DkImageFormat_Z24S8; }
std::uint32_t texel_bytes(DkImageFormat f) { return f == DkImageFormat_Z16 ? 2 : 4; }
bool is_bc(DkImageFormat f) { return f == DkImageFormat_RGBA_BC1 || f == DkImageFormat_RGBA_BC2 || f == DkImageFormat_RGBA_BC3; }

struct ImageObj {
    std::uint64_t id = 0;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkFormat vk_format = VK_FORMAT_UNDEFINED;
    DkImageFormat format = DkImageFormat_None;
    std::uint32_t w = 0, h = 0, mips = 1, flags = 0, samples = 1;
    std::uint64_t block = 0, offset = 0, size = 0;
    bool alive = true;
    std::string dead_why;
    std::map<std::uint32_t, VkImageView> views;   // key: base mip | count << 8 | sampled-depth << 16
};

struct ShaderObj {
    std::string name;
    Stage stage = Stage::Vertex;
    std::vector<std::int32_t> spec;
    std::uint64_t id = 0;
};

// One recorded command. Views are resolved to image ids when recorded (deko3d encodes the image's address then).
enum class Op : std::uint8_t {
    Barrier, Shaders, Ubo, Ssbo, Textures, ImageSet, SamplerSet, Targets, Raster, Color, ColorWrite, Blend, DepthStencil,
    Attribs, VtxBufState, VtxBufs, IdxBuf, Viewport, Scissor, BlendConst, Stencil, ClearColor, ClearZs, Draw, DrawIndexed,
    Blit, CopyToImage, CopyToBuffer, Report, Multisample, DepthBias, Resolve, CopyImage,
};
struct ViewRef {
    std::uint64_t image = 0;
    std::uint32_t mip = 0, mips = 0;
};
struct Cmd {
    Op op{};
    std::uint32_t a = 0, b = 0, c = 0, d = 0, e = 0;
    std::int32_t f = 0;
    std::uint64_t addr = 0;
    float fl[6] = {};
    ViewRef v0, v1;
    std::vector<std::uint8_t> blob;
};
template <class T>
std::vector<std::uint8_t> bytes_of(const T* p, std::size_t n) {
    std::vector<std::uint8_t> b(sizeof(T) * n);
    if (n) std::memcpy(b.data(), p, b.size());
    return b;
}
template <class T>
const T* as(const Cmd& c) {
    return reinterpret_cast<const T*>(c.blob.data());
}

struct CmdListObj {
    std::vector<Cmd> cmds;
    DkCmdBuf owner = nullptr;
    bool cleared = false;
};

struct Submission {
    std::uint64_t serial = 0;   // 1, 2, ... in submission order
    VkFence fence = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    std::vector<VkDescriptorPool> desc_pools;
    std::set<std::uint64_t> blocks;
    // Counter reports: where each goes (a CPU-visible block's bytes) and its timestamp query; filled in at retire.
    VkQueryPool queries = VK_NULL_HANDLE;
    struct Report { std::uint8_t* dst = nullptr; std::uint32_t query = 0; std::uint32_t type = 0; };
    std::vector<Report> reports;
};

struct PairLayout {
    VkDescriptorSetLayout set = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    std::map<std::uint32_t, std::pair<ResKind, VkShaderStageFlags>> bindings;
    VkShaderStageFlags push_stages = 0;
};

struct Bound {
    Bound() {
        dkRasterizerStateDefaults(&raster);
        dkColorStateDefaults(&color_state);
        dkColorWriteStateDefaults(&write);
        dkBlendStateDefaults(&blend);
        dkDepthStencilStateDefaults(&ds);
    }
    const ShaderObj* vs = nullptr;
    const ShaderObj* fs = nullptr;
    DkBufExtents ubo[2][kSlots] = {};
    DkBufExtents ssbo[2][kSlots] = {};
    DkResHandle tex[2][kSlots] = {};
    bool tex_set[2][kSlots] = {};
    DkGpuAddr img_set = 0, smp_set = 0;
    std::uint32_t img_count = 0, smp_count = 0;
    std::uint64_t color = 0, zs = 0;
    std::uint32_t color_mip = 0, zs_mip = 0;
    DkRasterizerState raster{};
    DkColorState color_state{};
    DkMultisampleState ms{};
    float bias[3] = {0, 0, 0};   // constant, clamp, slope
    DkColorWriteState write{};
    DkBlendState blend{};
    DkDepthStencilState ds{};
    std::vector<DkVtxAttribState> attribs;
    std::vector<DkVtxBufferState> vbstate;
    DkBufExtents vb[16] = {};
    DkIdxFormat idx_fmt = DkIdxFormat_Uint32;
    DkGpuAddr idx = 0;
    DkViewport viewport{};
    DkScissor scissor{0, 0, 0x7FFFFFFF, 0x7FFFFFFF};
    float blend_const[4] = {};
    std::uint8_t st_mask = 0xFF, st_ref = 0, st_func = 0xFF;
};

}  // namespace

struct tag_DkMemBlock {
    DkDevice dev = nullptr;
    std::uint64_t id = 0;
    std::uint32_t size = 0, flags = 0;
    DkGpuAddr gpu = 0;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    std::uint8_t* cpu = nullptr;
};

struct tag_DkCmdBuf {
    DkDevice dev = nullptr;
    void* user = nullptr;
    DkCmdBufAddMemFunc add_mem = nullptr;
    bool adding = false;
    std::shared_ptr<CmdListObj> cur;
    std::vector<std::shared_ptr<CmdListObj>> lists;
    std::uint64_t mem_bytes = 0, used_bytes = 0;
};

struct tag_DkQueue {
    DkDevice dev = nullptr;
    bool error = false;
    std::unique_ptr<Bound> bound;   // GPU state: it persists from one command list to the next
};

struct tag_DkSwapchain {
    DkDevice dev = nullptr;
    std::vector<std::uint64_t> images;
    std::uint32_t next = 0;
};

struct tag_DkDevice {
    Vk vk;
    void* user = nullptr;
    DkDebugFunc cb = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    PFN_vkDestroyDebugUtilsMessengerEXT destroy_messenger = nullptr;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    std::uint32_t family = 0;
    VkPhysicalDeviceMemoryProperties memprops{};
    VkPhysicalDeviceLimits limits{};
    VkFormat z24 = VK_FORMAT_D24_UNORM_S8_UINT;
    bool bias_clamp = false;   // depthBiasClamp feature
    float ts_period = 0;   // ns per timestamp tick; 0: no graphics timestamps
    bool bc = false;
    DkQueue queue_obj = nullptr;
    DkGpuAddr next_gpu = 0x1000000000ull;
    std::uint64_t next_id = 1;
    std::map<DkGpuAddr, DkMemBlock> by_addr;
    std::map<std::uint64_t, DkMemBlock> blocks;
    std::map<std::uint64_t, std::unique_ptr<ImageObj>> images;
    std::map<std::uint64_t, ShaderObj> shaders;
    std::map<std::string, VkShaderModule> modules;   // key: program name (serial)
    std::map<std::string, PairLayout> layouts;
    std::map<std::string, VkPipeline> pipelines;
    std::map<std::string, VkSampler> samplers;
    std::map<DkGpuAddr, std::array<std::uint32_t, 8>> desc_cache;   // what the GPU's descriptor cache holds
    std::vector<Submission> pending;
    std::uint64_t submitted = 0;   // submissions so far (Submission::serial of the newest)
    std::vector<CmdListObj*> live_lists;
    std::unique_ptr<ImageObj> dummy;   // bound where a texture handle names a never-initialised descriptor
};

namespace {

void report(DkDevice d, DkResult r, const char* ctx, const std::string& msg) {
    {
        std::lock_guard<std::mutex> lk(g().mu);
        ++g().stats.errors;
        g().stats.last_error = std::string(ctx) + ": " + msg;
    }
    if (d && d->queue_obj) d->queue_obj->error = true;
    if (d && d->cb)
        d->cb(d->user, ctx, r, msg.c_str());
    else
        std::fprintf(stderr, "dkshim: %s: %s\n", ctx, msg.c_str());
}
bool make_vk_image(DkDevice d, ImageObj* im);
void bump(std::uint64_t Stats::*f, std::uint64_t n = 1) {
    std::lock_guard<std::mutex> lk(g().mu);
    g().stats.*f += n;
}

std::uint32_t find_memory(DkDevice d, std::uint32_t bits, VkMemoryPropertyFlags want) {
    for (std::uint32_t i = 0; i < d->memprops.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (d->memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

VkFormat vk_format(DkDevice d, DkImageFormat f) {
    switch (f) {
    case DkImageFormat_RGBA8_Unorm: return VK_FORMAT_R8G8B8A8_UNORM;
    case DkImageFormat_RGBA8_Snorm: return VK_FORMAT_R8G8B8A8_SNORM;
    case DkImageFormat_BGRA8_Unorm: return VK_FORMAT_B8G8R8A8_UNORM;
    case DkImageFormat_Z16: return VK_FORMAT_D16_UNORM;
    case DkImageFormat_Z24S8: return d->z24;
    case DkImageFormat_RGBA_BC1: return d->bc ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK : VK_FORMAT_UNDEFINED;
    case DkImageFormat_RGBA_BC2: return d->bc ? VK_FORMAT_BC2_UNORM_BLOCK : VK_FORMAT_UNDEFINED;
    case DkImageFormat_RGBA_BC3: return d->bc ? VK_FORMAT_BC3_UNORM_BLOCK : VK_FORMAT_UNDEFINED;
    default: return VK_FORMAT_UNDEFINED;
    }
}
VkImageAspectFlags aspects(VkFormat f) {
    if (f == VK_FORMAT_D16_UNORM) return VK_IMAGE_ASPECT_DEPTH_BIT;
    if (f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT) return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    return VK_IMAGE_ASPECT_COLOR_BIT;
}

// A GPU address range inside one live memory block: the block and the offset, or null (reported).
DkMemBlock resolve(DkDevice d, DkGpuAddr a, std::uint64_t size, const char* what, std::uint64_t* off) {
    auto it = d->by_addr.upper_bound(a);
    if (it != d->by_addr.begin()) {
        --it;
        DkMemBlock m = it->second;
        if (a >= m->gpu && a - m->gpu + size <= m->size) {
            *off = a - m->gpu;
            return m;
        }
    }
    char t[160];
    std::snprintf(t, sizeof t, "%s at GPU address 0x%llx (+%llu bytes) is outside every live memory block", what,
                  static_cast<unsigned long long>(a), static_cast<unsigned long long>(size));
    report(d, DkResult_BadInput, "address", t);
    return nullptr;
}

ImageObj* image_of(DkDevice d, std::uint64_t id, const char* what) {
    auto it = d->images.find(id);
    if (it == d->images.end()) {
        report(d, DkResult_BadInput, what, "image not initialised (dkImageInitialize)");
        return nullptr;
    }
    if (!it->second->alive) {
        report(d, DkResult_BadState, what, "image used after its memory was " + it->second->dead_why);
        return nullptr;
    }
    return it->second.get();
}

VkImageView view_of(DkDevice d, ImageObj* im, std::uint32_t mip, std::uint32_t mips, bool sample) {
    if (mips == 0) mips = im->mips - std::min(mip, im->mips - 1);
    const bool depth_only = sample && aspects(im->vk_format) != VK_IMAGE_ASPECT_COLOR_BIT;
    const std::uint32_t key = mip | mips << 8 | (depth_only ? 1u << 16 : 0u);
    auto it = im->views.find(key);
    if (it != im->views.end()) return it->second;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = im->vk_format;
    vi.subresourceRange = {depth_only ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : aspects(im->vk_format), mip, mips, 0, 1};
    VkImageView v = VK_NULL_HANDLE;
    if (d->vk.vkCreateImageView(d->device, &vi, nullptr, &v) != VK_SUCCESS) {
        report(d, DkResult_Fail, "image view", "vkCreateImageView failed");
        return VK_NULL_HANDLE;
    }
    im->views.emplace(key, v);
    return v;
}

void destroy_image(DkDevice d, ImageObj* im) {
    for (auto& kv : im->views) d->vk.vkDestroyImageView(d->device, kv.second, nullptr);
    im->views.clear();
    if (im->image) d->vk.vkDestroyImage(d->device, im->image, nullptr);
    if (im->mem) d->vk.vkFreeMemory(d->device, im->mem, nullptr);
    im->image = VK_NULL_HANDLE;
    im->mem = VK_NULL_HANDLE;
}

// Finished submissions give back their pools; `wait`: all of them.
void retire(DkDevice d, bool wait) {
    for (auto it = d->pending.begin(); it != d->pending.end();) {
        if (wait) d->vk.vkWaitForFences(d->device, 1, &it->fence, VK_TRUE, UINT64_MAX);
        if (d->vk.vkGetFenceStatus(d->device, it->fence) != VK_SUCCESS) {
            ++it;
            continue;
        }
        if (!it->reports.empty()) {
            std::vector<std::uint64_t> t(it->reports.size(), 0);
            if (it->queries)
                d->vk.vkGetQueryPoolResults(d->device, it->queries, 0, static_cast<std::uint32_t>(t.size()), t.size() * 8, t.data(), 8,
                                            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            for (std::size_t i = 0; i < it->reports.size(); ++i) {
                const double ns = double(t[i]) * d->ts_period;
                const std::uint64_t v[2] = {0, static_cast<std::uint64_t>(ns * 384.0 / 625.0)};
                std::memcpy(it->reports[i].dst, v, 16);
            }
        }
        if (it->queries) d->vk.vkDestroyQueryPool(d->device, it->queries, nullptr);
        d->vk.vkDestroyFence(d->device, it->fence, nullptr);
        d->vk.vkDestroyCommandPool(d->device, it->pool, nullptr);
        for (VkDescriptorPool p : it->desc_pools) d->vk.vkDestroyDescriptorPool(d->device, p, nullptr);
        it = d->pending.erase(it);
    }
}

VkShaderModule module_of(DkDevice d, const ProgramEntry& pe) {
    const std::string key = pe.p.name + "#" + std::to_string(pe.serial);
    auto it = d->modules.find(key);
    if (it != d->modules.end()) return it->second;
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = pe.p.spirv.size() * 4;
    ci.pCode = pe.p.spirv.data();
    VkShaderModule m = VK_NULL_HANDLE;
    if (d->vk.vkCreateShaderModule(d->device, &ci, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    d->modules.emplace(key, m);
    return m;
}

// ------------------------------------------------------------------------------------------------- replay state


int stage_index(DkStage s) { return s == DkStage_Fragment ? 1 : 0; }

VkBlendFactor vk_blend(DkBlendFactor f) {
    switch (f) {
    case DkBlendFactor_Zero: return VK_BLEND_FACTOR_ZERO;
    case DkBlendFactor_One: return VK_BLEND_FACTOR_ONE;
    case DkBlendFactor_SrcColor: return VK_BLEND_FACTOR_SRC_COLOR;
    case DkBlendFactor_InvSrcColor: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case DkBlendFactor_SrcAlpha: return VK_BLEND_FACTOR_SRC_ALPHA;
    case DkBlendFactor_InvSrcAlpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case DkBlendFactor_DstAlpha: return VK_BLEND_FACTOR_DST_ALPHA;
    case DkBlendFactor_InvDstAlpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case DkBlendFactor_DstColor: return VK_BLEND_FACTOR_DST_COLOR;
    case DkBlendFactor_InvDstColor: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case DkBlendFactor_SrcAlphaSaturate: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case DkBlendFactor_Src1Color: return VK_BLEND_FACTOR_SRC1_COLOR;
    case DkBlendFactor_InvSrc1Color: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case DkBlendFactor_Src1Alpha: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case DkBlendFactor_InvSrc1Alpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case DkBlendFactor_ConstColor: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case DkBlendFactor_InvConstColor: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case DkBlendFactor_ConstAlpha: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case DkBlendFactor_InvConstAlpha: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    }
    return VK_BLEND_FACTOR_ONE;
}
VkBlendOp vk_blend_op(DkBlendOp o) {
    switch (o) {
    case DkBlendOp_Sub: return VK_BLEND_OP_SUBTRACT;
    case DkBlendOp_RevSub: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case DkBlendOp_Min: return VK_BLEND_OP_MIN;
    case DkBlendOp_Max: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}
VkCompareOp vk_compare(DkCompareOp c) { return static_cast<VkCompareOp>(std::clamp(static_cast<int>(c), 1, 8) - 1); }
VkStencilOp vk_stencil(DkStencilOp o) { return static_cast<VkStencilOp>(std::clamp(static_cast<int>(o), 1, 8) - 1); }
VkCullModeFlags vk_cull(DkFace f) {
    switch (f) {
    case DkFace_Front: return VK_CULL_MODE_FRONT_BIT;
    case DkFace_Back: return VK_CULL_MODE_BACK_BIT;
    case DkFace_FrontAndBack: return VK_CULL_MODE_FRONT_AND_BACK;
    default: return VK_CULL_MODE_NONE;
    }
}
VkPrimitiveTopology vk_topology(DkPrimitive p) {
    switch (p) {
    case DkPrimitive_Points: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case DkPrimitive_Lines: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case DkPrimitive_LineStrip: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case DkPrimitive_TriangleStrip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    case DkPrimitive_TriangleFan: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}
VkFormat vk_attrib(const DkVtxAttribState& a) {
    if (a.type == DkVtxAttribType_Float) {
        switch (a.size) {
        case DkVtxAttribSize_1x32: return VK_FORMAT_R32_SFLOAT;
        case DkVtxAttribSize_2x32: return VK_FORMAT_R32G32_SFLOAT;
        case DkVtxAttribSize_3x32: return VK_FORMAT_R32G32B32_SFLOAT;
        case DkVtxAttribSize_4x32: return VK_FORMAT_R32G32B32A32_SFLOAT;
        default: break;
        }
    }
    if (a.size == DkVtxAttribSize_4x8 && a.type == DkVtxAttribType_Unorm) return a.isBgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    if (a.size == DkVtxAttribSize_1x32 && a.type == DkVtxAttribType_Uint) return VK_FORMAT_R32_UINT;
    return VK_FORMAT_UNDEFINED;
}
VkFilter vk_filter(std::uint32_t f) { return f == DkFilter_Linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST; }
VkSamplerAddressMode vk_wrap(std::uint32_t w) {
    switch (w) {
    case DkWrapMode_MirroredRepeat: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case DkWrapMode_ClampToEdge:
    case DkWrapMode_Clamp: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case DkWrapMode_ClampToBorder: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}

class Replay {
public:
    Replay(DkDevice d, VkCommandBuffer cb, Submission* sub, Bound& state) : d_(d), cb_(cb), sub_(sub), b_(state) {}

    void run(const CmdListObj& list) {
        for (const Cmd& c : list.cmds) {
            if (d_->queue_obj->error) break;
            step(c);
        }
        end_rendering();
        // Host reads of what the GPU wrote (readbacks into CPU-visible blocks) after the fence.
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        d_->vk.vkCmdPipelineBarrier(cb_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }

private:
    void step(const Cmd& c) {
        Bound& b = b_;
        switch (c.op) {
        case Op::Barrier:
            full_barrier();
            if (c.b & DkInvalidateFlags_Image) written_.clear();
            if (c.b & DkInvalidateFlags_Descriptors) d_->desc_cache.clear();
            bump(&Stats::barriers);
            break;
        case Op::Shaders:
            for (std::size_t i = 0; i + 8 <= c.blob.size(); i += 8) {
                std::uint64_t id;
                std::memcpy(&id, c.blob.data() + i, 8);
                auto it = d_->shaders.find(id);
                if (it == d_->shaders.end()) {
                    report(d_, DkResult_BadInput, "dkCmdBufBindShaders", "shader not initialised");
                    continue;
                }
                (it->second.stage == Stage::Fragment ? b.fs : b.vs) = &it->second;
            }
            break;
        case Op::Ubo:
        case Op::Ssbo: {
            auto* ext = as<DkBufExtents>(c);
            const std::size_t n = c.blob.size() / sizeof(DkBufExtents);
            auto& dst = c.op == Op::Ubo ? b.ubo[c.a] : b.ssbo[c.a];
            for (std::size_t i = 0; i < n && c.b + i < kSlots; ++i) dst[c.b + i] = ext[i];
            break;
        }
        case Op::Textures: {
            auto* h = as<DkResHandle>(c);
            const std::size_t n = c.blob.size() / sizeof(DkResHandle);
            for (std::size_t i = 0; i < n && c.b + i < kSlots; ++i) {
                b.tex[c.a][c.b + i] = h[i];
                b.tex_set[c.a][c.b + i] = true;
            }
            break;
        }
        case Op::ImageSet: b.img_set = c.addr, b.img_count = c.a; break;
        case Op::SamplerSet: b.smp_set = c.addr, b.smp_count = c.a; break;
        case Op::Targets:
            end_rendering();
            b.color = c.v0.image;
            b.color_mip = c.v0.mip;
            b.zs = c.v1.image;
            b.zs_mip = c.v1.mip;
            break;
        case Op::Raster: b.raster = *as<DkRasterizerState>(c); break;
        case Op::Color: b.color_state = *as<DkColorState>(c); break;
        case Op::Multisample: b.ms = *as<DkMultisampleState>(c); break;
        case Op::DepthBias: std::memcpy(b.bias, c.fl, sizeof b.bias); break;
        case Op::Resolve: resolve_cmd(c); break;
        case Op::CopyImage: copy_image(c); break;
        case Op::ColorWrite: b.write = *as<DkColorWriteState>(c); break;
        case Op::Blend:
            if (c.a == 0 && !c.blob.empty()) b.blend = *as<DkBlendState>(c);
            break;
        case Op::DepthStencil: b.ds = *as<DkDepthStencilState>(c); break;
        case Op::Attribs:
            b.attribs.assign(as<DkVtxAttribState>(c), as<DkVtxAttribState>(c) + c.blob.size() / sizeof(DkVtxAttribState));
            break;
        case Op::VtxBufState:
            b.vbstate.assign(as<DkVtxBufferState>(c), as<DkVtxBufferState>(c) + c.blob.size() / sizeof(DkVtxBufferState));
            break;
        case Op::VtxBufs: {
            auto* ext = as<DkBufExtents>(c);
            for (std::size_t i = 0; i < c.blob.size() / sizeof(DkBufExtents) && c.a + i < 16; ++i) b.vb[c.a + i] = ext[i];
            break;
        }
        case Op::IdxBuf: b.idx_fmt = static_cast<DkIdxFormat>(c.a), b.idx = c.addr; break;
        case Op::Viewport:
            if (c.a == 0) std::memcpy(&b.viewport, c.fl, sizeof b.viewport);
            break;
        case Op::Scissor:
            if (c.a == 0) b.scissor = DkScissor{c.b, c.c, c.d, c.e};
            break;
        case Op::BlendConst: std::memcpy(b.blend_const, c.fl, sizeof b.blend_const); break;
        case Op::Stencil: b.st_mask = static_cast<std::uint8_t>(c.b), b.st_ref = static_cast<std::uint8_t>(c.c), b.st_func = static_cast<std::uint8_t>(c.d); break;
        case Op::ClearColor: clear_color(c); break;
        case Op::ClearZs: clear_zs(c); break;
        case Op::Draw:
        case Op::DrawIndexed: draw(c); break;
        case Op::Blit: blit(c); break;
        case Op::CopyToImage:
        case Op::CopyToBuffer: copy(c); break;
        case Op::Report: report_cmd(c); break;
        }
    }

    // dkCmdBufReportCounter / dkCmdBufReportValue: a = 0 counter (b = type), 1 value (b = value).
    void report_cmd(const Cmd& c) {
        std::uint64_t off = 0;
        DkMemBlock m = resolve(d_, c.addr, c.a ? 4 : 16, "counter report", &off);
        if (!m || !m->buf) return;
        note_block(m->id);
        if (c.a == 1) {   // a value: written by the GPU in order
            end_rendering();
            d_->vk.vkCmdFillBuffer(cb_, m->buf, off, 4, c.b);
            return;
        }
        if (!m->cpu) return report(d_, DkResult_BadInput, "dkCmdBufReportCounter", "report into a block the CPU cannot read");
        if (c.b != DkCounter_Timestamp && c.b != DkCounter_TimestampPipelineTop)
            return report(d_, DkResult_NotImplemented, "dkCmdBufReportCounter", "timestamps only");
        Submission::Report r;
        r.dst = m->cpu + off;
        r.type = c.b;
        if (d_->ts_period > 0) {
            if (!sub_->queries) {
                VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
                qi.queryCount = kMaxReports;
                d_->vk.vkCreateQueryPool(d_->device, &qi, nullptr, &sub_->queries);
                end_rendering();
                d_->vk.vkCmdResetQueryPool(cb_, sub_->queries, 0, kMaxReports);
            }
            if (sub_->reports.size() >= kMaxReports) return report(d_, DkResult_OutOfMemory, "dkCmdBufReportCounter", "too many reports in one list");
            r.query = static_cast<std::uint32_t>(sub_->reports.size());
            d_->vk.vkCmdWriteTimestamp(cb_, c.b == DkCounter_TimestampPipelineTop ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                                      sub_->queries, r.query);
        }
        sub_->reports.push_back(r);
    }
    static constexpr std::uint32_t kMaxReports = 4096;

    void full_barrier() {
        end_rendering();
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT,
                           VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
        d_->vk.vkCmdPipelineBarrier(cb_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    }
    void end_rendering() {
        if (rendering_) d_->vk.vkCmdEndRendering(cb_);
        rendering_ = false;
    }
    void note_block(std::uint64_t id) { sub_->blocks.insert(id); }

    // Starts dynamic rendering on the bound targets. False: no colour target (reported).
    bool begin_rendering(ImageObj** color, ImageObj** zs) {
        *color = b_.color ? image_of(d_, b_.color, "render target") : nullptr;
        *zs = b_.zs ? image_of(d_, b_.zs, "depth target") : nullptr;
        if (!*color) {
            if (!b_.color) report(d_, DkResult_BadState, "draw", "no render target bound (dkCmdBufBindRenderTargets)");
            return false;
        }
        if (b_.zs && !*zs) return false;
        note_block((*color)->block);
        if (*zs) note_block((*zs)->block);
        if (*zs && (*zs)->samples != (*color)->samples) {
            report(d_, DkResult_BadInput, "dkCmdBufBindRenderTargets", "colour and depth targets have different sample counts");
            return false;
        }
        samples_ = (*color)->samples;
        if (rendering_) return true;
        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = view_of(d_, *color, b_.color_mip, 1, false);
        ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingAttachmentInfo za = ca;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {std::max(1u, (*color)->w >> b_.color_mip), std::max(1u, (*color)->h >> b_.color_mip)}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;
        if (*zs) {
            za.imageView = view_of(d_, *zs, b_.zs_mip, 1, false);
            if ((*zs)->w < (*color)->w || (*zs)->h < (*color)->h) {
                report(d_, DkResult_BadInput, "dkCmdBufBindRenderTargets", "depth target smaller than the colour target");
                return false;
            }
            ri.pDepthAttachment = &za;
            if (aspects((*zs)->vk_format) & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &za;
        }
        d_->vk.vkCmdBeginRendering(cb_, &ri);
        rendering_ = true;
        return true;
    }
    VkRect2D clip_scissor(const ImageObj* color) const {
        const std::uint32_t w = std::max(1u, color->w >> b_.color_mip), h = std::max(1u, color->h >> b_.color_mip);
        const std::uint32_t x0 = std::min(b_.scissor.x, w), y0 = std::min(b_.scissor.y, h);
        const std::uint32_t x1 = static_cast<std::uint32_t>(std::min<std::uint64_t>(std::uint64_t(b_.scissor.x) + b_.scissor.width, w));
        const std::uint32_t y1 = static_cast<std::uint32_t>(std::min<std::uint64_t>(std::uint64_t(b_.scissor.y) + b_.scissor.height, h));
        return VkRect2D{{static_cast<std::int32_t>(x0), static_cast<std::int32_t>(y0)}, {x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0}};
    }

    void clear_color(const Cmd& c) {
        ImageObj* color = nullptr;
        ImageObj* zs = nullptr;
        if (c.a != 0) return report(d_, DkResult_NotImplemented, "dkCmdBufClearColor", "only target 0");
        if (!begin_rendering(&color, &zs)) return;
        const VkRect2D r = clip_scissor(color);
        written_.insert(color->id);
        bump(&Stats::clears);
        if (r.extent.width == 0 || r.extent.height == 0 || (c.b & 0xF) == 0) return;
        if ((c.b & 0xF) == 0xF) {
            VkClearAttachment at{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
            std::memcpy(at.clearValue.color.float32, c.fl, 16);
            const VkClearRect cr{r, 0, 1};
            d_->vk.vkCmdClearAttachments(cb_, 1, &at, 1, &cr);
            return;
        }
        // A channel mask: Vulkan clears ignore write masks, so draw a full-target triangle with the mask instead.
        VkPipeline p = clear_pipeline(color->vk_format, zs ? zs->vk_format : VK_FORMAT_UNDEFINED, c.b & 0xF);
        if (!p) return;
        d_->vk.vkCmdBindPipeline(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        const VkViewport vp{0, 0, static_cast<float>(color->w), static_cast<float>(color->h), 0, 1};
        d_->vk.vkCmdSetViewport(cb_, 0, 1, &vp);
        d_->vk.vkCmdSetScissor(cb_, 0, 1, &r);
        d_->vk.vkCmdPushConstants(cb_, clear_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, c.fl);
        d_->vk.vkCmdDraw(cb_, 3, 1, 0, 0);
    }

    void clear_zs(const Cmd& c) {
        ImageObj* color = nullptr;
        ImageObj* zs = nullptr;
        if (!begin_rendering(&color, &zs)) return;
        if (!zs) return report(d_, DkResult_BadState, "dkCmdBufClearDepthStencil", "no depth target bound");
        const bool depth = c.a != 0, stencil = c.b != 0;
        if (stencil && c.b != 0xFF) return report(d_, DkResult_NotImplemented, "dkCmdBufClearDepthStencil", "partial stencil mask");
        const bool has_stencil = aspects(zs->vk_format) & VK_IMAGE_ASPECT_STENCIL_BIT;
        VkClearAttachment at{};
        at.aspectMask = (depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil && has_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        at.clearValue.depthStencil = {c.fl[0], c.c};
        const VkRect2D r = clip_scissor(color);
        written_.insert(zs->id);
        bump(&Stats::clears);
        if (!at.aspectMask || r.extent.width == 0 || r.extent.height == 0) return;
        const VkClearRect cr{r, 0, 1};
        d_->vk.vkCmdClearAttachments(cb_, 1, &at, 1, &cr);
    }

    VkPipeline clear_pipeline(VkFormat color, VkFormat zs, std::uint32_t mask) {
        if (!clear_layout_) {
            auto it = d_->layouts.find("#clear");
            if (it == d_->layouts.end()) {
                PairLayout pl;
                VkPushConstantRange pr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
                VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                li.pushConstantRangeCount = 1;
                li.pPushConstantRanges = &pr;
                d_->vk.vkCreatePipelineLayout(d_->device, &li, nullptr, &pl.layout);
                it = d_->layouts.emplace("#clear", pl).first;
            }
            clear_layout_ = it->second.layout;
        }
        const std::string key = "#clear/" + std::to_string(color) + "/" + std::to_string(zs) + "/" + std::to_string(mask) + "/" +
                                std::to_string(samples_);
        auto it = d_->pipelines.find(key);
        if (it != d_->pipelines.end()) return it->second;
        ProgramEntry vs, fs;
        vs.p.name = "#clear.vert";
        vs.p.spirv.assign(kDkshimClearVertSpv, kDkshimClearVertSpv + sizeof kDkshimClearVertSpv / 4);
        fs.p.name = "#clear.frag";
        fs.p.spirv.assign(kDkshimClearFragSpv, kDkshimClearFragSpv + sizeof kDkshimClearFragSpv / 4);
        VkPipeline p = build_pipeline(module_of(d_, vs), module_of(d_, fs), nullptr, nullptr, clear_layout_, color, zs, mask, true);
        d_->pipelines.emplace(key, p);
        return p;
    }

    // ---- draws

    const PairLayout* pair_layout(const ProgramEntry& vs, const ProgramEntry& fs) {
        const std::string key = vs.p.name + "#" + std::to_string(vs.serial) + "|" + fs.p.name + "#" + std::to_string(fs.serial);
        auto it = d_->layouts.find(key);
        if (it != d_->layouts.end()) return &it->second;
        PairLayout pl;
        std::vector<VkDescriptorSetLayoutBinding> lb;
        for (const ProgramEntry* pe : {&vs, &fs}) {
            const VkShaderStageFlags sf = pe == &vs ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
            for (const auto& kv : pe->refl.bindings) {
                auto& slot = pl.bindings[kv.first];
                if (slot.second && slot.first != kv.second) {
                    report(d_, DkResult_BadInput, "programs", "binding " + std::to_string(kv.first) + " has two kinds in " + key);
                    return nullptr;
                }
                slot.first = kv.second;
                slot.second |= sf;
            }
            if (pe->refl.push_constants) pl.push_stages |= sf;
        }
        for (const auto& kv : pl.bindings) {
            VkDescriptorSetLayoutBinding x{};
            x.binding = kv.first;
            x.descriptorCount = 1;
            x.stageFlags = kv.second.second;
            x.descriptorType = kv.second.first == ResKind::Uniform   ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                               : kv.second.first == ResKind::Storage ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
                                                                     : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            lb.push_back(x);
        }
        VkDescriptorSetLayoutCreateInfo si{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        si.bindingCount = static_cast<std::uint32_t>(lb.size());
        si.pBindings = lb.data();
        d_->vk.vkCreateDescriptorSetLayout(d_->device, &si, nullptr, &pl.set);
        VkPushConstantRange pr{pl.push_stages, 0, kPushBytes};
        VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        li.setLayoutCount = 1;
        li.pSetLayouts = &pl.set;
        li.pushConstantRangeCount = pl.push_stages ? 1 : 0;
        li.pPushConstantRanges = &pr;
        d_->vk.vkCreatePipelineLayout(d_->device, &li, nullptr, &pl.layout);
        return &d_->layouts.emplace(key, pl).first->second;
    }

    VkPipeline build_pipeline(VkShaderModule vm, VkShaderModule fm, const ShaderObj* vs, const ShaderObj* fs, VkPipelineLayout layout,
                              VkFormat color, VkFormat zs, std::uint32_t mask, bool internal_clear, DkPrimitive prim = DkPrimitive_Triangles) {
        if (!vm || !fm) {
            report(d_, DkResult_Fail, "pipeline", "vkCreateShaderModule failed");
            return VK_NULL_HANDLE;
        }
        std::vector<VkSpecializationMapEntry> me[2];
        VkSpecializationInfo spi[2]{};
        const ShaderObj* so[2] = {vs, fs};
        for (int s = 0; s < 2; ++s) {
            if (!so[s] || so[s]->spec.empty()) continue;
            for (std::uint32_t i = 0; i < so[s]->spec.size(); ++i) me[s].push_back({i, 4 * i, 4});
            spi[s] = {static_cast<std::uint32_t>(me[s].size()), me[s].data(), so[s]->spec.size() * 4, so[s]->spec.data()};
        }
        VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        st[0].module = vm;
        st[0].pName = "main";
        st[0].pSpecializationInfo = spi[0].mapEntryCount ? &spi[0] : nullptr;
        st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        st[1].module = fm;
        st[1].pName = "main";
        st[1].pSpecializationInfo = spi[1].mapEntryCount ? &spi[1] : nullptr;

        std::vector<VkVertexInputBindingDescription> vb;
        std::vector<VkVertexInputAttributeDescription> va;
        if (!internal_clear) {
            for (std::uint32_t i = 0; i < b_.vbstate.size(); ++i) {
                if (b_.vbstate[i].divisor > 1) report(d_, DkResult_NotImplemented, "vertex buffers", "instance divisor > 1");
                vb.push_back({i, b_.vbstate[i].stride, b_.vbstate[i].divisor ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
            }
            for (std::uint32_t i = 0; i < b_.attribs.size(); ++i) {
                const DkVtxAttribState& a = b_.attribs[i];
                const VkFormat f = vk_attrib(a);
                if (a.isFixed || f == VK_FORMAT_UNDEFINED) {
                    report(d_, DkResult_NotImplemented, "vertex attributes", "fixed or unsupported attribute format");
                    return VK_NULL_HANDLE;
                }
                if (a.bufferId >= vb.size()) {
                    report(d_, DkResult_BadInput, "vertex attributes", "attribute names a buffer with no dkCmdBufBindVtxBufferState entry");
                    return VK_NULL_HANDLE;
                }
                va.push_back({i, a.bufferId, f, a.offset});
            }
        }
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        vi.vertexBindingDescriptionCount = static_cast<std::uint32_t>(vb.size());
        vi.pVertexBindingDescriptions = vb.data();
        vi.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(va.size());
        vi.pVertexAttributeDescriptions = va.data();
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = vk_topology(prim);
        VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vps.viewportCount = vps.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.lineWidth = 1.0f;
        rs.cullMode = internal_clear ? VkCullModeFlags(VK_CULL_MODE_NONE) : vk_cull(b_.raster.cullMode);
        rs.frontFace = b_.raster.frontFace == DkFrontFace_CCW ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        rs.depthClampEnable = !internal_clear && b_.raster.depthClampEnable;
        rs.rasterizerDiscardEnable = !internal_clear && !b_.raster.rasterizerEnable;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = static_cast<VkSampleCountFlagBits>(samples_);
        ms.alphaToCoverageEnable = !internal_clear && samples_ > 1 && b_.ms.alphaToCoverageEnable;
        rs.depthBiasEnable = !internal_clear && (b_.raster.depthBiasEnableMask & DkPolygonFlag_Fill) ? VK_TRUE : VK_FALSE;
        VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        if (!internal_clear && zs != VK_FORMAT_UNDEFINED) {
            ds.depthTestEnable = b_.ds.depthTestEnable;
            ds.depthWriteEnable = b_.ds.depthWriteEnable;
            ds.depthCompareOp = vk_compare(b_.ds.depthCompareOp);
            ds.stencilTestEnable = b_.ds.stencilTestEnable && (aspects(zs) & VK_IMAGE_ASPECT_STENCIL_BIT);
            ds.front = {vk_stencil(b_.ds.stencilFrontFailOp), vk_stencil(b_.ds.stencilFrontPassOp), vk_stencil(b_.ds.stencilFrontDepthFailOp),
                        vk_compare(b_.ds.stencilFrontCompareOp), 0xFF, 0xFF, 0};
            ds.back = {vk_stencil(b_.ds.stencilBackFailOp), vk_stencil(b_.ds.stencilBackPassOp), vk_stencil(b_.ds.stencilBackDepthFailOp),
                       vk_compare(b_.ds.stencilBackCompareOp), 0xFF, 0xFF, 0};
        }
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask = mask & 0xF;
        if (!internal_clear && (b_.color_state.blendEnableMask & 1)) {
            ba.blendEnable = VK_TRUE;
            ba.srcColorBlendFactor = vk_blend(b_.blend.srcColorBlendFactor);
            ba.dstColorBlendFactor = vk_blend(b_.blend.dstColorBlendFactor);
            ba.colorBlendOp = vk_blend_op(b_.blend.colorBlendOp);
            ba.srcAlphaBlendFactor = vk_blend(b_.blend.srcAlphaBlendFactor);
            ba.dstAlphaBlendFactor = vk_blend(b_.blend.dstAlphaBlendFactor);
            ba.alphaBlendOp = vk_blend_op(b_.blend.alphaBlendOp);
        }
        VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cbs.attachmentCount = 1;
        cbs.pAttachments = &ba;
        const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                      VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                      VK_DYNAMIC_STATE_DEPTH_BIAS};
        VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dy.dynamicStateCount = internal_clear ? 2 : 7;
        dy.pDynamicStates = dyn;
        VkPipelineRenderingCreateInfo rci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rci.colorAttachmentCount = 1;
        rci.pColorAttachmentFormats = &color;
        rci.depthAttachmentFormat = zs;
        rci.stencilAttachmentFormat = (zs != VK_FORMAT_UNDEFINED && (aspects(zs) & VK_IMAGE_ASPECT_STENCIL_BIT)) ? zs : VK_FORMAT_UNDEFINED;
        VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        pi.pNext = &rci;
        pi.stageCount = 2;
        pi.pStages = st;
        pi.pVertexInputState = &vi;
        pi.pInputAssemblyState = &ia;
        pi.pViewportState = &vps;
        pi.pRasterizationState = &rs;
        pi.pMultisampleState = &ms;
        pi.pDepthStencilState = &ds;
        pi.pColorBlendState = &cbs;
        pi.pDynamicState = &dy;
        pi.layout = layout;
        VkPipeline p = VK_NULL_HANDLE;
        if (d_->vk.vkCreateGraphicsPipelines(d_->device, VK_NULL_HANDLE, 1, &pi, nullptr, &p) != VK_SUCCESS) {
            report(d_, DkResult_Fail, "pipeline", "vkCreateGraphicsPipelines failed");
            return VK_NULL_HANDLE;
        }
        bump(&Stats::pipelines);
        return p;
    }

    // A descriptor as the GPU sees it: through the cache, which keeps what it read until a descriptor invalidate.
    bool descriptor(DkGpuAddr set, std::uint32_t count, std::uint32_t index, const char* what, std::array<std::uint32_t, 8>* out) {
        if (!set) {
            report(d_, DkResult_BadState, what, "no descriptor set bound");
            return false;
        }
        if (index >= count) {
            report(d_, DkResult_BadInput, what, "descriptor index " + std::to_string(index) + " >= set size " + std::to_string(count));
            return false;
        }
        const DkGpuAddr a = set + 32ull * index;
        std::uint64_t off = 0;
        DkMemBlock m = resolve(d_, a, 32, what, &off);
        if (!m || !m->cpu) return false;
        note_block(m->id);
        std::array<std::uint32_t, 8> now;
        std::memcpy(now.data(), m->cpu + off, 32);
        auto it = d_->desc_cache.find(a);
        if (it == d_->desc_cache.end()) {
            d_->desc_cache.emplace(a, now);
            *out = now;
        } else {
            if (it->second != now) bump(&Stats::descriptor_hazards);
            *out = it->second;   // stale: what the GPU would use
        }
        return true;
    }

    ImageObj* dummy_image() {
        if (!d_->dummy) {
            d_->dummy = std::make_unique<ImageObj>();
            ImageObj* im = d_->dummy.get();
            im->format = DkImageFormat_RGBA8_Unorm;
            im->vk_format = VK_FORMAT_R8G8B8A8_UNORM;
            im->w = im->h = 1;
            if (!make_vk_image(d_, im)) return nullptr;
        }
        return d_->dummy.get();
    }

    VkSampler sampler_of(const std::array<std::uint32_t, 8>& w) {
        std::string key(reinterpret_cast<const char*>(w.data()), 32);
        auto it = d_->samplers.find(key);
        if (it != d_->samplers.end()) return it->second;
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.minFilter = vk_filter(w[1] & 15);
        si.magFilter = vk_filter((w[1] >> 4) & 15);
        const std::uint32_t mip = (w[1] >> 8) & 15;
        si.mipmapMode = mip == DkMipFilter_Linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        si.addressModeU = vk_wrap((w[1] >> 12) & 15);
        si.addressModeV = vk_wrap((w[1] >> 16) & 15);
        si.addressModeW = vk_wrap((w[1] >> 20) & 15);
        float border[4], bias, lmax;
        std::memcpy(border, &w[2], 16);
        std::memcpy(&bias, &w[6], 4);
        std::memcpy(&lmax, &w[7], 4);
        si.mipLodBias = bias;
        si.minLod = 0.0f;
        si.maxLod = mip == DkMipFilter_None ? 0.25f : lmax;   // GL "no mipmaps": level 0 only
        si.compareEnable = (w[1] >> 24) & 1;
        si.compareOp = vk_compare(static_cast<DkCompareOp>((w[1] >> 28) & 15));
        // Vulkan has three fixed border colours; the shim picks the nearest (deko3d's border is any colour).
        const bool white = border[0] + border[1] + border[2] > 1.5f, opaque = border[3] > 0.5f;
        si.borderColor = opaque ? (white ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK)
                                : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        VkSampler s = VK_NULL_HANDLE;
        d_->vk.vkCreateSampler(d_->device, &si, nullptr, &s);
        d_->samplers.emplace(key, s);
        return s;
    }

    VkDescriptorSet alloc_set(VkDescriptorSetLayout layout) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (!sub_->desc_pools.empty()) {
                VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                ai.descriptorPool = sub_->desc_pools.back();
                ai.descriptorSetCount = 1;
                ai.pSetLayouts = &layout;
                VkDescriptorSet s = VK_NULL_HANDLE;
                if (d_->vk.vkAllocateDescriptorSets(d_->device, &ai, &s) == VK_SUCCESS) return s;
            }
            const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8192}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096},
                                                  {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8192}};
            VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pi.maxSets = 2048;
            pi.poolSizeCount = 3;
            pi.pPoolSizes = sizes;
            VkDescriptorPool p = VK_NULL_HANDLE;
            if (d_->vk.vkCreateDescriptorPool(d_->device, &pi, nullptr, &p) != VK_SUCCESS) break;
            sub_->desc_pools.push_back(p);
        }
        report(d_, DkResult_OutOfMemory, "draw", "descriptor pool");
        return VK_NULL_HANDLE;
    }

    void draw(const Cmd& c) {
        Bound& b = b_;
        if (!b.vs || !b.fs) return report(d_, DkResult_BadState, "draw", "vertex and fragment shaders must be bound");
        ProgramEntry vs, fs;
        {
            std::lock_guard<std::mutex> lk(g().mu);
            auto v = g().programs.find(b.vs->name), f = g().programs.find(b.fs->name);
            if (v == g().programs.end() || f == g().programs.end())
                return report(d_, DkResult_BadState, "draw", "program unregistered since dkShaderInitialize");
            vs = v->second;
            fs = f->second;
        }
        ImageObj* color = nullptr;
        ImageObj* zs = nullptr;
        if (!begin_rendering(&color, &zs)) return;
        const PairLayout* pl = pair_layout(vs, fs);
        if (!pl) return;

        // Descriptor writes, reading every bound resource from memory now, as the GPU does when it runs the draw.
        VkDescriptorSet set = alloc_set(pl->set);
        if (!set) return;
        std::vector<VkWriteDescriptorSet> writes;
        std::vector<VkDescriptorBufferInfo> bufs;
        std::vector<VkDescriptorImageInfo> imgs;
        bufs.reserve(pl->bindings.size());
        imgs.reserve(pl->bindings.size());
        for (const auto& kv : pl->bindings) {
            const std::uint32_t bind = kv.first;
            const int si = (kv.second.second & VK_SHADER_STAGE_FRAGMENT_BIT) ? 1 : 0;
            if (bind >= kSlots) return report(d_, DkResult_BadInput, "draw", "binding beyond the shim's slots");
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = set;
            w.dstBinding = bind;
            w.descriptorCount = 1;
            if (kv.second.first == ResKind::Texture) {
                if (!b.tex_set[si][bind]) return report(d_, DkResult_BadState, "draw", "texture slot " + std::to_string(bind) + " not bound");
                const DkResHandle h = b.tex[si][bind];
                std::array<std::uint32_t, 8> id{}, sd{};
                if (!descriptor(b.img_set, b.img_count, h & 0xFFFFF, "image descriptor", &id) ||
                    !descriptor(b.smp_set, b.smp_count, h >> 20, "sampler descriptor", &sd))
                    return;
                // A handle that names a never-written descriptor reads whatever the memory holds on a GPU (zeros here):
                // legal, and harmless only while the shader does not sample it. Counted; the shim binds a 1x1 image.
                ImageObj* im = nullptr;
                if (id[0] != kImgDescMagic || sd[0] != kSmpDescMagic) {
                    bump(&Stats::uninit_descriptors);
                    if (sd[0] != kSmpDescMagic) sd = {};
                    if (id[0] != kImgDescMagic) im = dummy_image();
                }
                if (!im) im = image_of(d_, std::uint64_t(id[1]) | std::uint64_t(id[2]) << 32, "sampled image");
                if (!im) return;
                if (im->samples > 1) return report(d_, DkResult_BadInput, "draw", "a multisample image is sampled (resolve it first)");
                if (im->id == color->id || (zs && im->id == zs->id))
                    return report(d_, DkResult_BadState, "draw", "an image is sampled while bound as a render target");
                if (written_.count(im->id)) bump(&Stats::hazards);
                note_block(im->block);
                VkImageView v = view_of(d_, im, id[3] & 0xFF, (id[3] >> 8) & 0xFF, true);
                imgs.push_back({sampler_of(sd), v, VK_IMAGE_LAYOUT_GENERAL});
                w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                w.pImageInfo = &imgs.back();
            } else {
                const bool uniform = kv.second.first == ResKind::Uniform;
                const DkBufExtents& e = uniform ? b.ubo[si][bind] : b.ssbo[si][bind];
                if (!e.addr || !e.size)
                    return report(d_, DkResult_BadState, "draw", std::string(uniform ? "uniform" : "storage") + " buffer slot " + std::to_string(bind) + " not bound");
                if (uniform && (e.addr % DK_UNIFORM_BUF_ALIGNMENT))
                    return report(d_, DkResult_MisalignedData, "draw", "uniform buffer address not 256-byte aligned");
                const VkDeviceSize need = uniform ? d_->limits.minUniformBufferOffsetAlignment : d_->limits.minStorageBufferOffsetAlignment;
                std::uint64_t off = 0;
                DkMemBlock m = resolve(d_, e.addr, e.size, uniform ? "uniform buffer" : "storage buffer", &off);
                if (!m || !m->buf) return;
                if (need && off % need) return report(d_, DkResult_MisalignedData, "draw", "buffer offset below the host device's alignment");
                note_block(m->id);
                bufs.push_back({m->buf, off, std::min<VkDeviceSize>(e.size, uniform ? d_->limits.maxUniformBufferRange : e.size)});
                w.descriptorType = uniform ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                w.pBufferInfo = &bufs.back();
            }
            writes.push_back(w);
        }
        if (!writes.empty()) d_->vk.vkUpdateDescriptorSets(d_->device, static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);

        // Pipeline for this state.
        const VkFormat cf = color->vk_format, zf = zs ? zs->vk_format : VK_FORMAT_UNDEFINED;
        std::string key;
        auto put = [&key](const void* p, std::size_t n) { key.append(static_cast<const char*>(p), n); };
        put(&vs.serial, 8);
        put(&fs.serial, 8);
        put(b.vs->spec.data(), b.vs->spec.size() * 4);
        key += '|';
        put(b.fs->spec.data(), b.fs->spec.size() * 4);
        put(&cf, 4);
        put(&samples_, 4);
        put(&b.ms.alphaToCoverageEnable, 4);
        put(&zf, 4);
        put(&b.raster, sizeof b.raster);
        const std::uint32_t blend_on = b.color_state.blendEnableMask & 1;
        put(&blend_on, 4);
        if (blend_on) put(&b.blend, sizeof b.blend);
        put(&b.write.masks, 4);
        put(&b.ds, sizeof b.ds);
        put(b.attribs.data(), b.attribs.size() * sizeof(DkVtxAttribState));
        put(b.vbstate.data(), b.vbstate.size() * sizeof(DkVtxBufferState));
        put(&c.a, 4);   // primitive
        VkPipeline p = VK_NULL_HANDLE;
        auto pit = d_->pipelines.find(key);
        if (pit != d_->pipelines.end()) {
            p = pit->second;
        } else {
            p = build_pipeline(module_of(d_, vs), module_of(d_, fs), b.vs, b.fs, pl->layout, cf, zf, b.write.masks & 0xF, false,
                               static_cast<DkPrimitive>(c.a));
            d_->pipelines.emplace(key, p);
        }
        if (!p) return;
        d_->vk.vkCmdBindPipeline(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
        d_->vk.vkCmdBindDescriptorSets(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, pl->layout, 0, 1, &set, 0, nullptr);
        if (pl->push_stages) {
            std::uint8_t push[kPushBytes] = {};
            for (const ProgramEntry* pe : {&vs, &fs}) {
                if (!pe->refl.push_constants) continue;
                if (pe->p.push_slot < 0 || pe->p.push_slot >= kSlots)
                    return report(d_, DkResult_BadInput, "draw", "program " + pe->p.name + " has push constants but no push_slot");
                const DkBufExtents& e = b.ubo[pe == &vs ? 0 : 1][pe->p.push_slot];
                std::uint64_t off = 0;
                DkMemBlock m = e.addr ? resolve(d_, e.addr, std::min<std::uint64_t>(e.size, kPushBytes), "push-constant block", &off) : nullptr;
                if (!m || !m->cpu) {
                    if (!e.addr) report(d_, DkResult_BadState, "draw", "uniform slot " + std::to_string(pe->p.push_slot) + " (push constants) not bound");
                    return;
                }
                std::memcpy(push, m->cpu + off, std::min<std::size_t>(e.size, kPushBytes));
            }
            d_->vk.vkCmdPushConstants(cb_, pl->layout, pl->push_stages, 0, kPushBytes, push);
        }
        // Vertex buffers: every one the state names, resolved and bounds-checked against the draw.
        std::uint64_t max_vertex = 0;
        if (c.op == Op::Draw) max_vertex = std::uint64_t(c.c) + c.b;
        for (std::uint32_t i = 0; i < b.vbstate.size(); ++i) {
            const DkBufExtents& e = b.vb[i];
            std::uint64_t off = 0;
            DkMemBlock m = resolve(d_, e.addr, e.size, "vertex buffer", &off);
            if (!m || !m->buf) return;
            if (c.op == Op::Draw && b.vbstate[i].stride && max_vertex * b.vbstate[i].stride > e.size)
                return report(d_, DkResult_BadInput, "draw", "draw reads past the end of vertex buffer " + std::to_string(i));
            note_block(m->id);
            const VkDeviceSize o = off;
            d_->vk.vkCmdBindVertexBuffers(cb_, i, 1, &m->buf, &o);
        }
        if (c.op == Op::DrawIndexed) {
            const std::uint32_t isz = b.idx_fmt == DkIdxFormat_Uint32 ? 4 : b.idx_fmt == DkIdxFormat_Uint16 ? 2 : 1;
            if (isz == 1) return report(d_, DkResult_NotImplemented, "draw", "8-bit indices");
            std::uint64_t off = 0;
            DkMemBlock m = resolve(d_, b.idx + std::uint64_t(c.c) * isz, std::uint64_t(c.b) * isz, "index buffer", &off);
            if (!m || !m->buf) return;
            note_block(m->id);
            d_->vk.vkCmdBindIndexBuffer(cb_, m->buf, off - std::uint64_t(c.c) * isz, isz == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
        }
        const VkViewport vp{b.viewport.x, b.viewport.y, b.viewport.width, b.viewport.height, b.viewport.near, b.viewport.far};
        d_->vk.vkCmdSetViewport(cb_, 0, 1, &vp);
        const VkRect2D sc = clip_scissor(color);
        d_->vk.vkCmdSetScissor(cb_, 0, 1, &sc);
        d_->vk.vkCmdSetBlendConstants(cb_, b.blend_const);
        d_->vk.vkCmdSetDepthBias(cb_, b.bias[0], d_->bias_clamp ? b.bias[1] : 0.0f, b.bias[2]);
        d_->vk.vkCmdSetStencilCompareMask(cb_, VK_STENCIL_FACE_FRONT_AND_BACK, b.st_func);
        d_->vk.vkCmdSetStencilWriteMask(cb_, VK_STENCIL_FACE_FRONT_AND_BACK, b.st_mask);
        d_->vk.vkCmdSetStencilReference(cb_, VK_STENCIL_FACE_FRONT_AND_BACK, b.st_ref);
        if (c.op == Op::Draw)
            d_->vk.vkCmdDraw(cb_, c.b, c.d, c.c, c.e);
        else
            d_->vk.vkCmdDrawIndexed(cb_, c.b, c.d, c.c, c.f, c.e);
        written_.insert(color->id);
        if (zs && b.ds.depthWriteEnable) written_.insert(zs->id);
        bump(&Stats::draws);
    }

    // ---- transfers (outside rendering; the shim orders them with full barriers, see the doc)

    void resolve_cmd(const Cmd& c) {
        ImageObj* src = image_of(d_, c.v0.image, "resolve source");
        ImageObj* dst = image_of(d_, c.v1.image, "resolve destination");
        if (!src || !dst) return;
        if (src->samples <= 1 || dst->samples != 1 || src->w != dst->w || src->h != dst->h || src->vk_format != dst->vk_format)
            return report(d_, DkResult_BadInput, "dkCmdBufResolveImage", "a multisample source and a single-sample destination of one size and format");
        full_barrier();
        VkImageResolve r{};
        r.srcSubresource = {aspects(src->vk_format), 0, 0, 1};
        r.dstSubresource = {aspects(dst->vk_format), c.v1.mip, 0, 1};
        r.extent = {dst->w, dst->h, 1};
        d_->vk.vkCmdResolveImage(cb_, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        full_barrier();
        note_block(src->block);
        note_block(dst->block);
        written_.insert(dst->id);
    }

    // dkCmdBufCopyImage: texel copy, the source rectangle's size at the destination rectangle's origin.
    void copy_image(const Cmd& c) {
        ImageObj* src = image_of(d_, c.v0.image, "image copy source");
        ImageObj* dst = image_of(d_, c.v1.image, "image copy destination");
        if (!src || !dst) return;
        const auto* r = as<DkImageRect>(c);   // [0] source, [1] destination
        const std::uint32_t sw = std::max(1u, src->w >> c.v0.mip), sh = std::max(1u, src->h >> c.v0.mip);
        const std::uint32_t dw = std::max(1u, dst->w >> c.v1.mip), dh = std::max(1u, dst->h >> c.v1.mip);
        if (src->samples != dst->samples || texel_bytes(src->format) != texel_bytes(dst->format) || r[0].x + r[0].width > sw ||
            r[0].y + r[0].height > sh || r[1].x + r[0].width > dw || r[1].y + r[0].height > dh)
            return report(d_, DkResult_BadInput, "dkCmdBufCopyImage", "rectangles outside the images, or incompatible images");
        full_barrier();
        VkImageCopy ic{};
        ic.srcSubresource = {aspects(src->vk_format), c.v0.mip, 0, 1};
        ic.dstSubresource = {aspects(dst->vk_format), c.v1.mip, 0, 1};
        ic.srcOffset = {static_cast<std::int32_t>(r[0].x), static_cast<std::int32_t>(r[0].y), 0};
        ic.dstOffset = {static_cast<std::int32_t>(r[1].x), static_cast<std::int32_t>(r[1].y), 0};
        ic.extent = {r[0].width, r[0].height, 1};
        d_->vk.vkCmdCopyImage(cb_, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
        full_barrier();
        note_block(src->block);
        note_block(dst->block);
        written_.insert(dst->id);
        bump(&Stats::copies);
    }

    void blit(const Cmd& c) {
        ImageObj* src = image_of(d_, c.v0.image, "blit source");
        ImageObj* dst = image_of(d_, c.v1.image, "blit destination");
        if (!src || !dst) return;
        full_barrier();
        const auto* r = as<DkImageRect>(c);   // [0] source, [1] destination
        VkImageBlit bl{};
        bl.srcSubresource = {aspects(src->vk_format), c.v0.mip, 0, 1};
        bl.dstSubresource = {aspects(dst->vk_format), c.v1.mip, 0, 1};
        bl.srcOffsets[0] = {static_cast<std::int32_t>(r[0].x), static_cast<std::int32_t>(r[0].y), 0};
        bl.srcOffsets[1] = {static_cast<std::int32_t>(r[0].x + r[0].width), static_cast<std::int32_t>(r[0].y + r[0].height), 1};
        bl.dstOffsets[0] = {static_cast<std::int32_t>(r[1].x), static_cast<std::int32_t>(r[1].y), 0};
        bl.dstOffsets[1] = {static_cast<std::int32_t>(r[1].x + r[1].width), static_cast<std::int32_t>(r[1].y + r[1].height), 1};
        if (c.a & DkBlitFlag_FlipX) std::swap(bl.srcOffsets[0].x, bl.srcOffsets[1].x);
        if (c.a & DkBlitFlag_FlipY) std::swap(bl.srcOffsets[0].y, bl.srcOffsets[1].y);
        d_->vk.vkCmdBlitImage(cb_, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                              (c.a & DkBlitFlag_FilterLinear) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        full_barrier();
        note_block(src->block);
        note_block(dst->block);
        written_.insert(dst->id);
        bump(&Stats::blits);
    }

    void copy(const Cmd& c) {
        const bool to_image = c.op == Op::CopyToImage;
        ImageObj* im = image_of(d_, c.v0.image, to_image ? "copy destination" : "copy source");
        if (!im) return;
        const auto* r = as<DkImageRect>(c);
        const bool blocks = is_bc(im->format);
        const std::uint32_t bpp = texel_bytes(im->format);
        // BC: whole 4x4 blocks, tightly packed rows of blocks (8 bytes a block for BC1, 16 for BC2/BC3).
        const std::uint32_t block = im->format == DkImageFormat_RGBA_BC1 ? 8 : 16;
        if (blocks && (c.b || c.c)) return report(d_, DkResult_NotImplemented, "copy", "BC copies with a row length");
        const std::uint32_t row = blocks ? (r->width + 3) / 4 * block : c.b ? c.b : r->width * bpp;
        const std::uint32_t rows = blocks ? (r->height + 3) / 4 : c.c ? c.c : r->height;
        const std::uint64_t bytes = blocks ? std::uint64_t(row) * rows : std::uint64_t(row) * (rows ? rows - 1 : 0) + std::uint64_t(r->width) * bpp;
        std::uint64_t off = 0;
        DkMemBlock m = resolve(d_, c.addr, bytes, to_image ? "copy source buffer" : "copy destination buffer", &off);
        if (!m || !m->buf) return;
        if (im->samples > 1) return report(d_, DkResult_BadInput, "copy", "copies of a multisample image (resolve it first)");
        const std::uint32_t mw = std::max(1u, im->w >> c.v0.mip), mh = std::max(1u, im->h >> c.v0.mip);
        if (c.v0.mip >= im->mips || r->x + r->width > mw || r->y + r->height > mh)
            return report(d_, DkResult_BadInput, "copy", "rectangle outside the image (or mip level)");
        if (!blocks && row % bpp) return report(d_, DkResult_MisalignedSize, "copy", "row length not a whole number of texels");
        full_barrier();
        VkBufferImageCopy bc{};
        bc.bufferOffset = off;
        bc.bufferRowLength = is_bc(im->format) ? 0 : row / bpp;
        bc.bufferImageHeight = is_bc(im->format) ? 0 : rows;
        bc.imageSubresource = {aspects(im->vk_format) == VK_IMAGE_ASPECT_COLOR_BIT ? VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT)
                                                                                   : VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT),
                               c.v0.mip, 0, 1};
        bc.imageOffset = {static_cast<std::int32_t>(r->x), static_cast<std::int32_t>(r->y), 0};
        bc.imageExtent = {r->width, r->height, 1};
        if (to_image)
            d_->vk.vkCmdCopyBufferToImage(cb_, m->buf, im->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bc);
        else
            d_->vk.vkCmdCopyImageToBuffer(cb_, im->image, VK_IMAGE_LAYOUT_GENERAL, m->buf, 1, &bc);
        full_barrier();
        note_block(m->id);
        note_block(im->block);
        bump(&Stats::copies);
    }

    DkDevice d_;
    VkCommandBuffer cb_;
    Submission* sub_;
    Bound& b_;
    bool rendering_ = false;
    std::uint32_t samples_ = 1;   // the bound colour target's sample count (pipelines are built for it)
    std::set<std::uint64_t> written_;   // images a draw/clear/blit wrote since the last image-invalidating barrier
    VkPipelineLayout clear_layout_ = VK_NULL_HANDLE;
};

// ------------------------------------------------------------------------------------------------------- helpers

Cmd& record(DkCmdBuf cb, Op op, std::size_t est = 16) {
    if (!cb->cur) cb->cur = std::make_shared<CmdListObj>(), cb->cur->owner = cb;
    cb->cur->cmds.emplace_back();
    cb->cur->cmds.back().op = op;
    cb->used_bytes += est;
    // Out of command memory: deko3d calls the buffer's cbAddMem for more (the stand-in's byte count is an estimate).
    if (cb->used_bytes > cb->mem_bytes && cb->add_mem && !cb->adding) {
        cb->adding = true;
        cb->add_mem(cb->user, cb, est);
        cb->adding = false;
        if (cb->used_bytes > cb->mem_bytes) report(cb->dev, DkResult_OutOfMemory, "command memory", "cbAddMem added too little");
    }
    {
        std::lock_guard<std::mutex> lk(g().mu);
        g().stats.cmd_bytes_peak = std::max(g().stats.cmd_bytes_peak, cb->used_bytes);
    }
    return cb->cur->cmds.back();
}
ViewRef view_ref(DkCmdBuf cb, const DkImageView* v, const char* what) {
    ViewRef r;
    if (!v || !v->pImage || !v->pImage->id) {
        report(cb->dev, DkResult_BadInput, what, "image view of an uninitialised image");
        return r;
    }
    r.image = v->pImage->id;
    r.mip = v->mipLevelOffset;
    r.mips = v->mipLevelCount;
    return r;
}

// NGB_DKSHIM_VALIDATION=1: validation-layer errors are stand-in errors (they fail the run like a deko3d report).
VKAPI_ATTR VkBool32 VKAPI_CALL on_validation(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT,
                                             const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
    if (sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
        report(static_cast<DkDevice>(user), DkResult_Fail, "vulkan validation", data && data->pMessage ? data->pMessage : "?");
    return VK_FALSE;
}

bool create_vulkan(DkDevice d) {
    PFN_vkGetInstanceProcAddr gipa;
    {
        std::lock_guard<std::mutex> lk(g().mu);
        gipa = g().loader;
    }
    if (!gipa) gipa = ngb::pgraph::load_vulkan_loader();
    if (!gipa) return false;
    Vk& vk = d->vk;
#define DKSHIM_LOAD_G(f) vk.f = reinterpret_cast<PFN_##f>(gipa(VK_NULL_HANDLE, #f));
    DKSHIM_VK_GLOBAL(DKSHIM_LOAD_G)
#undef DKSHIM_LOAD_G
    if (!vk.vkCreateInstance) return false;
    std::uint32_t n = 0;
    vk.vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> ie(n);
    vk.vkEnumerateInstanceExtensionProperties(nullptr, &n, ie.data());
    std::vector<const char*> iexts, layers;
    bool portability = false;
    for (auto& e : ie)
        if (!std::strcmp(e.extensionName, "VK_KHR_portability_enumeration")) iexts.push_back("VK_KHR_portability_enumeration"), portability = true;
    const char* val = std::getenv("NGB_DKSHIM_VALIDATION");
    if (val && *val == '1') {
        vk.vkEnumerateInstanceLayerProperties(&n, nullptr);
        std::vector<VkLayerProperties> lp(n);
        vk.vkEnumerateInstanceLayerProperties(&n, lp.data());
        for (auto& l : lp)
            if (!std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation")) layers.push_back("VK_LAYER_KHRONOS_validation");
        for (auto& e : ie)
            if (!layers.empty() && !std::strcmp(e.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) iexts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        if (layers.empty()) std::fprintf(stderr, "dkshim: NGB_DKSHIM_VALIDATION=1 but VK_LAYER_KHRONOS_validation is not installed\n");
    }
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "ngb-dkshim";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &app;
    ci.enabledExtensionCount = static_cast<std::uint32_t>(iexts.size());
    ci.ppEnabledExtensionNames = iexts.data();
    ci.enabledLayerCount = static_cast<std::uint32_t>(layers.size());
    ci.ppEnabledLayerNames = layers.data();
    if (portability) ci.flags |= 0x00000001;   // VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR
    if (vk.vkCreateInstance(&ci, nullptr, &d->instance) != VK_SUCCESS) return false;
#define DKSHIM_LOAD_I(f) vk.f = reinterpret_cast<PFN_##f>(gipa(d->instance, #f));
    DKSHIM_VK_INSTANCE(DKSHIM_LOAD_I)
#undef DKSHIM_LOAD_I
    if (std::find_if(iexts.begin(), iexts.end(), [](const char* e) { return !std::strcmp(e, VK_EXT_DEBUG_UTILS_EXTENSION_NAME); }) != iexts.end()) {
        auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(gipa(d->instance, "vkCreateDebugUtilsMessengerEXT"));
        d->destroy_messenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(gipa(d->instance, "vkDestroyDebugUtilsMessengerEXT"));
        VkDebugUtilsMessengerCreateInfoEXT mi{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
        mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
        mi.pfnUserCallback = on_validation;
        mi.pUserData = d;
        if (create) create(d->instance, &mi, nullptr, &d->messenger);
    }
    n = 0;
    vk.vkEnumeratePhysicalDevices(d->instance, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    vk.vkEnumeratePhysicalDevices(d->instance, &n, pds.data());
    for (VkPhysicalDevice pd : pds) {
        VkPhysicalDeviceProperties pp;
        vk.vkGetPhysicalDeviceProperties(pd, &pp);
        if (pp.apiVersion < VK_API_VERSION_1_3) continue;
        std::uint32_t qn = 0;
        vk.vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> q(qn);
        vk.vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, q.data());
        for (std::uint32_t i = 0; i < qn; ++i)
            if (q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                d->phys = pd;
                d->family = i;
                d->limits = pp.limits;
                if (q[i].timestampValidBits) d->ts_period = pp.limits.timestampPeriod;
                break;
            }
        if (d->phys) break;
    }
    if (!d->phys) return false;
    vk.vkGetPhysicalDeviceMemoryProperties(d->phys, &d->memprops);
    VkPhysicalDeviceFeatures have{};
    vk.vkGetPhysicalDeviceFeatures(d->phys, &have);
    VkFormatProperties fp;
    vk.vkGetPhysicalDeviceFormatProperties(d->phys, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) d->z24 = VK_FORMAT_D32_SFLOAT_S8_UINT;
    d->bc = have.textureCompressionBC == VK_TRUE;
    n = 0;
    vk.vkEnumerateDeviceExtensionProperties(d->phys, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> de(n);
    vk.vkEnumerateDeviceExtensionProperties(d->phys, nullptr, &n, de.data());
    std::vector<const char*> dexts;
    for (auto& e : de)
        if (!std::strcmp(e.extensionName, "VK_KHR_portability_subset")) dexts.push_back("VK_KHR_portability_subset");
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = d->family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceFeatures want{};
    want.textureCompressionBC = have.textureCompressionBC;
    want.dualSrcBlend = have.dualSrcBlend;
    want.depthBiasClamp = have.depthBiasClamp;
    d->bias_clamp = have.depthBiasClamp == VK_TRUE;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.pNext = &f13;
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = static_cast<std::uint32_t>(dexts.size());
    di.ppEnabledExtensionNames = dexts.data();
    di.pEnabledFeatures = &want;
    if (vk.vkCreateDevice(d->phys, &di, nullptr, &d->device) != VK_SUCCESS) return false;
#define DKSHIM_LOAD_D(f) vk.f = reinterpret_cast<PFN_##f>(vk.vkGetDeviceProcAddr(d->device, #f));
    DKSHIM_VK_DEVICE(DKSHIM_LOAD_D)
#undef DKSHIM_LOAD_D
    vk.vkGetDeviceQueue(d->device, d->family, 0, &d->queue);
    return true;
}

bool report_false(DkDevice d, DkResult r, const char* ctx, const std::string& msg) {
    report(d, r, ctx, msg);
    return false;
}

// The Vulkan image behind an ImageObj, in VK_IMAGE_LAYOUT_GENERAL (the shim keeps every image there). False: reported.
bool make_vk_image(DkDevice d, ImageObj* im) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = im->vk_format;
    ci.extent = {im->w, im->h, 1};
    ci.mipLevels = im->mips;
    ci.arrayLayers = 1;
    ci.samples = static_cast<VkSampleCountFlagBits>(im->samples);
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = im->samples > 1 ? VkImageUsageFlags(VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
                               : VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (im->flags & DkImageFlags_UsageRender)
        ci.usage |= is_depth(im->format) ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkMemoryRequirements mr;
    if (d->vk.vkCreateImage(d->device, &ci, nullptr, &im->image) != VK_SUCCESS)
        return report_false(d, DkResult_Fail, "dkImageInitialize", "vkCreateImage failed");
    d->vk.vkGetImageMemoryRequirements(d->device, im->image, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = find_memory(d, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = find_memory(d, mr.memoryTypeBits, 0);
    if (ai.memoryTypeIndex == UINT32_MAX || d->vk.vkAllocateMemory(d->device, &ai, nullptr, &im->mem) != VK_SUCCESS ||
        d->vk.vkBindImageMemory(d->device, im->image, im->mem, 0) != VK_SUCCESS) {
        destroy_image(d, im);
        return report_false(d, DkResult_OutOfMemory, "dkImageInitialize", "image memory");
    }
    // UNDEFINED -> GENERAL once, on a one-off command buffer: the shim keeps every image in GENERAL.
    {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.queueFamilyIndex = d->family;
        d->vk.vkCreateCommandPool(d->device, &pi, nullptr, &pool);
        VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        d->vk.vkAllocateCommandBuffers(d->device, &cai, &cb);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        d->vk.vkBeginCommandBuffer(cb, &bi);
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = im->image;
        b.subresourceRange = {aspects(im->vk_format), 0, im->mips, 0, 1};
        d->vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        d->vk.vkEndCommandBuffer(cb);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb;
        d->vk.vkQueueSubmit(d->queue, 1, &si, VK_NULL_HANDLE);
        d->vk.vkQueueWaitIdle(d->queue);
        d->vk.vkDestroyCommandPool(d->device, pool, nullptr);
    }
    return true;
}

void free_block(DkDevice d, DkMemBlock m) {
    if (m->buf) d->vk.vkDestroyBuffer(d->device, m->buf, nullptr);
    if (m->mem) d->vk.vkFreeMemory(d->device, m->mem, nullptr);
    m->buf = VK_NULL_HANDLE;
    m->mem = VK_NULL_HANDLE;
}

}  // namespace

// ================================================================================================ control API

namespace ngb::dkshim {

void register_program(Program p) {
    Reflection r = reflect_spirv(p.spirv);
    std::lock_guard<std::mutex> lk(g().mu);
    ProgramEntry& e = g().programs[p.name];
    e.refl = std::move(r);
    e.p = std::move(p);
    e.serial = ++g().program_serial;
}
void clear_programs() {
    std::lock_guard<std::mutex> lk(g().mu);
    g().programs.clear();
}
void set_loader(PFN_vkGetInstanceProcAddr gipa) {
    std::lock_guard<std::mutex> lk(g().mu);
    g().loader = gipa;
}
Stats stats() {
    std::lock_guard<std::mutex> lk(g().mu);
    return g().stats;
}
void reset_stats() {
    std::lock_guard<std::mutex> lk(g().mu);
    g().stats = Stats{};
}

std::vector<std::uint8_t> standin_dksh(const std::string& name, Stage stage, const std::vector<std::int32_t>& spec) {
    const std::uint32_t control = 256;
    const std::uint32_t code = (8u + 4u * static_cast<std::uint32_t>(spec.size()) + 255u) & ~255u;
    std::vector<std::uint8_t> out(control + code, 0);
    auto put32 = [&out](std::size_t at, std::uint32_t v) { std::memcpy(out.data() + at, &v, 4); };
    std::memcpy(out.data(), "DKSH", 4);
    put32(4, 24);
    put32(8, control);
    put32(12, code);
    put32(16, 24);
    put32(20, 1);
    put32(24, stage == Stage::Fragment ? 1 : 0);   // DkshProgramHeader.type
    put32(32, 1);                                   // num_gprs: not 0, so a DKSH sanity check passes
    std::memcpy(out.data() + 64, kTag, 8);
    put32(72, 1);
    put32(76, static_cast<std::uint32_t>(spec.size()));
    std::memcpy(out.data() + 80, name.data(), std::min<std::size_t>(name.size(), 63));
    put32(control, kCodeMagic);
    put32(control + 4, static_cast<std::uint32_t>(spec.size()));
    if (!spec.empty()) std::memcpy(out.data() + control + 8, spec.data(), spec.size() * 4);
    return out;
}

}  // namespace ngb::dkshim

// ================================================================================================ deko3d API

DkDevice dkDeviceCreate(DkDeviceMaker const* maker) {
    auto* d = new tag_DkDevice();
    d->user = maker->userData;
    d->cb = maker->cbDebug;
    const std::uint32_t need = DkDeviceFlags_DepthZeroToOne | DkDeviceFlags_OriginUpperLeft;
    if ((maker->flags & need) != need) {
        report(d, DkResult_NotImplemented, "dkDeviceCreate", "the shim runs Vulkan's clip conventions only (DepthZeroToOne | OriginUpperLeft)");
        delete d;
        return nullptr;
    }
    if (!create_vulkan(d)) {
        report(d, DkResult_Fail, "dkDeviceCreate", "no Vulkan 1.3 device (dynamic rendering) for the deko3d stand-in");
        if (d->instance && d->vk.vkDestroyInstance) d->vk.vkDestroyInstance(d->instance, nullptr);
        delete d;
        return nullptr;
    }
    return d;
}

void dkDeviceDestroy(DkDevice d) {
    if (!d) return;
    if (d->device) {
        d->vk.vkDeviceWaitIdle(d->device);
        retire(d, true);
        for (auto& kv : d->pipelines)
            if (kv.second) d->vk.vkDestroyPipeline(d->device, kv.second, nullptr);
        for (auto& kv : d->layouts) {
            d->vk.vkDestroyPipelineLayout(d->device, kv.second.layout, nullptr);
            if (kv.second.set) d->vk.vkDestroyDescriptorSetLayout(d->device, kv.second.set, nullptr);
        }
        for (auto& kv : d->modules) d->vk.vkDestroyShaderModule(d->device, kv.second, nullptr);
        for (auto& kv : d->samplers) d->vk.vkDestroySampler(d->device, kv.second, nullptr);
        for (auto& kv : d->images) destroy_image(d, kv.second.get());
        if (d->dummy) destroy_image(d, d->dummy.get());
        if (!d->blocks.empty()) report(d, DkResult_BadState, "dkDeviceDestroy", std::to_string(d->blocks.size()) + " memory blocks still alive");
        for (auto& kv : d->blocks) free_block(d, kv.second), delete kv.second;
        d->vk.vkDestroyDevice(d->device, nullptr);
    }
    if (d->messenger && d->destroy_messenger) d->destroy_messenger(d->instance, d->messenger, nullptr);
    if (d->instance) d->vk.vkDestroyInstance(d->instance, nullptr);
    delete d;
}

DkMemBlock dkMemBlockCreate(DkMemBlockMaker const* maker) {
    DkDevice d = maker->device;
    if (!d) return nullptr;
    if (maker->size == 0 || maker->size % DK_MEMBLOCK_ALIGNMENT) {
        report(d, DkResult_MisalignedSize, "dkMemBlockCreate", "size must be a non-zero multiple of DK_MEMBLOCK_ALIGNMENT");
        return nullptr;
    }
    if (maker->storage) {
        report(d, DkResult_NotImplemented, "dkMemBlockCreate", "caller-provided storage");
        return nullptr;
    }
    auto* m = new tag_DkMemBlock();
    m->dev = d;
    m->id = d->next_id++;
    m->size = maker->size;
    m->flags = maker->flags;
    m->gpu = d->next_gpu;
    // Each block gets its own GPU range with a gap after it, so an address that runs off a block lands nowhere.
    d->next_gpu += (std::uint64_t(maker->size) + (2u << 20) - 1) / (1u << 20) * (1u << 20) + (1u << 20);
    const bool cpu = maker->flags & (DkMemBlockFlags_CpuUncached | DkMemBlockFlags_CpuCached);
    if (cpu || !(maker->flags & DkMemBlockFlags_Image)) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = maker->size;
        bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VkMemoryRequirements mr;
        std::uint32_t type = UINT32_MAX;
        const VkMemoryPropertyFlags props = cpu ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                                : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        if (d->vk.vkCreateBuffer(d->device, &bi, nullptr, &m->buf) == VK_SUCCESS) {
            d->vk.vkGetBufferMemoryRequirements(d->device, m->buf, &mr);
            type = find_memory(d, mr.memoryTypeBits, props);
            if (type == UINT32_MAX && !cpu) type = find_memory(d, mr.memoryTypeBits, 0);
        }
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        if (type != UINT32_MAX) {
            ai.allocationSize = mr.size;
            ai.memoryTypeIndex = type;
        }
        void* p = nullptr;
        if (type == UINT32_MAX || d->vk.vkAllocateMemory(d->device, &ai, nullptr, &m->mem) != VK_SUCCESS ||
            d->vk.vkBindBufferMemory(d->device, m->buf, m->mem, 0) != VK_SUCCESS ||
            (cpu && d->vk.vkMapMemory(d->device, m->mem, 0, VK_WHOLE_SIZE, 0, &p) != VK_SUCCESS)) {
            free_block(d, m);
            delete m;
            report(d, DkResult_OutOfMemory, "dkMemBlockCreate", "Vulkan allocation failed");
            return nullptr;
        }
        m->cpu = static_cast<std::uint8_t*>(p);
        if (m->cpu) std::memset(m->cpu, 0, m->size);
    }
    d->by_addr.emplace(m->gpu, m);
    d->blocks.emplace(m->id, m);
    {
        std::lock_guard<std::mutex> lk(g().mu);
        ++g().stats.memblocks;
        g().stats.memblock_bytes += m->size;
    }
    return m;
}

void dkMemBlockDestroy(DkMemBlock m) {
    if (!m) return;
    DkDevice d = m->dev;
    retire(d, false);
    for (const Submission& s : d->pending)
        if (s.blocks.count(m->id)) {
            report(d, DkResult_BadState, "dkMemBlockDestroy", "memory block destroyed while a submitted command list may still use it");
            retire(d, true);
            break;
        }
    for (auto& kv : d->images)
        if (kv.second->block == m->id && kv.second->alive) {
            kv.second->alive = false;
            kv.second->dead_why = "freed (dkMemBlockDestroy)";
            destroy_image(d, kv.second.get());
        }
    d->by_addr.erase(m->gpu);
    d->blocks.erase(m->id);
    {
        std::lock_guard<std::mutex> lk(g().mu);
        g().stats.memblocks -= std::min<std::uint64_t>(g().stats.memblocks, 1);
        g().stats.memblock_bytes -= std::min<std::uint64_t>(g().stats.memblock_bytes, m->size);
    }
    free_block(d, m);
    delete m;
}

void* dkMemBlockGetCpuAddr(DkMemBlock m) { return m ? m->cpu : nullptr; }
DkGpuAddr dkMemBlockGetGpuAddr(DkMemBlock m) { return m ? m->gpu : 0; }
uint32_t dkMemBlockGetSize(DkMemBlock m) { return m ? m->size : 0; }

DkCmdBuf dkCmdBufCreate(DkCmdBufMaker const* maker) {
    if (!maker->device) return nullptr;
    auto* c = new tag_DkCmdBuf();
    c->dev = maker->device;
    c->user = maker->userData;
    c->add_mem = maker->cbAddMem;
    return c;
}
void dkCmdBufDestroy(DkCmdBuf c) {
    if (!c) return;
    dkCmdBufClear(c);
    delete c;
}
void dkCmdBufAddMemory(DkCmdBuf c, DkMemBlock mem, uint32_t offset, uint32_t size) {
    if (!mem || !mem->cpu || std::uint64_t(offset) + size > mem->size)
        return report(c->dev, DkResult_BadInput, "dkCmdBufAddMemory", "command memory must be a CPU-visible range of a block");
    c->mem_bytes += size;
}
DkCmdList dkCmdBufFinishList(DkCmdBuf c) {
    if (!c->cur) c->cur = std::make_shared<CmdListObj>(), c->cur->owner = c;
    c->lists.push_back(c->cur);
    CmdListObj* l = c->cur.get();
    c->dev->live_lists.push_back(l);
    c->cur.reset();
    return reinterpret_cast<DkCmdList>(l);
}
void dkCmdBufClear(DkCmdBuf c) {
    for (auto& l : c->lists) {
        l->cleared = true;
        auto& live = c->dev->live_lists;
        live.erase(std::remove(live.begin(), live.end(), l.get()), live.end());
    }
    c->lists.clear();
    c->cur.reset();
    c->used_bytes = 0;
    c->mem_bytes = 0;   // deko3d drops the buffer's memory too: the next list needs dkCmdBufAddMemory again
}

DkQueue dkQueueCreate(DkQueueMaker const* maker) {
    DkDevice d = maker->device;
    if (!d) return nullptr;
    if (d->queue_obj) {
        report(d, DkResult_NotImplemented, "dkQueueCreate", "one queue per device");
        return nullptr;
    }
    if (!(maker->flags & DkQueueFlags_Graphics)) {
        report(d, DkResult_BadFlags, "dkQueueCreate", "graphics queue only");
        return nullptr;
    }
    auto* q = new tag_DkQueue();
    q->dev = d;
    d->queue_obj = q;
    return q;
}
void dkQueueDestroy(DkQueue q) {
    if (!q) return;
    dkQueueWaitIdle(q);
    q->dev->queue_obj = nullptr;
    delete q;
}
bool dkQueueIsInErrorState(DkQueue q) { return !q || q->error; }

void dkQueueSubmitCommands(DkQueue q, DkCmdList cmds) {
    DkDevice d = q->dev;
    auto* list = reinterpret_cast<CmdListObj*>(cmds);
    if (std::find(d->live_lists.begin(), d->live_lists.end(), list) == d->live_lists.end())
        return report(d, DkResult_BadInput, "dkQueueSubmitCommands", "command list was cleared (dkCmdBufClear) or never finished");
    retire(d, false);
    Submission s;
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = d->family;
    pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    bool made = d->vk.vkCreateCommandPool(d->device, &pi, nullptr, &s.pool) == VK_SUCCESS;
    if (made) {
        ai.commandPool = s.pool;
        made = d->vk.vkAllocateCommandBuffers(d->device, &ai, &cb) == VK_SUCCESS &&
               d->vk.vkCreateFence(d->device, &fi, nullptr, &s.fence) == VK_SUCCESS;
    }
    if (!made) return report(d, DkResult_OutOfMemory, "dkQueueSubmitCommands", "Vulkan command buffer");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    d->vk.vkBeginCommandBuffer(cb, &bi);
    if (!q->bound) q->bound = std::make_unique<Bound>();
    Replay(d, cb, &s, *q->bound).run(*list);
    d->vk.vkEndCommandBuffer(cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    if (d->vk.vkQueueSubmit(d->queue, 1, &si, s.fence) != VK_SUCCESS) report(d, DkResult_Fail, "dkQueueSubmitCommands", "vkQueueSubmit failed");
    s.serial = ++d->submitted;
    d->pending.push_back(std::move(s));
    bump(&Stats::submits);
}
void dkQueueFlush(DkQueue) {}
void dkQueueWaitIdle(DkQueue q) {
    if (!q) return;
    q->dev->vk.vkQueueWaitIdle(q->dev->queue);
    retire(q->dev, true);
}

int dkQueueAcquireImage(DkQueue q, DkSwapchain s) {
    if (!s || s->images.empty()) {
        report(q->dev, DkResult_BadInput, "dkQueueAcquireImage", "no swapchain");
        return -1;
    }
    const int slot = static_cast<int>(s->next++ % s->images.size());
    return slot;
}
void dkQueuePresentImage(DkQueue q, DkSwapchain s, int slot) {
    if (!s || slot < 0 || static_cast<std::size_t>(slot) >= s->images.size())
        return report(q->dev, DkResult_BadInput, "dkQueuePresentImage", "bad slot");
    image_of(q->dev, s->images[static_cast<std::size_t>(slot)], "present");
}

void dkShaderInitialize(DkShader* obj, DkShaderMaker const* maker) {
    *obj = DkShader{};
    DkMemBlock code = maker->codeMem;
    DkDevice d = code ? code->dev : nullptr;
    const auto* c = static_cast<const std::uint8_t*>(maker->control);
    if (!d || !c) return report(d, DkResult_BadInput, "dkShaderInitialize", "no code block or control section");
    std::uint32_t h[6];
    std::memcpy(h, c, sizeof h);
    if (std::memcmp(c, "DKSH", 4) != 0 || h[1] != 24 || h[5] < 1 || maker->programId >= h[5])
        return report(d, DkResult_BadInput, "dkShaderInitialize", "not a DKSH control section");
    if (std::memcmp(c + 64, kTag, 8) != 0)
        return report(d, DkResult_NotImplemented, "dkShaderInitialize",
                      "a real (uam) DKSH: the host stand-in runs only stand-in DKSH (dkshim::standin_dksh), never Maxwell code");
    if (!(code->flags & DkMemBlockFlags_Code)) return report(d, DkResult_BadFlags, "dkShaderInitialize", "code block lacks DkMemBlockFlags_Code");
    if (maker->codeOffset % DK_SHADER_CODE_ALIGNMENT)
        return report(d, DkResult_MisalignedData, "dkShaderInitialize", "code offset not DK_SHADER_CODE_ALIGNMENT aligned");
    if (!code->cpu || std::uint64_t(maker->codeOffset) + h[3] > code->size || h[3] < 8)
        return report(d, DkResult_BadInput, "dkShaderInitialize", "code section outside the code block");
    std::uint32_t magic, n;
    std::memcpy(&magic, code->cpu + maker->codeOffset, 4);
    std::memcpy(&n, code->cpu + maker->codeOffset + 4, 4);
    std::uint32_t n_ctrl;
    std::memcpy(&n_ctrl, c + 76, 4);
    if (magic != kCodeMagic || n != n_ctrl || 8ull + 4ull * n > h[3])
        return report(d, DkResult_BadInput, "dkShaderInitialize", "code in the block is not this DKSH's code (copied wrong?)");
    ShaderObj so;
    char name[64] = {};
    std::memcpy(name, c + 80, 63);
    so.name = name;
    so.spec.resize(n);
    if (n) std::memcpy(so.spec.data(), code->cpu + maker->codeOffset + 8, 4ull * n);
    std::uint32_t type;
    std::memcpy(&type, c + 24, 4);
    so.stage = type == 1 ? Stage::Fragment : Stage::Vertex;
    int found = 0;   // 0 none, 1 wrong stage or unreadable SPIR-V, 2 ok
    {
        std::lock_guard<std::mutex> lk(g().mu);
        auto it = g().programs.find(so.name);
        if (it != g().programs.end()) found = it->second.p.stage == so.stage && it->second.refl.ok ? 2 : 1;
    }
    if (found == 0) return report(d, DkResult_BadInput, "dkShaderInitialize", "no SPIR-V registered for program '" + so.name + "'");
    if (found == 1) return report(d, DkResult_BadInput, "dkShaderInitialize", "program '" + so.name + "': stage mismatch or unreadable SPIR-V");
    so.id = d->next_id++;
    obj->id = so.id;
    obj->stage = static_cast<std::uint32_t>(so.stage);
    obj->valid = 1;
    d->shaders.emplace(so.id, std::move(so));
}
bool dkShaderIsValid(DkShader const* obj) { return obj && obj->valid; }
DkStage dkShaderGetStage(DkShader const* obj) { return obj && obj->stage == 1 ? DkStage_Fragment : DkStage_Vertex; }

void dkImageLayoutInitialize(DkImageLayout* l, DkImageLayoutMaker const* m) {
    *l = DkImageLayout{};
    l->type = m->type;
    l->flags = m->flags;
    l->format = m->format;
    l->ms = m->msMode;
    for (int i = 0; i < 3; ++i) l->dims[i] = m->dimensions[i];
    l->mips = std::max(1u, m->mipLevels);
    if (m->type != DkImageType_2D || m->msMode > DkMsMode_8x || (m->msMode != DkMsMode_1x && m->mipLevels > 1) || m->format == DkImageFormat_None || m->format >= DkImageFormat_Count ||
        !m->dimensions[0] || !m->dimensions[1]) {
        report(m->device, DkResult_NotImplemented, "dkImageLayoutInitialize", "the shim makes single-sample 2D images of known formats only");
        return;
    }
    // The shim's own size: tightly packed mips, 512-byte aligned (Maxwell block-linear sizes are larger).
    std::uint64_t size = 0;
    for (std::uint32_t i = 0; i < l->mips; ++i) {
        std::uint64_t w = std::max(1u, m->dimensions[0] >> i), h = std::max(1u, m->dimensions[1] >> i);
        size += is_bc(m->format) ? ((w + 3) / 4) * ((h + 3) / 4) * (m->format == DkImageFormat_RGBA_BC1 ? 8 : 16) : w * h * texel_bytes(m->format);
    }
    size <<= m->msMode;   // every sample stored
    l->size = (size + 511) & ~511ull;
    l->align = 512;
}
uint64_t dkImageLayoutGetSize(DkImageLayout const* l) { return l->size; }
uint32_t dkImageLayoutGetAlignment(DkImageLayout const* l) { return l->align; }

void dkImageInitialize(DkImage* obj, DkImageLayout const* layout, DkMemBlock mem, uint32_t offset) {
    *obj = DkImage{};
    if (!mem || !layout->size) return report(mem ? mem->dev : nullptr, DkResult_BadInput, "dkImageInitialize", "no block or empty layout");
    DkDevice d = mem->dev;
    if (!(mem->flags & DkMemBlockFlags_Image)) return report(d, DkResult_BadFlags, "dkImageInitialize", "memory block lacks DkMemBlockFlags_Image");
    if (offset % layout->align || std::uint64_t(offset) + layout->size > mem->size)
        return report(d, DkResult_BadInput, "dkImageInitialize", "image does not fit the block at that offset (or is misaligned)");
    // Memory reuse: an older live image overlapping this range is dead from now on (its descriptor must not be used).
    for (auto& kv : d->images) {
        ImageObj* o = kv.second.get();
        if (o->alive && o->block == mem->id && o->offset < offset + layout->size && offset < o->offset + o->size) {
            o->alive = false;
            o->dead_why = "reused by a newer image";
        }
    }
    auto im = std::make_unique<ImageObj>();
    im->id = d->next_id++;
    im->format = static_cast<DkImageFormat>(layout->format);
    im->vk_format = vk_format(d, im->format);
    im->w = layout->dims[0];
    im->h = layout->dims[1];
    im->mips = layout->mips;
    im->flags = layout->flags;
    im->samples = 1u << layout->ms;
    im->block = mem->id;
    im->offset = offset;
    im->size = layout->size;
    if (im->vk_format == VK_FORMAT_UNDEFINED)
        return report(d, DkResult_NotImplemented, "dkImageInitialize", "format not available on the host device");
    if (!make_vk_image(d, im.get())) return;
    obj->id = im->id;
    d->images.emplace(im->id, std::move(im));
    bump(&Stats::images);
}

void dkImageDescriptorInitialize(DkImageDescriptor* obj, DkImageView const* view, bool usesLoadOrStore, bool decayMS) {
    std::memset(obj, 0, sizeof *obj);
    (void)decayMS;
    if (!view || !view->pImage || !view->pImage->id || usesLoadOrStore) return;
    obj->words[0] = kImgDescMagic;
    obj->words[1] = static_cast<std::uint32_t>(view->pImage->id);
    obj->words[2] = static_cast<std::uint32_t>(view->pImage->id >> 32);
    obj->words[3] = view->mipLevelOffset | std::uint32_t(view->mipLevelCount) << 8;
}
void dkSamplerDescriptorInitialize(DkSamplerDescriptor* obj, DkSampler const* s) {
    std::memset(obj, 0, sizeof *obj);
    obj->words[0] = kSmpDescMagic;
    obj->words[1] = std::uint32_t(s->minFilter) | std::uint32_t(s->magFilter) << 4 | std::uint32_t(s->mipFilter) << 8 |
                    std::uint32_t(s->wrapMode[0]) << 12 | std::uint32_t(s->wrapMode[1]) << 16 | std::uint32_t(s->wrapMode[2]) << 20 |
                    std::uint32_t(s->compareEnable ? 1 : 0) << 24 | std::uint32_t(s->compareOp) << 28;
    for (int i = 0; i < 4; ++i) std::memcpy(&obj->words[2 + i], &s->borderColor[i].value_f, 4);
    std::memcpy(&obj->words[6], &s->lodBias, 4);
    std::memcpy(&obj->words[7], &s->lodClampMax, 4);
}

DkSwapchain dkSwapchainCreate(DkSwapchainMaker const* m) {
    if (!m->device || !m->numImages) return nullptr;
    auto* s = new tag_DkSwapchain();
    s->dev = m->device;
    for (std::uint32_t i = 0; i < m->numImages; ++i) s->images.push_back(m->pImages[i]->id);
    return s;
}
void dkSwapchainDestroy(DkSwapchain s) { delete s; }

// ---- recording

void dkCmdBufBarrier(DkCmdBuf c, DkBarrier mode, uint32_t inv) {
    Cmd& x = record(c, Op::Barrier);
    x.a = mode;
    x.b = inv;
}
void dkCmdBufBindShaders(DkCmdBuf c, uint32_t mask, DkShader const* const shaders[], uint32_t n) {
    (void)mask;
    std::vector<std::uint64_t> ids;
    for (std::uint32_t i = 0; i < n; ++i) {
        if (!shaders[i] || !shaders[i]->valid) return report(c->dev, DkResult_BadInput, "dkCmdBufBindShaders", "invalid shader");
        ids.push_back(shaders[i]->id);
    }
    record(c, Op::Shaders, 8 * n).blob = bytes_of(ids.data(), ids.size());
}
static void bind_buffers(DkCmdBuf c, Op op, DkStage stage, uint32_t first, DkBufExtents const* b, uint32_t n) {
    if (stage != DkStage_Vertex && stage != DkStage_Fragment)
        return report(c->dev, DkResult_NotImplemented, "bind buffers", "vertex and fragment stages only");
    Cmd& x = record(c, op, 16 * n);
    x.a = static_cast<std::uint32_t>(stage_index(stage));
    x.b = first;
    x.blob = bytes_of(b, n);
}
void dkCmdBufBindUniformBuffers(DkCmdBuf c, DkStage stage, uint32_t first, DkBufExtents const b[], uint32_t n) {
    bind_buffers(c, Op::Ubo, stage, first, b, n);
}
void dkCmdBufBindStorageBuffers(DkCmdBuf c, DkStage stage, uint32_t first, DkBufExtents const b[], uint32_t n) {
    bind_buffers(c, Op::Ssbo, stage, first, b, n);
}
void dkCmdBufBindTextures(DkCmdBuf c, DkStage stage, uint32_t first, DkResHandle const h[], uint32_t n) {
    if (stage != DkStage_Vertex && stage != DkStage_Fragment)
        return report(c->dev, DkResult_NotImplemented, "dkCmdBufBindTextures", "vertex and fragment stages only");
    Cmd& x = record(c, Op::Textures, 4 * n);
    x.a = static_cast<std::uint32_t>(stage_index(stage));
    x.b = first;
    x.blob = bytes_of(h, n);
}
void dkCmdBufBindImageDescriptorSet(DkCmdBuf c, DkGpuAddr a, uint32_t n) {
    if (a % DK_IMAGE_DESCRIPTOR_ALIGNMENT) return report(c->dev, DkResult_MisalignedData, "dkCmdBufBindImageDescriptorSet", "set address");
    Cmd& x = record(c, Op::ImageSet);
    x.addr = a;
    x.a = n;
}
void dkCmdBufBindSamplerDescriptorSet(DkCmdBuf c, DkGpuAddr a, uint32_t n) {
    if (a % DK_SAMPLER_DESCRIPTOR_ALIGNMENT) return report(c->dev, DkResult_MisalignedData, "dkCmdBufBindSamplerDescriptorSet", "set address");
    Cmd& x = record(c, Op::SamplerSet);
    x.addr = a;
    x.a = n;
}
void dkCmdBufBindRenderTargets(DkCmdBuf c, DkImageView const* const colors[], uint32_t n, DkImageView const* depth) {
    if (n > 1) return report(c->dev, DkResult_NotImplemented, "dkCmdBufBindRenderTargets", "one colour target");
    Cmd& x = record(c, Op::Targets, 64);
    if (n == 1) x.v0 = view_ref(c, colors[0], "render target view");
    if (depth) x.v1 = view_ref(c, depth, "depth target view");
}
void dkCmdBufBindRasterizerState(DkCmdBuf c, DkRasterizerState const* s) { record(c, Op::Raster).blob = bytes_of(s, 1); }
void dkCmdBufBindColorState(DkCmdBuf c, DkColorState const* s) { record(c, Op::Color).blob = bytes_of(s, 1); }
void dkCmdBufBindColorWriteState(DkCmdBuf c, DkColorWriteState const* s) { record(c, Op::ColorWrite).blob = bytes_of(s, 1); }
void dkCmdBufBindBlendStates(DkCmdBuf c, uint32_t first, DkBlendState const s[], uint32_t n) {
    Cmd& x = record(c, Op::Blend);
    x.a = first;
    x.blob = bytes_of(s, n);
}
void dkCmdBufBindDepthStencilState(DkCmdBuf c, DkDepthStencilState const* s) { record(c, Op::DepthStencil).blob = bytes_of(s, 1); }
void dkCmdBufBindVtxAttribState(DkCmdBuf c, DkVtxAttribState const a[], uint32_t n) { record(c, Op::Attribs, 4 * n).blob = bytes_of(a, n); }
void dkCmdBufBindVtxBufferState(DkCmdBuf c, DkVtxBufferState const b[], uint32_t n) {
    record(c, Op::VtxBufState, 8 * n).blob = bytes_of(b, n);
}
void dkCmdBufBindVtxBuffers(DkCmdBuf c, uint32_t first, DkBufExtents const b[], uint32_t n) {
    Cmd& x = record(c, Op::VtxBufs, 16 * n);
    x.a = first;
    x.blob = bytes_of(b, n);
}
void dkCmdBufBindIdxBuffer(DkCmdBuf c, DkIdxFormat f, DkGpuAddr a) {
    Cmd& x = record(c, Op::IdxBuf);
    x.a = f;
    x.addr = a;
}
void dkCmdBufSetViewports(DkCmdBuf c, uint32_t first, DkViewport const v[], uint32_t n) {
    for (std::uint32_t i = 0; i < n; ++i) {
        Cmd& x = record(c, Op::Viewport, 24);
        x.a = first + i;
        std::memcpy(x.fl, &v[i], sizeof v[i]);
    }
}
void dkCmdBufSetScissors(DkCmdBuf c, uint32_t first, DkScissor const s[], uint32_t n) {
    for (std::uint32_t i = 0; i < n; ++i) {
        Cmd& x = record(c, Op::Scissor);
        x.a = first + i;
        x.b = s[i].x, x.c = s[i].y, x.d = s[i].width, x.e = s[i].height;
    }
}
void dkCmdBufSetBlendConst(DkCmdBuf c, float r, float g_, float b, float a) {
    Cmd& x = record(c, Op::BlendConst);
    x.fl[0] = r, x.fl[1] = g_, x.fl[2] = b, x.fl[3] = a;
}
void dkCmdBufSetStencil(DkCmdBuf c, DkFace face, uint8_t mask, uint8_t ref, uint8_t func) {
    if (face != DkFace_FrontAndBack) return report(c->dev, DkResult_NotImplemented, "dkCmdBufSetStencil", "front and back together only");
    Cmd& x = record(c, Op::Stencil);
    x.b = mask, x.c = ref, x.d = func;
}
void dkCmdBufClearColor(DkCmdBuf c, uint32_t target, uint32_t mask, const void* data) {
    Cmd& x = record(c, Op::ClearColor, 32);
    x.a = target;
    x.b = mask;
    std::memcpy(x.fl, data, 16);
}
void dkCmdBufClearDepthStencil(DkCmdBuf c, bool depth, float value, uint8_t mask, uint8_t stencil) {
    Cmd& x = record(c, Op::ClearZs, 24);
    x.a = depth ? 1 : 0;
    x.b = mask;
    x.c = stencil;
    x.fl[0] = value;
}
void dkCmdBufDraw(DkCmdBuf c, DkPrimitive prim, uint32_t count, uint32_t instances, uint32_t first, uint32_t first_instance) {
    Cmd& x = record(c, Op::Draw, 24);
    x.a = prim, x.b = count, x.c = first, x.d = instances, x.e = first_instance;
}
void dkCmdBufDrawIndexed(DkCmdBuf c, DkPrimitive prim, uint32_t count, uint32_t instances, uint32_t first, int32_t vtx_offset,
                         uint32_t first_instance) {
    Cmd& x = record(c, Op::DrawIndexed, 28);
    x.a = prim, x.b = count, x.c = first, x.d = instances, x.e = first_instance, x.f = vtx_offset;
}
void dkCmdBufBlitImage(DkCmdBuf c, DkImageView const* src, DkImageRect const* sr, DkImageView const* dst, DkImageRect const* dr, uint32_t flags,
                       uint32_t factor) {
    (void)factor;
    Cmd& x = record(c, Op::Blit, 96);
    x.v0 = view_ref(c, src, "blit source view");
    x.v1 = view_ref(c, dst, "blit destination view");
    x.a = flags;
    const DkImageRect r[2] = {*sr, *dr};
    x.blob = bytes_of(r, 2);
}
void dkCmdBufCopyBufferToImage(DkCmdBuf c, DkCopyBuf const* src, DkImageView const* dst, DkImageRect const* r, uint32_t flags) {
    (void)flags;
    Cmd& x = record(c, Op::CopyToImage, 64);
    x.v0 = view_ref(c, dst, "copy destination view");
    x.addr = src->addr, x.b = src->rowLength, x.c = src->imageHeight;
    x.blob = bytes_of(r, 1);
}
void dkCmdBufCopyImageToBuffer(DkCmdBuf c, DkImageView const* src, DkImageRect const* r, DkCopyBuf const* dst, uint32_t flags) {
    (void)flags;
    Cmd& x = record(c, Op::CopyToBuffer, 64);
    x.v0 = view_ref(c, src, "copy source view");
    x.addr = dst->addr, x.b = dst->rowLength, x.c = dst->imageHeight;
    x.blob = bytes_of(r, 1);
}

void dkCmdBufReportCounter(DkCmdBuf c, DkCounter type, DkGpuAddr addr) {
    Cmd& x = record(c, Op::Report, 16);
    x.a = 0;
    x.b = type;
    x.addr = addr;
}
void dkCmdBufReportValue(DkCmdBuf c, uint32_t value, DkGpuAddr addr) {
    Cmd& x = record(c, Op::Report, 16);
    x.a = 1;
    x.b = value;
    x.addr = addr;
}
void dkCmdBufResetCounter(DkCmdBuf, DkCounter) {}

void dkCmdBufBindMultisampleState(DkCmdBuf c, DkMultisampleState const* s) { record(c, Op::Multisample).blob = bytes_of(s, 1); }
void dkCmdBufSetDepthBias(DkCmdBuf c, float constant, float clamp, float slope) {
    Cmd& x = record(c, Op::DepthBias);
    x.fl[0] = constant, x.fl[1] = clamp, x.fl[2] = slope;
}
void dkCmdBufResolveImage(DkCmdBuf c, DkImageView const* src, DkImageView const* dst) {
    Cmd& x = record(c, Op::Resolve, 64);
    x.v0 = view_ref(c, src, "resolve source view");
    x.v1 = view_ref(c, dst, "resolve destination view");
}

void dkQueueSignalFence(DkQueue q, DkFence* f, bool flush) {
    (void)flush;
    if (!q || !f) return;
    f->queue = q;
    f->serial = q->dev->submitted;
}
DkResult dkFenceWait(DkFence* f, int64_t timeout_ns) {
    if (!f || !f->queue) return DkResult_Success;
    DkDevice d = static_cast<DkQueue>(f->queue)->dev;
    retire(d, false);
    for (const Submission& s : d->pending) {
        if (s.serial > f->serial) continue;
        if (timeout_ns == 0) return DkResult_Timeout;
        const std::uint64_t t = timeout_ns < 0 ? UINT64_MAX : static_cast<std::uint64_t>(timeout_ns);
        if (d->vk.vkWaitForFences(d->device, 1, &s.fence, VK_TRUE, t) == VK_TIMEOUT) return DkResult_Timeout;
    }
    retire(d, false);
    return DkResult_Success;
}

void dkCmdBufCopyImage(DkCmdBuf c, DkImageView const* src, DkImageRect const* sr, DkImageView const* dst, DkImageRect const* dr, uint32_t flags) {
    (void)flags;
    Cmd& x = record(c, Op::CopyImage, 96);
    x.v0 = view_ref(c, src, "image copy source view");
    x.v1 = view_ref(c, dst, "image copy destination view");
    const DkImageRect r[2] = {*sr, *dr};
    x.blob = bytes_of(r, 2);
}
