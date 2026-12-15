// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-vk-scene-runner: renders the synthetic scenes headless with Vulkan (CI: Mesa lavapipe) and compares each
// image with the CPU reference renderer (src/gfx/scene.cpp), masking triangle edges (RENDERER.md §16.1).
// Every scene runs with the specialized generated shader and with the uber fallback shader, at scale 1 and 2.
//
// usage: ngb-vk-scene-runner --scenes DIR --shaders DIR --out DIR [--glslang PATH] [--work DIR]
// Exit codes: 0 all passed, 1 failures, 77 no Vulkan device (the CI job reports "skipped").
// Plain Vulkan 1.0 core API (render pass + framebuffer, no extensions), so lavapipe and NVK both qualify.
#include "../../../src/gfx/combiner_glsl.hpp"
#include "../../../src/gfx/image.hpp"
#include "../../../src/gfx/scene.hpp"

#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <vector>

using namespace ngb::gfx;

#define VK_CHECK(x)                                                                     \
    do {                                                                                \
        VkResult r_ = (x);                                                              \
        if (r_ != VK_SUCCESS) {                                                         \
            std::fprintf(stderr, "%s:%d: %s failed: %d\n", __FILE__, __LINE__, #x, r_); \
            std::exit(1);                                                               \
        }                                                                               \
    } while (0)

namespace {

struct Ctx {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mem{};
};

uint32_t find_memory(const Ctx& c, uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < c.mem.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (c.mem.memoryTypes[i].propertyFlags & want) == want) return i;
    std::fprintf(stderr, "no suitable memory type\n");
    std::exit(1);
}

bool init(Ctx& c) {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "ngb-vk-scene-runner";
    app.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    if (vkCreateInstance(&ici, nullptr, &c.instance) != VK_SUCCESS) return false;
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(c.instance, &n, nullptr);
    if (n == 0) return false;
    std::vector<VkPhysicalDevice> devs(n);
    vkEnumeratePhysicalDevices(c.instance, &n, devs.data());
    // Prefer a CPU device (lavapipe) for reproducible CI results; otherwise the first one.
    c.phys = devs[0];
    for (VkPhysicalDevice d : devs) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(d, &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) c.phys = d;
    }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(c.phys, &props);
    std::printf("vulkan device: %s (api %u.%u.%u, driver 0x%x)\n", props.deviceName, VK_VERSION_MAJOR(props.apiVersion),
                VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion), props.driverVersion);
    vkGetPhysicalDeviceMemoryProperties(c.phys, &c.mem);
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(c.phys, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(c.phys, &qn, qf.data());
    bool found = false;
    for (uint32_t i = 0; i < qn; ++i)
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            c.family = i;
            found = true;
            break;
        }
    if (!found) return false;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = c.family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    VK_CHECK(vkCreateDevice(c.phys, &dci, nullptr, &c.dev));
    vkGetDeviceQueue(c.dev, c.family, 0, &c.queue);
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = c.family;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VK_CHECK(vkCreateCommandPool(c.dev, &pci, nullptr, &c.pool));
    return true;
}

struct Buffer {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void* map = nullptr;
};

Buffer make_buffer(const Ctx& c, VkDeviceSize size, VkBufferUsageFlags usage) {
    Buffer b;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_CHECK(vkCreateBuffer(c.dev, &bi, nullptr, &b.buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(c.dev, b.buf, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = find_memory(c, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK_CHECK(vkAllocateMemory(c.dev, &ai, nullptr, &b.mem));
    VK_CHECK(vkBindBufferMemory(c.dev, b.buf, b.mem, 0));
    VK_CHECK(vkMapMemory(c.dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map));
    return b;
}

void free_buffer(const Ctx& c, Buffer& b) {
    if (b.map) vkUnmapMemory(c.dev, b.mem);
    vkDestroyBuffer(c.dev, b.buf, nullptr);
    vkFreeMemory(c.dev, b.mem, nullptr);
    b = Buffer{};
}

bool read_spv(const std::string& path, std::vector<uint32_t>* out) {
    std::vector<uint8_t> bytes;
    if (!read_file_bytes(path, &bytes) || bytes.size() % 4 != 0 || bytes.empty()) return false;
    out->resize(bytes.size() / 4);
    std::memcpy(out->data(), bytes.data(), bytes.size());
    return true;
}

bool compile_glsl(const std::string& glslang, const std::string& src_path, const std::string& spv_path) {
    std::string cmd = "\"" + glslang + "\" -V --quiet -o \"" + spv_path + "\" \"" + src_path + "\"";
    if (std::system(cmd.c_str()) != 0) {
        std::fprintf(stderr, "glslang failed: %s\n", src_path.c_str());
        return false;
    }
    return true;
}

VkShaderModule make_module(const Ctx& c, const std::vector<uint32_t>& code) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = code.size() * 4;
    ci.pCode = code.data();
    VkShaderModule m;
    VK_CHECK(vkCreateShaderModule(c.dev, &ci, nullptr, &m));
    return m;
}

// Renders one scene at `scale` with the given fragment shader and UBO contents.
Image render(const Ctx& c, const Scene& s, int scale, const std::vector<uint32_t>& vert_spv,
             const std::vector<uint32_t>& frag_spv, const void* ubo_data, size_t ubo_size) {
    const uint32_t W = static_cast<uint32_t>(s.w * scale), H = static_cast<uint32_t>(s.h * scale);
    const VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;

    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent = {W, H, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImage image;
    VK_CHECK(vkCreateImage(c.dev, &ii, nullptr, &image));
    VkMemoryRequirements ireq;
    vkGetImageMemoryRequirements(c.dev, image, &ireq);
    VkMemoryAllocateInfo iai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    iai.allocationSize = ireq.size;
    iai.memoryTypeIndex = find_memory(c, ireq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkDeviceMemory imem;
    VK_CHECK(vkAllocateMemory(c.dev, &iai, nullptr, &imem));
    VK_CHECK(vkBindImageMemory(c.dev, image, imem, 0));
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageView view;
    VK_CHECK(vkCreateImageView(c.dev, &vi, nullptr, &view));

    VkAttachmentDescription att{};
    att.format = fmt;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency dep{};
    dep.srcSubpass = 0;
    dep.dstSubpass = VK_SUBPASS_EXTERNAL;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    dep.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    rpi.dependencyCount = 1;
    rpi.pDependencies = &dep;
    VkRenderPass rp;
    VK_CHECK(vkCreateRenderPass(c.dev, &rpi, nullptr, &rp));
    VkFramebufferCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fbi.renderPass = rp;
    fbi.attachmentCount = 1;
    fbi.pAttachments = &view;
    fbi.width = W;
    fbi.height = H;
    fbi.layers = 1;
    VkFramebuffer fb;
    VK_CHECK(vkCreateFramebuffer(c.dev, &fbi, nullptr, &fb));

    VkDescriptorSetLayoutBinding b0{};
    b0.binding = 0;
    b0.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    b0.descriptorCount = 1;
    b0.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 1;
    dli.pBindings = &b0;
    VkDescriptorSetLayout dsl;
    VK_CHECK(vkCreateDescriptorSetLayout(c.dev, &dli, nullptr, &dsl));
    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT, 0, 8};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &dsl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    VkPipelineLayout pl;
    VK_CHECK(vkCreatePipelineLayout(c.dev, &pli, nullptr, &pl));

    VkShaderModule vs = make_module(c, vert_spv), fs = make_module(c, frag_spv);
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs;
    stages[1].pName = "main";
    VkVertexInputBindingDescription vb{0, kSceneVertexFloats * 4, VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[8];
    va[0] = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
    for (uint32_t i = 0; i < 6; ++i) va[1 + i] = {1 + i, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 8 + 16 * i};
    va[7] = {7, 0, VK_FORMAT_R32_SFLOAT, 8 + 16 * 6};
    VkPipelineVertexInputStateCreateInfo vis{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vis.vertexBindingDescriptionCount = 1;
    vis.pVertexBindingDescriptions = &vb;
    vis.vertexAttributeDescriptionCount = 8;
    vis.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ias{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ias.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1;
    vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cbs.attachmentCount = 1;
    cbs.pAttachments = &cba;
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gpi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpi.stageCount = 2;
    gpi.pStages = stages;
    gpi.pVertexInputState = &vis;
    gpi.pInputAssemblyState = &ias;
    gpi.pViewportState = &vps;
    gpi.pRasterizationState = &rs;
    gpi.pMultisampleState = &ms;
    gpi.pColorBlendState = &cbs;
    gpi.pDynamicState = &ds;
    gpi.layout = pl;
    gpi.renderPass = rp;
    VkPipeline pipe;
    VK_CHECK(vkCreateGraphicsPipelines(c.dev, VK_NULL_HANDLE, 1, &gpi, nullptr, &pipe));

    std::vector<float> verts = scene_vertex_buffer(s, scale);
    Buffer vbuf = make_buffer(c, std::max<size_t>(verts.size() * 4, 16), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    if (!verts.empty()) std::memcpy(vbuf.map, verts.data(), verts.size() * 4);
    Buffer ubuf = make_buffer(c, ubo_size, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    std::memcpy(ubuf.map, ubo_data, ubo_size);
    Buffer rbuf = make_buffer(c, static_cast<VkDeviceSize>(W) * H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);

    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &ps;
    VkDescriptorPool dp;
    VK_CHECK(vkCreateDescriptorPool(c.dev, &dpi, nullptr, &dp));
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = dp;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &dsl;
    VkDescriptorSet set;
    VK_CHECK(vkAllocateDescriptorSets(c.dev, &dai, &set));
    VkDescriptorBufferInfo dbi{ubuf.buf, 0, ubo_size};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    w.pBufferInfo = &dbi;
    vkUpdateDescriptorSets(c.dev, 1, &w, 0, nullptr);

    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = c.pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cb;
    VK_CHECK(vkAllocateCommandBuffers(c.dev, &cai, &cb));
    VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VK_CHECK(vkBeginCommandBuffer(cb, &cbi));
    VkClearValue clear{};
    clear.color.float32[0] = static_cast<float>(s.clear.r);
    clear.color.float32[1] = static_cast<float>(s.clear.g);
    clear.color.float32[2] = static_cast<float>(s.clear.b);
    clear.color.float32[3] = static_cast<float>(s.clear.a);
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = rp;
    rbi.framebuffer = fb;
    rbi.renderArea = {{0, 0}, {W, H}};
    rbi.clearValueCount = 1;
    rbi.pClearValues = &clear;
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vp{0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    IRect sc = scene_scissor(s, scale);
    VkRect2D scissor{{sc.x0, sc.y0}, {static_cast<uint32_t>(sc.w()), static_cast<uint32_t>(sc.h())}};
    vkCmdSetScissor(cb, 0, 1, &scissor);
    float target[2] = {static_cast<float>(W), static_cast<float>(H)};
    vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_VERTEX_BIT, 0, 8, target);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set, 0, nullptr);
    VkDeviceSize off = 0;
    vkCmdBindVertexBuffers(cb, 0, 1, &vbuf.buf, &off);
    vkCmdDraw(cb, static_cast<uint32_t>(verts.size() / kSceneVertexFloats), 1, 0, 0);
    vkCmdEndRenderPass(cb);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {W, H, 1};
    vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf.buf, 1, &copy);
    VkBufferMemoryBarrier bmb{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    bmb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bmb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    bmb.srcQueueFamilyIndex = bmb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bmb.buffer = rbuf.buf;
    bmb.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &bmb, 0, nullptr);
    VK_CHECK(vkEndCommandBuffer(cb));
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    VK_CHECK(vkCreateFence(c.dev, &fci, nullptr, &fence));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    VK_CHECK(vkQueueSubmit(c.queue, 1, &si, fence));
    VK_CHECK(vkWaitForFences(c.dev, 1, &fence, VK_TRUE, UINT64_MAX));

    Image out(static_cast<int>(W), static_cast<int>(H));
    std::memcpy(out.rgba.data(), rbuf.map, out.rgba.size());

    vkDestroyFence(c.dev, fence, nullptr);
    vkFreeCommandBuffers(c.dev, c.pool, 1, &cb);
    vkDestroyDescriptorPool(c.dev, dp, nullptr);
    free_buffer(c, rbuf);
    free_buffer(c, ubuf);
    free_buffer(c, vbuf);
    vkDestroyPipeline(c.dev, pipe, nullptr);
    vkDestroyShaderModule(c.dev, vs, nullptr);
    vkDestroyShaderModule(c.dev, fs, nullptr);
    vkDestroyPipelineLayout(c.dev, pl, nullptr);
    vkDestroyDescriptorSetLayout(c.dev, dsl, nullptr);
    vkDestroyFramebuffer(c.dev, fb, nullptr);
    vkDestroyRenderPass(c.dev, rp, nullptr);
    vkDestroyImageView(c.dev, view, nullptr);
    vkDestroyImage(c.dev, image, nullptr);
    vkFreeMemory(c.dev, imem, nullptr);
    return out;
}

const char* arg(int argc, char** argv, const char* name, const char* def = nullptr) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return argv[i + 1];
    return def;
}

std::vector<std::string> list_scenes(const std::string& dir) {
    std::vector<std::string> out;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n.size() > 6 && n.compare(n.size() - 6, 6, ".scene") == 0) out.push_back(dir + "/" + n);
        }
        closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    const char* scenes = arg(argc, argv, "--scenes");
    const char* shaders = arg(argc, argv, "--shaders");
    const char* out = arg(argc, argv, "--out", "vk-out");
    const std::string glslang = arg(argc, argv, "--glslang", "glslangValidator");
    const std::string work = arg(argc, argv, "--work", out);
    if (!scenes || !shaders) {
        std::fprintf(stderr, "usage: ngb-vk-scene-runner --scenes DIR --shaders DIR --out DIR [--glslang PATH] [--work DIR]\n");
        return 2;
    }
    mkdir(out, 0755);
    mkdir(work.c_str(), 0755);
    Ctx c;
    if (!init(c)) {
        std::printf("no Vulkan device available: skipping\n");
        return 77;
    }
    std::vector<uint32_t> vert, uber;
    const std::string vspv = work + "/harness.vert.spv", uspv = work + "/uber_combiner.frag.spv";
    if (!compile_glsl(glslang, std::string(shaders) + "/harness.vert", vspv) || !read_spv(vspv, &vert)) return 1;
    if (!compile_glsl(glslang, std::string(shaders) + "/uber_combiner.frag", uspv) || !read_spv(uspv, &uber)) return 1;
    // The library shaders that the harness does not draw with still have to compile.
    for (const char* lib : {"fallback_error.frag", "fullscreen.vert", "blit_sharp_bilinear.frag"})
        if (!compile_glsl(glslang, std::string(shaders) + "/" + lib, work + "/" + lib + ".spv")) return 1;

    int failures = 0, runs = 0;
    for (const std::string& path : list_scenes(scenes)) {
        Scene s;
        std::string err;
        if (!load_scene_file(path, &s, &err)) {
            std::printf("FAIL %s: %s\n", path.c_str(), err.c_str());
            ++failures;
            continue;
        }
        const std::string fsrc = work + "/" + s.name + ".frag";
        std::ofstream(fsrc) << generate_combiner_glsl(s.combiner);
        std::vector<uint32_t> spec;
        if (!compile_glsl(glslang, fsrc, fsrc + ".spv") || !read_spv(fsrc + ".spv", &spec)) {
            ++failures;
            continue;
        }
        std::vector<float> consts = pack_constants(s.combiner, s.fog_color);
        std::vector<uint32_t> ustate = pack_uber_state(s.combiner, s.fog_color);
        for (int scale : {1, 2}) {
            RenderOutput ref = render_reference(s, scale);
            for (int mode = 0; mode < 2; ++mode) {
                ++runs;
                const char* mname = mode == 0 ? "specialized" : "uber";
                Image img = mode == 0 ? render(c, s, scale, vert, spec, consts.data(), consts.size() * 4)
                                      : render(c, s, scale, vert, uber, ustate.data(), ustate.size() * 4);
                CompareResult r = compare_images(img, ref.image, &ref.edge_mask, s.tolerance);
                const std::size_t allowed = s.max_outliers * static_cast<std::size_t>(scale * scale);
                const bool ok = !r.size_mismatch && r.over_tolerance <= allowed;
                std::printf("%s %-22s x%d %-11s max %3d mean %.3f outliers %zu/%zu masked %zu\n", ok ? "ok  " : "FAIL",
                            s.name.c_str(), scale, mname, r.max_delta, r.mean_delta, r.over_tolerance, allowed, r.masked);
                const std::string base = std::string(out) + "/" + s.name + ".x" + std::to_string(scale) + "." + mname;
                write_file_bytes(base + ".vk.png", encode_png(img));
                if (!ok) {
                    ++failures;
                    write_file_bytes(base + ".ref.png", encode_png(ref.image));
                    write_file_bytes(base + ".diff.png", encode_png(diff_image(img, ref.image, &ref.edge_mask, s.tolerance)));
                }
            }
        }
    }
    vkDestroyCommandPool(c.dev, c.pool, nullptr);
    vkDestroyDevice(c.dev, nullptr);
    vkDestroyInstance(c.instance, nullptr);
    std::printf("vulkan scenes: %d runs, %d failed\n", runs, failures);
    return failures ? 1 : 0;
}
