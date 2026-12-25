// SPDX-License-Identifier: GPL-3.0-or-later
#include "vk_compositor.hpp"

#include "fsr_easu_frag_spv.h"  // generated at build time from src/pgraph/shaders/fsr* (never committed)
#include "fsr_rcas_frag_spv.h"
#include "fsr_vert_spv.h"
#include "overlay_frag_spv.h"  // generated at build time from src/pgraph/shaders/overlay.* (never committed)
#include "overlay_vert_spv.h"

#include <algorithm>
#include <cstring>
#include <type_traits>

#include "../overlay/font.hpp"

namespace ngb::pgraph {

namespace {
constexpr int kAtlasCols = 128, kAtlasRows = 16;
constexpr int kCells = kAtlasCols * kAtlasRows;   // 2048 glyphs of 8x16
constexpr int kAtlasW = kAtlasCols * overlay::kGlyphW, kAtlasH = kAtlasRows * overlay::kGlyphH;
constexpr VkDeviceSize kCellBytes = overlay::kGlyphW * overlay::kGlyphH;
const VkImageSubresourceRange kColor = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

template <class T>
T handle(std::uint64_t v) {
    if constexpr (std::is_pointer<T>::value) return reinterpret_cast<T>(static_cast<std::uintptr_t>(v));
    else return static_cast<T>(v);
}

std::uint32_t pack(overlay::Color c) {
    return static_cast<std::uint32_t>(c.r) | static_cast<std::uint32_t>(c.g) << 8 | static_cast<std::uint32_t>(c.b) << 16 |
           static_cast<std::uint32_t>(c.a) << 24;
}
}  // namespace

bool VkCompositor::fail(const char* step, VkResult r) {
    err_ = std::string(step) + " failed (VkResult " + std::to_string(static_cast<int>(r)) + ")";
    return false;
}

bool VkCompositor::open(const VkShared& d) {
    close();
    if (!d.gipa || !d.instance || !d.device) return fail("shared device", VK_ERROR_INITIALIZATION_FAILED);
#define NGB_CO_LOAD_I(fn) vk_.fn = reinterpret_cast<PFN_vk##fn>(d.gipa(d.instance, "vk" #fn));
    NGB_CO_INSTANCE_FNS(NGB_CO_LOAD_I)
#undef NGB_CO_LOAD_I
    if (!vk_.GetDeviceProcAddr) return fail("vkGetDeviceProcAddr", VK_ERROR_INITIALIZATION_FAILED);
    dev_ = d.device;
#define NGB_CO_LOAD_D(fn)                                                                    \
    vk_.fn = reinterpret_cast<PFN_vk##fn>(vk_.GetDeviceProcAddr(dev_, "vk" #fn));            \
    if (!vk_.fn) { dev_ = VK_NULL_HANDLE; return fail("missing-vk" #fn, VK_ERROR_INITIALIZATION_FAILED); }
    NGB_CO_DEVICE_FNS(NGB_CO_LOAD_D)
#undef NGB_CO_LOAD_D
    qlock_ = d.queue_lock;
    vk_.GetPhysicalDeviceMemoryProperties(d.phys, &memp_);

    // Font atlas.
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8_UNORM;
    ii.extent = {kAtlasW, kAtlasH, 1};
    ii.mipLevels = ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkResult r = vk_.CreateImage(dev_, &ii, nullptr, &atlas_);
    if (r != VK_SUCCESS) return fail("vkCreateImage (atlas)", r);
    VkMemoryRequirements mr;
    vk_.GetImageMemoryRequirements(dev_, atlas_, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = UINT32_MAX;
    for (std::uint32_t i = 0; i < memp_.memoryTypeCount && ai.memoryTypeIndex == UINT32_MAX; ++i)
        if (mr.memoryTypeBits & (1u << i)) ai.memoryTypeIndex = i;
    if ((r = vk_.AllocateMemory(dev_, &ai, nullptr, &atlas_mem_)) != VK_SUCCESS) return fail("vkAllocateMemory (atlas)", r);
    vk_.BindImageMemory(dev_, atlas_, atlas_mem_, 0);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = atlas_;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R8_UNORM;
    vi.subresourceRange = kColor;
    if ((r = vk_.CreateImageView(dev_, &vi, nullptr, &atlas_view_)) != VK_SUCCESS) return fail("vkCreateImageView (atlas)", r);
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if ((r = vk_.CreateSampler(dev_, &si, nullptr, &sampler_)) != VK_SUCCESS) return fail("vkCreateSampler", r);

    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 1;
    dli.pBindings = &b;
    if ((r = vk_.CreateDescriptorSetLayout(dev_, &dli, nullptr, &dsl_)) != VK_SUCCESS)
        return fail("vkCreateDescriptorSetLayout", r);
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &ps;
    if ((r = vk_.CreateDescriptorPool(dev_, &dpi, nullptr, &dpool_)) != VK_SUCCESS) return fail("vkCreateDescriptorPool", r);
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = dpool_;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &dsl_;
    if ((r = vk_.AllocateDescriptorSets(dev_, &dai, &set_)) != VK_SUCCESS) return fail("vkAllocateDescriptorSets", r);
    VkDescriptorImageInfo dii{sampler_, atlas_view_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set_;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &dii;
    vk_.UpdateDescriptorSets(dev_, 1, &w, 0, nullptr);
    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT, 0, 8};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &dsl_;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    if ((r = vk_.CreatePipelineLayout(dev_, &pli, nullptr, &pl_)) != VK_SUCCESS) return fail("vkCreatePipelineLayout", r);
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = sizeof(kOverlayVertSpv);
    smi.pCode = kOverlayVertSpv;
    if ((r = vk_.CreateShaderModule(dev_, &smi, nullptr, &vs_)) != VK_SUCCESS) return fail("overlay vertex shader", r);
    smi.codeSize = sizeof(kOverlayFragSpv);
    smi.pCode = kOverlayFragSpv;
    if ((r = vk_.CreateShaderModule(dev_, &smi, nullptr, &fs_)) != VK_SUCCESS) return fail("overlay fragment shader", r);
    for (Buf& g : glyph_staging_)
        if (!make_buffer(kCells * kCellBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &g)) return false;
    return true;
}

void VkCompositor::close() {
    if (!dev_) return;
    if (qlock_) {
        std::lock_guard<std::mutex> g(*qlock_);
        vk_.DeviceWaitIdle(dev_);
    } else {
        vk_.DeviceWaitIdle(dev_);
    }
    drop_targets();
    fsr_close();
    for (Buf& b : vtx_) free_buffer(b);
    for (Buf& b : glyph_staging_) free_buffer(b);
    if (pipe_) vk_.DestroyPipeline(dev_, pipe_, nullptr);
    if (rp_) vk_.DestroyRenderPass(dev_, rp_, nullptr);
    if (vs_) vk_.DestroyShaderModule(dev_, vs_, nullptr);
    if (fs_) vk_.DestroyShaderModule(dev_, fs_, nullptr);
    if (pl_) vk_.DestroyPipelineLayout(dev_, pl_, nullptr);
    if (dpool_) vk_.DestroyDescriptorPool(dev_, dpool_, nullptr);
    if (dsl_) vk_.DestroyDescriptorSetLayout(dev_, dsl_, nullptr);
    if (sampler_) vk_.DestroySampler(dev_, sampler_, nullptr);
    if (atlas_view_) vk_.DestroyImageView(dev_, atlas_view_, nullptr);
    if (atlas_) vk_.DestroyImage(dev_, atlas_, nullptr);
    if (atlas_mem_) vk_.FreeMemory(dev_, atlas_mem_, nullptr);
    pipe_ = VK_NULL_HANDLE;
    rp_ = VK_NULL_HANDLE;
    vs_ = fs_ = VK_NULL_HANDLE;
    pl_ = VK_NULL_HANDLE;
    dpool_ = VK_NULL_HANDLE;
    set_ = VK_NULL_HANDLE;
    dsl_ = VK_NULL_HANDLE;
    sampler_ = VK_NULL_HANDLE;
    atlas_view_ = VK_NULL_HANDLE;
    atlas_ = VK_NULL_HANDLE;
    atlas_mem_ = VK_NULL_HANDLE;
    atlas_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    glyphs_.clear();
    next_cell_ = 1;
    fmt_ = VK_FORMAT_UNDEFINED;
    dev_ = VK_NULL_HANDLE;
    qlock_ = nullptr;
}

bool VkCompositor::make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, Buf* b) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    VkResult r = vk_.CreateBuffer(dev_, &bi, nullptr, &b->buf);
    if (r != VK_SUCCESS) return fail("vkCreateBuffer", r);
    VkMemoryRequirements mr;
    vk_.GetBufferMemoryRequirements(dev_, b->buf, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = UINT32_MAX;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (std::uint32_t i = 0; i < memp_.memoryTypeCount && ai.memoryTypeIndex == UINT32_MAX; ++i)
        if ((mr.memoryTypeBits & (1u << i)) && (memp_.memoryTypes[i].propertyFlags & want) == want) ai.memoryTypeIndex = i;
    if (ai.memoryTypeIndex == UINT32_MAX) return fail("no host-coherent memory", VK_ERROR_FEATURE_NOT_PRESENT);
    if ((r = vk_.AllocateMemory(dev_, &ai, nullptr, &b->mem)) != VK_SUCCESS) return fail("vkAllocateMemory", r);
    vk_.BindBufferMemory(dev_, b->buf, b->mem, 0);
    if ((r = vk_.MapMemory(dev_, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map)) != VK_SUCCESS) return fail("vkMapMemory", r);
    b->size = size;
    return true;
}

void VkCompositor::free_buffer(Buf& b) {
    if (b.map) vk_.UnmapMemory(dev_, b.mem);
    if (b.buf) vk_.DestroyBuffer(dev_, b.buf, nullptr);
    if (b.mem) vk_.FreeMemory(dev_, b.mem, nullptr);
    b = Buf{};
}

void VkCompositor::drop_targets() {
    for (auto& t : targets_) {
        if (t.second.fb) vk_.DestroyFramebuffer(dev_, t.second.fb, nullptr);
        if (t.second.view) vk_.DestroyImageView(dev_, t.second.view, nullptr);
    }
    targets_.clear();
}

// Render pass and pipeline for the target format: one colour attachment, loaded (the blit is under the overlay),
// kept in COLOR_ATTACHMENT_OPTIMAL; straight-alpha blending as raster.cpp's blend_pixel.
bool VkCompositor::make_pipeline(VkFormat fmt) {
    if (fmt == fmt_ && pipe_) return true;
    if (pipe_ || rp_) {
        if (qlock_) {
            std::lock_guard<std::mutex> g(*qlock_);
            vk_.DeviceWaitIdle(dev_);
        } else {
            vk_.DeviceWaitIdle(dev_);
        }
        drop_targets();
        if (pipe_) vk_.DestroyPipeline(dev_, pipe_, nullptr);
        if (rcas_pipe_) vk_.DestroyPipeline(dev_, rcas_pipe_, nullptr);
        if (rp_) vk_.DestroyRenderPass(dev_, rp_, nullptr);
        pipe_ = VK_NULL_HANDLE;
        rcas_pipe_ = VK_NULL_HANDLE;
        rp_ = VK_NULL_HANDLE;
    }
    VkAttachmentDescription att{};
    att.format = fmt;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    VkResult r = vk_.CreateRenderPass(dev_, &rpi, nullptr, &rp_);
    if (r != VK_SUCCESS) return fail("vkCreateRenderPass (overlay)", r);

    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = vs_;
    st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = fs_;
    st[1].pName = "main";
    VkVertexInputBindingDescription vb{0, sizeof(Vtx), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[3] = {{0, 0, VK_FORMAT_R32G32_SFLOAT, 0},
                                               {1, 0, VK_FORMAT_R32G32_SFLOAT, 8},
                                               {2, 0, VK_FORMAT_R8G8B8A8_UNORM, 16}};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = 3;
    vi.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba{};
    ba.blendEnable = VK_TRUE;
    ba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.colorBlendOp = VK_BLEND_OP_ADD;
    ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.stageCount = 2;
    gi.pStages = st;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &ds;
    gi.layout = pl_;
    gi.renderPass = rp_;
    if ((r = vk_.CreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gi, nullptr, &pipe_)) != VK_SUCCESS)
        return fail("vkCreateGraphicsPipelines (overlay)", r);
    fmt_ = fmt;
    return true;
}

VkCompositor::Target* VkCompositor::target_for(const present::GpuTarget& t) {
    if (t.generation != generation_) {   // the backend recreated its images (and waited for the device first)
        drop_targets();
        generation_ = t.generation;
    }
    const VkImage img = handle<VkImage>(t.image);
    auto it = targets_.find(img);
    if (it != targets_.end()) return &it->second;
    Target tg;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = static_cast<VkFormat>(t.format);
    vi.subresourceRange = kColor;
    VkResult r = vk_.CreateImageView(dev_, &vi, nullptr, &tg.view);
    if (r != VK_SUCCESS) {
        fail("vkCreateImageView (target)", r);
        return nullptr;
    }
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = rp_;
    fi.attachmentCount = 1;
    fi.pAttachments = &tg.view;
    fi.width = static_cast<std::uint32_t>(t.extent.w);
    fi.height = static_cast<std::uint32_t>(t.extent.h);
    fi.layers = 1;
    if ((r = vk_.CreateFramebuffer(dev_, &fi, nullptr, &tg.fb)) != VK_SUCCESS) {
        vk_.DestroyImageView(dev_, tg.view, nullptr);
        fail("vkCreateFramebuffer (target)", r);
        return nullptr;
    }
    return &targets_.emplace(img, tg).first->second;
}

// Atlas cell of a code point; queues its upload the first time. -1 when the glyph is empty (a space) or the atlas
// has no free cell this frame (the glyph is skipped once; record() recycles the atlas before the next frame).
int VkCompositor::glyph_slot(std::uint32_t cp, std::vector<std::uint32_t>* uploads) {
    auto it = glyphs_.find(cp);
    if (it != glyphs_.end()) return it->second;
    std::uint8_t rows[overlay::kGlyphH];
    overlay::glyph_rows(cp, rows);
    bool any = false;
    for (std::uint8_t r : rows) any = any || r != 0;
    if (!any) {
        glyphs_.emplace(cp, -1);
        return -1;
    }
    if (next_cell_ >= kCells) return -1;
    const int cell = next_cell_++;
    glyphs_.emplace(cp, cell);
    uploads->push_back(static_cast<std::uint32_t>(cell) << 21 | (cp & 0x1FFFFFu));
    return cell;
}

void VkCompositor::build(const overlay::DrawList& dl, std::vector<Vtx>* v, std::vector<std::uint32_t>* uploads) {
    auto quad = [&](float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, std::uint32_t c) {
        const Vtx a{x0, y0, u0, v0, c}, b{x1, y0, u1, v0, c}, cc{x1, y1, u1, v1, c}, d{x0, y1, u0, v1, c};
        v->insert(v->end(), {a, b, cc, a, cc, d});
    };
    std::string tmp;
    for (const overlay::DrawCmd& c : dl.cmds) {
        const std::uint32_t col = pack(c.color);
        if (c.color.a == 0) continue;
        if (c.type == overlay::CmdType::Rect) {
            if (c.w <= 0 || c.h <= 0) continue;
            quad(float(c.x), float(c.y), float(c.x + c.w), float(c.y + c.h), 0.5f, 0.5f, 0.5f, 0.5f, col);   // solid cell 0
            continue;
        }
        const std::string& s = dl.string_of(c, &tmp);
        const char* p = s.c_str();
        const char* end = p + s.size();
        int pen = c.x;
        const int gw = overlay::kGlyphW * c.scale, gh = overlay::kGlyphH * c.scale;
        while (p < end) {
            const std::uint32_t cp = overlay::next_codepoint(&p, end);
            const int cell = glyph_slot(cp, uploads);
            if (cell > 0) {
                const float u0 = float((cell % kAtlasCols) * overlay::kGlyphW), v0 = float((cell / kAtlasCols) * overlay::kGlyphH);
                quad(float(pen), float(c.y), float(pen + gw), float(c.y + gh), u0, v0, u0 + overlay::kGlyphW,
                     v0 + overlay::kGlyphH, col);
            }
            pen += gw;
        }
    }
}

bool VkCompositor::record(const present::GpuTarget& t, const GpuFrameHandle* src, const overlay::DrawList& dl,
                          overlay::Color clear, Filter filter, present::GpuTargetState* out, const Picture* picture) {
    if (!src) return record(t, static_cast<const GpuFrame*>(nullptr), dl, clear, filter, out, picture);
    GpuFrame f;   // the handle's integers are this backend's own Vulkan handles
    f.image = reinterpret_cast<VkImage>(static_cast<std::uintptr_t>(src->image));
    f.view = reinterpret_cast<VkImageView>(static_cast<std::uintptr_t>(src->view));
    f.format = static_cast<VkFormat>(src->format);
    f.layout = static_cast<VkImageLayout>(src->layout);
    f.w = src->w;
    f.h = src->h;
    f.seq = src->seq;
    f.has_alpha = src->has_alpha;
    return record(t, &f, dl, clear, filter, out, picture);
}

bool VkCompositor::record(const present::GpuTarget& t, const GpuFrame* src, const overlay::DrawList& dl,
                          overlay::Color clear, Filter filter, present::GpuTargetState* out, const Picture* picture) {
    if (!dev_ || t.slot >= kSlots || t.extent.w <= 0 || t.extent.h <= 0) return fail("record", VK_ERROR_INITIALIZATION_FAILED);
    const VkCommandBuffer cmd = handle<VkCommandBuffer>(t.cmd);
    const VkImage dst = handle<VkImage>(t.image);

    // 1. The game frame, scaled to the whole target (the CPU path's present_over stretches the same way).
    if (src && src->image) {
        // The snapshot's copy was submitted earlier on this queue; this barrier makes its writes visible to the blit.
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vk_.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr,
                               0, nullptr);
        // The picture rectangle: the whole target, or a pillarbox (the bars are cleared black first).
        int px0 = 0, py0 = 0, px1 = t.extent.w, py1 = t.extent.h;
        if (picture && picture->x1 > picture->x0 && picture->y1 > picture->y0) {
            px0 = std::max(0, picture->x0);
            py0 = std::max(0, picture->y0);
            px1 = std::min(t.extent.w, picture->x1);
            py1 = std::min(t.extent.h, picture->y1);
        }
        const bool partial = px0 != 0 || py0 != 0 || px1 != t.extent.w || py1 != t.extent.h;
        if (partial) {
            VkClearColorValue cv{};
            cv.float32[3] = 1.0f;   // opaque black bars
            vk_.CmdClearColorImage(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &kColor);
            VkMemoryBarrier cb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};   // the clear's write before the blit's (same stage: WAW)
            cb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            cb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vk_.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &cb, 0, nullptr,
                                   0, nullptr);
        }
        const int pw = px1 - px0, ph = py1 - py0;
        const bool upscale = src->w <= pw && src->h <= ph && (src->w < pw || src->h < ph);
        if (filter == Filter::Fsr && upscale && src->view && fsr_prepare(t, pw, ph)) {
            fsr_record(cmd, t, *src, px0, py0, px1, py1);
        } else {
            // Stable 30 prewarm: the FSR objects are made on a Linear frame (once), not at the level that engages them.
            if (fsr_prewarm_ && filter != Filter::Fsr && src->view && !fsr_ready() && !fsr_failed_) fsr_prepare(t, pw, ph);
            VkImageBlit bl{};
            bl.srcSubresource = bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bl.srcOffsets[1] = {src->w, src->h, 1};
            bl.dstOffsets[0] = {px0, py0, 0};
            bl.dstOffsets[1] = {px1, py1, 1};
            const bool same = src->w == pw && src->h == ph;
            vk_.CmdBlitImage(cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             1, &bl, same || filter == Filter::Nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        }
    } else {
        VkClearColorValue cv{};
        cv.float32[0] = clear.r / 255.0f;
        cv.float32[1] = clear.g / 255.0f;
        cv.float32[2] = clear.b / 255.0f;
        cv.float32[3] = 1.0f;
        vk_.CmdClearColorImage(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &kColor);
    }
    out->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    out->stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    out->access = VK_ACCESS_TRANSFER_WRITE_BIT;
    if (dl.cmds.empty()) return true;

    // 2. The overlay. Recycle the atlas when it is nearly full (cells are rewritten after the barrier below, which
    // orders the copy after every earlier frame's reads on this queue).
    if (next_cell_ > kCells - 256) {
        glyphs_.clear();
        next_cell_ = 1;
    }
    std::vector<Vtx> verts;
    std::vector<std::uint32_t> uploads;
    verts.reserve(dl.cmds.size() * 6);
    const bool first = atlas_layout_ == VK_IMAGE_LAYOUT_UNDEFINED;
    if (first) uploads.push_back(0);   // cell 0: solid
    build(dl, &verts, &uploads);
    if (verts.empty() && uploads.empty()) return true;
    if (!make_pipeline(static_cast<VkFormat>(t.format))) return false;
    Target* tg = target_for(t);
    if (!tg) return false;

    if (!uploads.empty()) {
        Buf& sb = glyph_staging_[t.slot];
        std::vector<VkBufferImageCopy> cps;
        cps.reserve(uploads.size());
        VkDeviceSize off = 0;
        for (std::uint32_t u : uploads) {
            const int cell = static_cast<int>(u >> 21);
            std::uint8_t* px = static_cast<std::uint8_t*>(sb.map) + off;
            std::uint8_t rows[overlay::kGlyphH];
            if (cell == 0) std::memset(rows, 0xFF, sizeof rows);
            else overlay::glyph_rows(u & 0x1FFFFFu, rows);
            for (int y = 0; y < overlay::kGlyphH; ++y)
                for (int x = 0; x < overlay::kGlyphW; ++x) px[y * overlay::kGlyphW + x] = (rows[y] & (0x80 >> x)) ? 255 : 0;
            VkBufferImageCopy cp{};
            cp.bufferOffset = off;
            cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            cp.imageOffset = {(cell % kAtlasCols) * overlay::kGlyphW, (cell / kAtlasCols) * overlay::kGlyphH, 0};
            cp.imageExtent = {overlay::kGlyphW, overlay::kGlyphH, 1};
            cps.push_back(cp);
            off += kCellBytes;
        }
        VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        ib.srcAccessMask = 0;
        ib.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ib.oldLayout = first ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ib.image = atlas_;
        ib.subresourceRange = kColor;
        vk_.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                               nullptr, 1, &ib);
        vk_.CmdCopyBufferToImage(cmd, sb.buf, atlas_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 static_cast<std::uint32_t>(cps.size()), cps.data());
        ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vk_.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                               nullptr, 1, &ib);
        atlas_layout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        glyph_uploads_ += uploads.size();
    }
    if (verts.empty()) return true;

    Buf& vb = vtx_[t.slot];
    const VkDeviceSize vbytes = verts.size() * sizeof(Vtx);
    if (vb.size < vbytes) {   // the slot's previous submit is complete: its buffer can go
        free_buffer(vb);
        VkDeviceSize sz = 64 * 1024;
        while (sz < vbytes) sz *= 2;
        if (!make_buffer(sz, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &vb)) return false;
    }
    std::memcpy(vb.map, verts.data(), static_cast<std::size_t>(vbytes));
    quads_ += verts.size() / 6;

    VkImageMemoryBarrier tb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    tb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    tb.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    tb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    tb.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    tb.srcQueueFamilyIndex = tb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    tb.image = dst;
    tb.subresourceRange = kColor;
    vk_.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0,
                           nullptr, 0, nullptr, 1, &tb);
    VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rb.renderPass = rp_;
    rb.framebuffer = tg->fb;
    rb.renderArea = {{0, 0}, {static_cast<std::uint32_t>(t.extent.w), static_cast<std::uint32_t>(t.extent.h)}};
    vk_.CmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vk_.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_);
    vk_.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_, 0, 1, &set_, 0, nullptr);
    const float inv[2] = {1.0f / t.extent.w, 1.0f / t.extent.h};
    vk_.CmdPushConstants(cmd, pl_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof inv, inv);
    VkViewport vpt{0.0f, 0.0f, float(t.extent.w), float(t.extent.h), 0.0f, 1.0f};
    vk_.CmdSetViewport(cmd, 0, 1, &vpt);
    VkRect2D sc{{0, 0}, {static_cast<std::uint32_t>(t.extent.w), static_cast<std::uint32_t>(t.extent.h)}};
    vk_.CmdSetScissor(cmd, 0, 1, &sc);
    const VkDeviceSize zero = 0;
    vk_.CmdBindVertexBuffers(cmd, 0, 1, &vb.buf, &zero);
    vk_.CmdDraw(cmd, static_cast<std::uint32_t>(verts.size()), 1, 0, 0);
    vk_.CmdEndRenderPass(cmd);
    out->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    out->stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    out->access = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    return true;
}

// ---- FSR1 (AMD FidelityFX Super Resolution 1: EASU + RCAS; shaders src/pgraph/shaders/fsr_*.frag) -----------------

namespace {
struct FsrPush {
    float size[4];          // source w, h, output w, h
    std::int32_t origin[2];  // output pixel at the pass's (0,0)
    float sharp;            // RCAS stops
    float pad;
};
constexpr VkFormat kMidFormat = VK_FORMAT_R8G8B8A8_UNORM;
}  // namespace

std::uint32_t VkCompositor::memory_type(std::uint32_t bits, VkMemoryPropertyFlags want) const {
    for (std::uint32_t i = 0; i < memp_.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (memp_.memoryTypes[i].propertyFlags & want) == want) return i;
    for (std::uint32_t i = 0; i < memp_.memoryTypeCount; ++i)
        if (bits & (1u << i)) return i;
    return UINT32_MAX;
}

bool VkCompositor::fsr_fail(const char* step, VkResult r) {
    fsr_err_ = std::string(step) + " failed (VkResult " + std::to_string(static_cast<int>(r)) + ")";
    fsr_failed_ = true;
    return false;
}

// Full-screen-triangle pipeline (no vertex input, no blending, viewport and scissor dynamic) for an FSR pass.
bool VkCompositor::fsr_pipeline(VkRenderPass rp, VkShaderModule fs, VkPipeline* out) {
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = fsr_vs_;
    st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = fs;
    st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba{};
    ba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gi.stageCount = 2;
    gi.pStages = st;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &ds;
    gi.layout = fsr_pl_;
    gi.renderPass = rp;
    const VkResult r = vk_.CreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gi, nullptr, out);
    return r == VK_SUCCESS || fsr_fail("vkCreateGraphicsPipelines (fsr)", r);
}

// Samplers, descriptor sets, layout, shaders, the EASU render pass and pipeline. Once; a failure turns FSR off for good.
bool VkCompositor::fsr_open() {
    if (easu_pipe_) return true;
    if (fsr_failed_) return false;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;   // EASU's gathers read the 2x2 footprint; the filter is unused there
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkResult r = vk_.CreateSampler(dev_, &si, nullptr, &fsr_linear_);
    if (r != VK_SUCCESS) return fsr_fail("vkCreateSampler (fsr)", r);
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 1;
    dli.pBindings = &b;
    if ((r = vk_.CreateDescriptorSetLayout(dev_, &dli, nullptr, &fsr_dsl_)) != VK_SUCCESS)
        return fsr_fail("vkCreateDescriptorSetLayout (fsr)", r);
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSlots + 1};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = kSlots + 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &ps;
    if ((r = vk_.CreateDescriptorPool(dev_, &dpi, nullptr, &fsr_dpool_)) != VK_SUCCESS)
        return fsr_fail("vkCreateDescriptorPool (fsr)", r);
    VkDescriptorSetLayout layouts[kSlots + 1];
    for (VkDescriptorSetLayout& l : layouts) l = fsr_dsl_;
    VkDescriptorSet sets[kSlots + 1];
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = fsr_dpool_;
    dai.descriptorSetCount = kSlots + 1;
    dai.pSetLayouts = layouts;
    if ((r = vk_.AllocateDescriptorSets(dev_, &dai, sets)) != VK_SUCCESS) return fsr_fail("vkAllocateDescriptorSets (fsr)", r);
    for (std::uint32_t i = 0; i < kSlots; ++i) easu_set_[i] = sets[i];
    rcas_set_ = sets[kSlots];
    VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(FsrPush)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &fsr_dsl_;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    if ((r = vk_.CreatePipelineLayout(dev_, &pli, nullptr, &fsr_pl_)) != VK_SUCCESS)
        return fsr_fail("vkCreatePipelineLayout (fsr)", r);
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = sizeof(kFsrVertSpv);
    smi.pCode = kFsrVertSpv;
    if ((r = vk_.CreateShaderModule(dev_, &smi, nullptr, &fsr_vs_)) != VK_SUCCESS) return fsr_fail("fsr vertex shader", r);
    smi.codeSize = sizeof(kFsrEasuFragSpv);
    smi.pCode = kFsrEasuFragSpv;
    if ((r = vk_.CreateShaderModule(dev_, &smi, nullptr, &easu_fs_)) != VK_SUCCESS) return fsr_fail("fsr easu shader", r);
    smi.codeSize = sizeof(kFsrRcasFragSpv);
    smi.pCode = kFsrRcasFragSpv;
    if ((r = vk_.CreateShaderModule(dev_, &smi, nullptr, &rcas_fs_)) != VK_SUCCESS) return fsr_fail("fsr rcas shader", r);

    // EASU writes the whole intermediate image (contents discarded on load) and leaves it ready for RCAS's reads. The
    // dependencies order this frame's write after the previous frame's RCAS read of the same image (same queue).
    VkAttachmentDescription att{};
    att.format = kMidFormat;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency dep[2]{};
    dep[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    dep[0].dstSubpass = 0;
    dep[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[0].srcAccessMask = 0;
    dep[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].srcSubpass = 0;
    dep[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    dep[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    rpi.dependencyCount = 2;
    rpi.pDependencies = dep;
    if ((r = vk_.CreateRenderPass(dev_, &rpi, nullptr, &easu_rp_)) != VK_SUCCESS) return fsr_fail("vkCreateRenderPass (easu)", r);
    return fsr_pipeline(easu_rp_, easu_fs_, &easu_pipe_);
}

void VkCompositor::fsr_close() {
    if (mid_fb_) vk_.DestroyFramebuffer(dev_, mid_fb_, nullptr);
    if (mid_view_) vk_.DestroyImageView(dev_, mid_view_, nullptr);
    if (mid_) vk_.DestroyImage(dev_, mid_, nullptr);
    if (mid_mem_) vk_.FreeMemory(dev_, mid_mem_, nullptr);
    if (easu_pipe_) vk_.DestroyPipeline(dev_, easu_pipe_, nullptr);
    if (rcas_pipe_) vk_.DestroyPipeline(dev_, rcas_pipe_, nullptr);
    if (easu_rp_) vk_.DestroyRenderPass(dev_, easu_rp_, nullptr);
    for (VkShaderModule m : {fsr_vs_, easu_fs_, rcas_fs_})
        if (m) vk_.DestroyShaderModule(dev_, m, nullptr);
    if (fsr_pl_) vk_.DestroyPipelineLayout(dev_, fsr_pl_, nullptr);
    if (fsr_dpool_) vk_.DestroyDescriptorPool(dev_, fsr_dpool_, nullptr);
    if (fsr_dsl_) vk_.DestroyDescriptorSetLayout(dev_, fsr_dsl_, nullptr);
    if (fsr_linear_) vk_.DestroySampler(dev_, fsr_linear_, nullptr);
    mid_fb_ = VK_NULL_HANDLE;
    mid_view_ = VK_NULL_HANDLE;
    mid_ = VK_NULL_HANDLE;
    mid_mem_ = VK_NULL_HANDLE;
    mid_w_ = mid_h_ = 0;
    easu_pipe_ = rcas_pipe_ = VK_NULL_HANDLE;
    easu_rp_ = VK_NULL_HANDLE;
    fsr_vs_ = easu_fs_ = rcas_fs_ = VK_NULL_HANDLE;
    fsr_pl_ = VK_NULL_HANDLE;
    fsr_dpool_ = VK_NULL_HANDLE;
    for (VkDescriptorSet& d : easu_set_) d = VK_NULL_HANDLE;
    rcas_set_ = VK_NULL_HANDLE;
    fsr_dsl_ = VK_NULL_HANDLE;
    fsr_linear_ = VK_NULL_HANDLE;
    fsr_failed_ = false;
    fsr_err_.clear();
}

// The intermediate image at the picture size (recreated when the picture size changes: dock change, pillarbox).
bool VkCompositor::fsr_mid(int w, int h) {
    if (mid_ && mid_w_ == w && mid_h_ == h) return true;
    if (mid_) {   // an earlier frame's passes may still read it
        if (qlock_) {
            std::lock_guard<std::mutex> g(*qlock_);
            vk_.DeviceWaitIdle(dev_);
        } else {
            vk_.DeviceWaitIdle(dev_);
        }
        vk_.DestroyFramebuffer(dev_, mid_fb_, nullptr);
        vk_.DestroyImageView(dev_, mid_view_, nullptr);
        vk_.DestroyImage(dev_, mid_, nullptr);
        vk_.FreeMemory(dev_, mid_mem_, nullptr);
        mid_fb_ = VK_NULL_HANDLE;
        mid_view_ = VK_NULL_HANDLE;
        mid_ = VK_NULL_HANDLE;
        mid_mem_ = VK_NULL_HANDLE;
        mid_w_ = mid_h_ = 0;
    }
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = kMidFormat;
    ii.extent = {static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), 1};
    ii.mipLevels = ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VkResult r = vk_.CreateImage(dev_, &ii, nullptr, &mid_);
    if (r != VK_SUCCESS) return fsr_fail("vkCreateImage (fsr)", r);
    VkMemoryRequirements mr;
    vk_.GetImageMemoryRequirements(dev_, mid_, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if ((r = vk_.AllocateMemory(dev_, &ai, nullptr, &mid_mem_)) != VK_SUCCESS) return fsr_fail("vkAllocateMemory (fsr)", r);
    vk_.BindImageMemory(dev_, mid_, mid_mem_, 0);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = mid_;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = kMidFormat;
    vi.subresourceRange = kColor;
    if ((r = vk_.CreateImageView(dev_, &vi, nullptr, &mid_view_)) != VK_SUCCESS) return fsr_fail("vkCreateImageView (fsr)", r);
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = easu_rp_;
    fi.attachmentCount = 1;
    fi.pAttachments = &mid_view_;
    fi.width = static_cast<std::uint32_t>(w);
    fi.height = static_cast<std::uint32_t>(h);
    fi.layers = 1;
    if ((r = vk_.CreateFramebuffer(dev_, &fi, nullptr, &mid_fb_)) != VK_SUCCESS) return fsr_fail("vkCreateFramebuffer (fsr)", r);
    VkDescriptorImageInfo dii{sampler_, mid_view_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};   // texelFetch: filter unused
    VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wr.dstSet = rcas_set_;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &dii;
    vk_.UpdateDescriptorSets(dev_, 1, &wr, 0, nullptr);
    mid_w_ = w;
    mid_h_ = h;
    return true;
}

// Every object the FSR passes need, before anything is recorded: false = record the Linear blit instead.
bool VkCompositor::fsr_prepare(const present::GpuTarget& t, int w, int h) {
    if (!fsr_open() || !fsr_mid(w, h)) return false;
    if (!make_pipeline(static_cast<VkFormat>(t.format))) {
        fsr_err_ = err_;
        fsr_failed_ = true;
        return false;
    }
    if (!rcas_pipe_ && !fsr_pipeline(rp_, rcas_fs_, &rcas_pipe_)) return false;
    if (!target_for(t)) {
        fsr_err_ = err_;
        fsr_failed_ = true;
        return false;
    }
    return true;
}

// EASU: the frame (sampled, so it leaves TRANSFER_SRC_OPTIMAL for the pass and comes back) upscaled into mid_; RCAS:
// mid_ sharpened into the picture rectangle of the target. The target enters and leaves in TRANSFER_DST_OPTIMAL, as
// after the blit, so the overlay pass and the backend see the same state either way.
void VkCompositor::fsr_record(VkCommandBuffer cmd, const present::GpuTarget& t, const GpuFrame& src, int px0, int py0, int px1,
                              int py1) {
    const VkImage dst = handle<VkImage>(t.image);
    VkDescriptorImageInfo dii{fsr_linear_, src.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wr.dstSet = easu_set_[t.slot];   // the slot's previous submit is complete
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &dii;
    vk_.UpdateDescriptorSets(dev_, 1, &wr, 0, nullptr);

    VkImageMemoryBarrier sb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    sb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;   // snapshot copy or ping-pong pass
    sb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    sb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    sb.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    sb.srcQueueFamilyIndex = sb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    sb.image = src.image;
    sb.subresourceRange = kColor;
    vk_.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &sb);
    const int pw = px1 - px0, ph = py1 - py0;
    FsrPush pc{{static_cast<float>(src.w), static_cast<float>(src.h), static_cast<float>(pw), static_cast<float>(ph)},
               {0, 0}, fsr_sharp_, 0.0f};
    VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rb.renderPass = easu_rp_;
    rb.framebuffer = mid_fb_;
    rb.renderArea = {{0, 0}, {static_cast<std::uint32_t>(pw), static_cast<std::uint32_t>(ph)}};
    vk_.CmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vk_.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, easu_pipe_);
    vk_.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, fsr_pl_, 0, 1, &easu_set_[t.slot], 0, nullptr);
    vk_.CmdPushConstants(cmd, fsr_pl_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
    VkViewport vpt{0.0f, 0.0f, static_cast<float>(pw), static_cast<float>(ph), 0.0f, 1.0f};
    vk_.CmdSetViewport(cmd, 0, 1, &vpt);
    vk_.CmdSetScissor(cmd, 0, 1, &rb.renderArea);
    vk_.CmdDraw(cmd, 3, 1, 0, 0);
    vk_.CmdEndRenderPass(cmd);

    // The frame back to the layout the renderer and read_snapshot expect; the target to COLOR_ATTACHMENT for RCAS (the
    // pillarbox clear before it is a transfer write).
    VkImageMemoryBarrier b2[2];
    b2[0] = sb;
    b2[0].srcAccessMask = 0;   // a read: nothing to flush
    b2[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b2[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b2[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b2[1] = sb;
    b2[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b2[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b2[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b2[1].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b2[1].image = dst;
    vk_.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0,
                           nullptr, 2, b2);

    Target* tg = target_for(t);   // made by fsr_prepare
    rb.renderPass = rp_;
    rb.framebuffer = tg->fb;
    rb.renderArea = {{0, 0}, {static_cast<std::uint32_t>(t.extent.w), static_cast<std::uint32_t>(t.extent.h)}};
    vk_.CmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
    vk_.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, rcas_pipe_);
    vk_.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, fsr_pl_, 0, 1, &rcas_set_, 0, nullptr);
    pc.origin[0] = px0;
    pc.origin[1] = py0;
    vk_.CmdPushConstants(cmd, fsr_pl_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
    vpt = VkViewport{static_cast<float>(px0), static_cast<float>(py0), static_cast<float>(pw), static_cast<float>(ph), 0.0f, 1.0f};
    vk_.CmdSetViewport(cmd, 0, 1, &vpt);
    const VkRect2D sc{{px0, py0}, {static_cast<std::uint32_t>(pw), static_cast<std::uint32_t>(ph)}};
    vk_.CmdSetScissor(cmd, 0, 1, &sc);
    vk_.CmdDraw(cmd, 3, 1, 0, 0);
    vk_.CmdEndRenderPass(cmd);

    VkImageMemoryBarrier tb = b2[1];
    tb.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    tb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    tb.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    tb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    vk_.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &tb);
    ++fsr_frames_;
}

}  // namespace ngb::pgraph
