// SPDX-License-Identifier: GPL-3.0-or-later
#include "vk_offscreen.hpp"

#include <cstring>
#include "fence_wait.hpp"
#include <mutex>
#include <type_traits>

namespace ngb::pgraph {

namespace {
const VkImageSubresourceRange kColor = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

template <class T>
std::uint64_t to_u64(T h) {
    if constexpr (std::is_pointer<T>::value) return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(h));
    else return static_cast<std::uint64_t>(h);
}
bool is_bgra(VkFormat f) { return f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_B8G8R8A8_SRGB; }
}  // namespace

bool VkOffscreenBackend::fail(const char* step, VkResult r) {
    err_ = std::string(step) + " failed (VkResult " + std::to_string(static_cast<int>(r)) + ")";
    return false;
}

VkResult VkOffscreenBackend::submit_locked(VkCommandBuffer cmd, VkFence f) {
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    if (d_.queue_lock) {
        std::lock_guard<std::mutex> g(*d_.queue_lock);
        return vk_.QueueSubmit(d_.queue, 1, &si, f);
    }
    return vk_.QueueSubmit(d_.queue, 1, &si, f);
}

bool VkOffscreenBackend::host_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer* b, VkDeviceMemory* m,
                                     void** map) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    VkResult r = vk_.CreateBuffer(d_.device, &bi, nullptr, b);
    if (r != VK_SUCCESS) return fail("vkCreateBuffer", r);
    VkMemoryRequirements mr;
    vk_.GetBufferMemoryRequirements(d_.device, *b, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = UINT32_MAX;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (std::uint32_t i = 0; i < memp_.memoryTypeCount && ai.memoryTypeIndex == UINT32_MAX; ++i)
        if ((mr.memoryTypeBits & (1u << i)) && (memp_.memoryTypes[i].propertyFlags & want) == want) ai.memoryTypeIndex = i;
    if (ai.memoryTypeIndex == UINT32_MAX) return fail("no host-coherent memory", VK_ERROR_FEATURE_NOT_PRESENT);
    if ((r = vk_.AllocateMemory(d_.device, &ai, nullptr, m)) != VK_SUCCESS) return fail("vkAllocateMemory", r);
    vk_.BindBufferMemory(d_.device, *b, *m, 0);
    if ((r = vk_.MapMemory(d_.device, *m, 0, VK_WHOLE_SIZE, 0, map)) != VK_SUCCESS) return fail("vkMapMemory", r);
    return true;
}

bool VkOffscreenBackend::create_images(present::Extent e) {
    for (Slot& s : slots_) {
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ii.imageType = VK_IMAGE_TYPE_2D;
        ii.format = format_;
        ii.extent = {static_cast<std::uint32_t>(e.w), static_cast<std::uint32_t>(e.h), 1};
        ii.mipLevels = ii.arrayLayers = 1;
        ii.samples = VK_SAMPLE_COUNT_1_BIT;
        ii.tiling = VK_IMAGE_TILING_OPTIMAL;
        // What a swapchain image offers (VkBackend asks TRANSFER_DST | COLOR_ATTACHMENT), plus TRANSFER_SRC to read back.
        ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VkResult r = vk_.CreateImage(d_.device, &ii, nullptr, &s.img);
        if (r != VK_SUCCESS) return fail("vkCreateImage", r);
        VkMemoryRequirements mr;
        vk_.GetImageMemoryRequirements(d_.device, s.img, &mr);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = UINT32_MAX;
        for (std::uint32_t i = 0; i < memp_.memoryTypeCount && ai.memoryTypeIndex == UINT32_MAX; ++i)
            if ((mr.memoryTypeBits & (1u << i)) &&
                (memp_.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                ai.memoryTypeIndex = i;
        if ((r = vk_.AllocateMemory(d_.device, &ai, nullptr, &s.mem)) != VK_SUCCESS) return fail("vkAllocateMemory", r);
        vk_.BindImageMemory(d_.device, s.img, s.mem, 0);
    }
    ext_ = e;
    ++generation_;
    last_ = -1;
    return true;
}

void VkOffscreenBackend::destroy_images() {
    for (Slot& s : slots_) {
        if (s.img) vk_.DestroyImage(d_.device, s.img, nullptr);
        if (s.mem) vk_.FreeMemory(d_.device, s.mem, nullptr);
        s.img = VK_NULL_HANDLE;
        s.mem = VK_NULL_HANDLE;
    }
}

bool VkOffscreenBackend::open(present::Extent e) {
    close();
    if (!d_.gipa || !d_.device || !d_.queue) return fail("shared device", VK_ERROR_INITIALIZATION_FAILED);
    vk_.GetDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(d_.gipa(d_.instance, "vkGetDeviceProcAddr"));
    vk_.GetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        d_.gipa(d_.instance, "vkGetPhysicalDeviceMemoryProperties"));
    if (!vk_.GetDeviceProcAddr || !vk_.GetPhysicalDeviceMemoryProperties)
        return fail("instance entry points", VK_ERROR_INITIALIZATION_FAILED);
#define NGB_OS_LOAD(fn)                                                                              \
    vk_.fn = reinterpret_cast<PFN_vk##fn>(vk_.GetDeviceProcAddr(d_.device, "vk" #fn));               \
    if (!vk_.fn) return fail("missing-vk" #fn, VK_ERROR_INITIALIZATION_FAILED);
    NGB_OS_FNS(NGB_OS_LOAD)
#undef NGB_OS_LOAD
    vk_.GetPhysicalDeviceMemoryProperties(d_.phys, &memp_);
    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = d_.queue_family;
    VkResult r = vk_.CreateCommandPool(d_.device, &cpi, nullptr, &pool_);
    if (r != VK_SUCCESS) return fail("vkCreateCommandPool", r);
    open_ = true;   // close() releases what exists from here on
    for (Slot& s : slots_) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = pool_;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if ((r = vk_.AllocateCommandBuffers(d_.device, &ai, &s.cmd)) != VK_SUCCESS) return fail("vkAllocateCommandBuffers", r);
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if ((r = vk_.CreateFence(d_.device, &fi, nullptr, &s.fence)) != VK_SUCCESS) return fail("vkCreateFence", r);
    }
    if (!create_images(e)) {
        close();
        return false;
    }
    return true;
}

bool VkOffscreenBackend::wait(Slot& s) {
    if (!s.pending) return true;
    const auto t0 = std::chrono::steady_clock::now();
    const VkResult r = vk_.WaitForFences(d_.device, 1, &s.fence, VK_TRUE, fence_wait_ns());
    if (r == VK_TIMEOUT) report_fence_timeout("offscreen", t0);
    if (r != VK_SUCCESS) return fail("vkWaitForFences", r);
    s.pending = false;
    return true;
}

bool VkOffscreenBackend::resize(present::Extent e) {
    if (!open_) return fail("resize-not-open", VK_ERROR_INITIALIZATION_FAILED);
    for (Slot& s : slots_)
        if (!wait(s)) return false;
    destroy_images();
    return create_images(e);
}

// One frame on the next slot, with VkBackend's transitions (acquire -> TRANSFER_DST, recorder, -> "present").
bool VkOffscreenBackend::frame(const present::GpuRecorder& rec) {
    if (!open_) return fail("not-open", VK_ERROR_INITIALIZATION_FAILED);
    const std::uint32_t idx = static_cast<std::uint32_t>(frame_no_ % kImages);
    Slot& s = slots_[idx];
    if (!wait(s)) return false;
    vk_.ResetCommandBuffer(s.cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk_.BeginCommandBuffer(s.cmd, &bi);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = 0;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = s.img;
    b.subresourceRange = kColor;
    vk_.CmdPipelineBarrier(s.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &b);
    present::GpuTarget t;
    t.cmd = to_u64(s.cmd);
    t.image = to_u64(s.img);
    t.format = static_cast<std::uint32_t>(format_);
    t.extent = ext_;
    t.slot = idx;
    t.generation = generation_;
    present::GpuTargetState st;
    if (!rec(t, &st)) {
        vk_.EndCommandBuffer(s.cmd);
        return fail("recorder", VK_ERROR_UNKNOWN);
    }
    b.srcAccessMask = st.access;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.oldLayout = static_cast<VkImageLayout>(st.layout);
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;   // the host's "PRESENT_SRC": read_last copies from it
    const VkPipelineStageFlags src_stage =
        st.stage ? static_cast<VkPipelineStageFlags>(st.stage) : static_cast<VkPipelineStageFlags>(VK_PIPELINE_STAGE_TRANSFER_BIT);
    vk_.CmdPipelineBarrier(s.cmd, src_stage, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkResult r = vk_.EndCommandBuffer(s.cmd);
    if (r != VK_SUCCESS) return fail("vkEndCommandBuffer", r);
    vk_.ResetFences(d_.device, 1, &s.fence);
    if ((r = submit_locked(s.cmd, s.fence)) != VK_SUCCESS) return fail("vkQueueSubmit", r);
    s.pending = true;
    last_ = static_cast<int>(idx);
    ++frame_no_;
    return true;
}

bool VkOffscreenBackend::submit_gpu(const present::GpuRecorder& rec) { return frame(rec); }

bool VkOffscreenBackend::submit(const present::Image& img) {
    if (!open_ || img.w != ext_.w || img.h != ext_.h) return fail("frame-size-mismatch", VK_ERROR_INITIALIZATION_FAILED);
    for (Slot& s : slots_)   // one staging buffer: wait until no frame reads it
        if (!wait(s)) return false;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(img.w) * img.h * 4;
    if (staging_size_ < bytes) {
        if (staging_map_) vk_.UnmapMemory(d_.device, staging_mem_);
        if (staging_) vk_.DestroyBuffer(d_.device, staging_, nullptr);
        if (staging_mem_) vk_.FreeMemory(d_.device, staging_mem_, nullptr);
        staging_ = VK_NULL_HANDLE;
        staging_mem_ = VK_NULL_HANDLE;
        staging_map_ = nullptr;
        staging_size_ = 0;
        if (!host_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, &staging_,
                         &staging_mem_, &staging_map_))
            return false;
        staging_size_ = bytes;
    }
    std::uint8_t* p = static_cast<std::uint8_t*>(staging_map_);
    std::memcpy(p, img.rgba.data(), static_cast<std::size_t>(bytes));
    if (is_bgra(format_))
        for (VkDeviceSize i = 0; i < bytes; i += 4) std::swap(p[i], p[i + 2]);
    return frame([&](const present::GpuTarget& t, present::GpuTargetState* st) {
        VkBufferImageCopy cp{};
        cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        cp.imageExtent = {static_cast<std::uint32_t>(t.extent.w), static_cast<std::uint32_t>(t.extent.h), 1};
        vk_.CmdCopyBufferToImage(reinterpret_cast<VkCommandBuffer>(static_cast<std::uintptr_t>(t.cmd)), staging_,
                                 slots_[t.slot].img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        st->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        st->stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        st->access = VK_ACCESS_TRANSFER_WRITE_BIT;
        return true;
    });
}

bool VkOffscreenBackend::read_last(present::Image* out) {
    if (!open_ || last_ < 0) return false;
    for (Slot& s : slots_)
        if (!wait(s)) return false;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(ext_.w) * ext_.h * 4;
    if (staging_size_ < bytes) {
        if (staging_map_) vk_.UnmapMemory(d_.device, staging_mem_);
        if (staging_) vk_.DestroyBuffer(d_.device, staging_, nullptr);
        if (staging_mem_) vk_.FreeMemory(d_.device, staging_mem_, nullptr);
        staging_ = VK_NULL_HANDLE;
        staging_mem_ = VK_NULL_HANDLE;
        staging_map_ = nullptr;
        staging_size_ = 0;
        if (!host_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, &staging_,
                         &staging_mem_, &staging_map_))
            return false;
        staging_size_ = bytes;
    }
    Slot& s = slots_[last_];
    vk_.ResetCommandBuffer(s.cmd, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk_.BeginCommandBuffer(s.cmd, &bi);
    VkBufferImageCopy cp{};
    cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.imageExtent = {static_cast<std::uint32_t>(ext_.w), static_cast<std::uint32_t>(ext_.h), 1};
    vk_.CmdCopyImageToBuffer(s.cmd, s.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging_, 1, &cp);
    vk_.EndCommandBuffer(s.cmd);
    vk_.ResetFences(d_.device, 1, &s.fence);
    VkResult r = submit_locked(s.cmd, s.fence);
    if (r != VK_SUCCESS) return fail("vkQueueSubmit", r);
    s.pending = true;
    if (!wait(s)) return false;
    *out = present::Image(ext_.w, ext_.h);
    const std::uint8_t* p = static_cast<const std::uint8_t*>(staging_map_);
    const bool bgra = is_bgra(format_);
    for (VkDeviceSize i = 0; i < bytes; i += 4) {
        out->rgba[i] = p[i + (bgra ? 2 : 0)];
        out->rgba[i + 1] = p[i + 1];
        out->rgba[i + 2] = p[i + (bgra ? 0 : 2)];
        out->rgba[i + 3] = 255;
    }
    return true;
}

void VkOffscreenBackend::close() {
    if (!open_) return;
    for (Slot& s : slots_) wait(s);
    destroy_images();
    for (Slot& s : slots_) {
        if (s.fence) vk_.DestroyFence(d_.device, s.fence, nullptr);
        s = Slot{};
    }
    if (staging_map_) vk_.UnmapMemory(d_.device, staging_mem_);
    if (staging_) vk_.DestroyBuffer(d_.device, staging_, nullptr);
    if (staging_mem_) vk_.FreeMemory(d_.device, staging_mem_, nullptr);
    staging_ = VK_NULL_HANDLE;
    staging_mem_ = VK_NULL_HANDLE;
    staging_map_ = nullptr;
    staging_size_ = 0;
    if (pool_) vk_.DestroyCommandPool(d_.device, pool_, nullptr);
    pool_ = VK_NULL_HANDLE;
    open_ = false;
    last_ = -1;
}

}  // namespace ngb::pgraph
