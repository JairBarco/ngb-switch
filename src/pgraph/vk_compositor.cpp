// SPDX-License-Identifier: GPL-3.0-or-later
#include "vk_compositor.hpp"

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
        if (rp_) vk_.DestroyRenderPass(dev_, rp_, nullptr);
        pipe_ = VK_NULL_HANDLE;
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
        VkImageBlit bl{};
        bl.srcSubresource = bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bl.srcOffsets[1] = {src->w, src->h, 1};
        bl.dstOffsets[0] = {px0, py0, 0};
        bl.dstOffsets[1] = {px1, py1, 1};
        const bool same = src->w == px1 - px0 && src->h == py1 - py0;
        vk_.CmdBlitImage(cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                         &bl, same || filter == Filter::Nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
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

}  // namespace ngb::pgraph
