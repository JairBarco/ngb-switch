// SPDX-License-Identifier: GPL-3.0-or-later
#include "../platform/prof_hooks.hpp"
#include "vk_renderer.hpp"
#include <cstdio>

#include "../gfx/combiner_glsl.hpp"
#include "../gfx/pipeline_cache.hpp"
#include "../gfx/vtx_index.hpp"

#include "pgraph_frag_spv.h"  // generated at build time from our shaders (src/pgraph/Makefile); never committed
#include "pgraph_vert_spv.h"
#include "pgraph_ff_vert_spv.h"
#include "pgraph_vp_vert_spv.h"
#include "pgraph_spec_frag_spv.h"
#include "pgraph_bump_frag_spv.h"
#include "fsr_easu_frag_spv.h"  // FSR1 passes, shared with the compositor (movie upscaling, settings v14)
#include "fsr_rcas_frag_spv.h"
#include "fsr_vert_spv.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace ngb::pgraph {

namespace {
// ADR 0041 phase clock: accumulates the steady-clock time of a scope into a counter; stop() ends it early.
bool env_off(const char* name) {   // NGB_...=0 turns an rc6 draw-path saving off (A/B)
    const char* e = std::getenv(name);
    return e && e[0] == '0';
}
bool desc_persist() {
    static const bool on = !env_off("NGB_PGRAPH_DESC_PERSIST");
    return on;
}
bool draw_cache() {
    static const bool on = !env_off("NGB_PGRAPH_DRAW_CACHE");
    return on;
}
bool phases_on() {
    static const bool on = [] { const char* e = std::getenv("NGB_PGRAPH_PHASES"); return !(e && e[0] == '0'); }();
    return on;
}
class PhaseTimer {
public:
    explicit PhaseTimer(std::uint64_t& acc) : acc_(phases_on() ? &acc : nullptr) {
        if (acc_) t0_ = std::chrono::steady_clock::now();
    }
    ~PhaseTimer() { stop(); }
    void stop() {
        if (!acc_) return;
        *acc_ += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0_).count());
        acc_ = nullptr;
    }
    PhaseTimer(const PhaseTimer&) = delete;
    PhaseTimer& operator=(const PhaseTimer&) = delete;
private:
    std::uint64_t* acc_;
    std::chrono::steady_clock::time_point t0_{};
};
}  // namespace

using gfx::IRect;
using gfx::NvDrawState;
using gfx::NvSurface;
using gfx::NvVertex;

namespace {
constexpr std::size_t kMaxTextures = 4096;
constexpr VkFormat kFormat = VK_FORMAT_R8G8B8A8_UNORM;
// Vertex ring per submit context: a gameplay frame on the local harness uploads 10-20 MB of transformed vertices even
// indexed; a ring that fills forces a submit that waits for the other context (amendment 9).
// Rings start small and double (per context, after the submit that a full ring forces) up to their caps, so memory
// follows the measured per-frame peak instead of a fixed worst case (amendment 10: 152 MiB fixed before).
constexpr VkDeviceSize kVtxRing = 4u << 20, kIdxRing = 1u << 20, kUboRing = 1u << 20, kStaging = 4u << 20;
constexpr VkDeviceSize kVtxCap = 64u << 20, kIdxCap = 16u << 20, kUboCap = 8u << 20, kStagingCap = 64u << 20;
// rc11 P3 (NGB_PGRAPH_STAGING_KEEP=1): the most staging a context keeps for one frame's uploads (host-visible memory per
// context); a bigger burst still grows its ring for the moment and shrinks back as before (MEM-7).
constexpr VkDeviceSize kStagingKeep = 16u << 20;
constexpr std::size_t kMaxDeferredUploads = 512;   // prefetched textures waiting for budget (oldest dropped beyond)
constexpr unsigned kMaxUploadLines = 200;          // UPLOAD lines per run
// The vertex ring is also the FF vertex shader's attribute buffer (storage, ADR 0028).
constexpr VkBufferUsageFlags kVtxUsage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
constexpr std::uint32_t kMaxSets = 1024;
// The combiner words (pack_uber_state), then, for draws with a bump-env stage only, the bump-env block of
// pgraph_bump.glsl (ngb_bump: 6 vec4). Those draws use the bump twin of the uber fragment shader (kBumpKey in the
// pipeline key's depth/stencil/raster word) and never a specialised pipeline or a recipe, so every other pipeline is
// built from the same SPIR-V and key as before.
constexpr std::size_t kBumpWords = 24;
constexpr std::uint64_t kBumpKey = 1ull << 47;
constexpr std::size_t kUberBytes = (gfx::kUberWords + kBumpWords) * 4;
constexpr std::size_t kFfStateBytes = gfx::kNvFfStateWords * 4, kFfDrawBytes = gfx::kNvFfDrawWords * 4;
// VP blocks (ADR 0028 amendment 4): the program shares binding 7 with the FF state (its descriptor range is
// kFfStateBytes, so a program slice reserves that much); the VP state is binding 8.
constexpr std::size_t kVpProgBytes = gfx::kNvVpProgramWords * 4, kVpStateBytes = gfx::kNvVpStateWords * 4;
constexpr std::size_t kVpProgSlice = kVpProgBytes > kFfStateBytes ? kVpProgBytes : kFfStateBytes;
constexpr std::size_t kVpHeaderBytes = gfx::kNvVpHeaderWords * 4;
static_assert(kVpStateBytes <= 16384 && kFfStateBytes <= 16384, "UBO ranges within maxUniformBufferRange's minimum");
// Pipeline key, vertex stage: bit 31 FF variant (bit 30 the uber FF shader), bit 29 the VP shader, 0 pre-transformed.
constexpr std::uint32_t kVpVertexKey = 1u << 29;

std::uint32_t mask_from_channels(unsigned m) {
    return ((m & 1) ? 0x00010000u : 0) | ((m & 2) ? 0x00000100u : 0) | ((m & 4) ? 0x00000001u : 0) |
           ((m & 8) ? 0x01000000u : 0);
}

VkBlendFactor blend_factor(std::uint32_t f) {
    switch (f) {
    case 0x0000: return VK_BLEND_FACTOR_ZERO;
    case 0x0001: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}
VkBlendOp blend_op(std::uint32_t e) {
    switch (e) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}
}  // namespace

bool VkNvRenderer::fail(const char* step, VkResult r) {
    err_ = std::string(step) + " failed (VkResult " + std::to_string(static_cast<int>(r)) + ")";
    if (r == VK_ERROR_DEVICE_LOST || r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) {
        if (fatal_.load(std::memory_order_relaxed) == VK_SUCCESS) fatal_.store(r, std::memory_order_relaxed);
        ok_ = false;  // every later call is a no-op; the owner switches to the CPU renderer (R-06)
    }
    return false;
}

int VkNvRenderer::scaled(int guest) const {
    const long v = std::lround(guest * quality_.scale);
    return static_cast<int>(std::max(1L, std::min(4096L, v)));
}

void VkNvRenderer::set_quality(const gfx::NvQuality& q) {
    gfx::NvQuality n = q;
    n.scale = std::max(gfx::kMinCustomScale, std::min(gfx::kMaxCustomScale, q.scale));   // render_scale.hpp: the same clamp effective_state.hpp reports
    n.anisotropy = std::max(1, std::min(16, q.anisotropy));
    n.msaa = q.msaa >= 4 ? 4 : q.msaa >= 2 ? 2 : 1;
    // Texture detail (Q-05): positive bias only (a negative one shimmers), at most two levels. It is applied in the fragment
    // shader (texture(s, uv, bias)), not in the sampler: a sampler bias needs a feature that portability layers (MoltenVK)
    // do not offer, the shader bias works everywhere and costs one add.
    n.lod_bias = std::max(0.0f, std::min(q.lod_bias, 2.0f));
    quality_ = n;   // render targets follow at their next use (target()/zeta() compare sizes)
    // Shadows: zeta buffers become sampleable at their next use (zeta() recreates them), and Kelvin follows from its
    // next draw (shadow_maps()).
    shadow_maps_.store(shadow_env_ >= 0 ? shadow_env_ == 1 : n.shadow_maps, std::memory_order_relaxed);
    const VkSampleCountFlagBits before = samples_;
    samples_ = VK_SAMPLE_COUNT_1_BIT;
    for (VkSampleCountFlagBits c : {VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_2_BIT})
        if (static_cast<int>(c) <= n.msaa && (ms_supported_ & c)) {
            samples_ = c;
            break;
        }
    // MSAA off and on again at the same count would otherwise draw into multisampled targets that missed every frame
    // drawn at 1x in between: drop them, so draw_target() starts from a cleared image like any other new target.
    if (samples_ != before && !mstargets_.empty() && ok_) {
        wait_idle();
        for (auto& t : mstargets_) destroy_image(t.second);
        mstargets_.clear();
        for (auto& t : parked_) destroy_image(t.second);   // parked twins are at the old count
        parked_.clear();
    }
    // rc10.1: recipes name the sample count they were drawn with and are rebuilt at the count in force when released
    // (release_prewarm). A new count makes every pipeline built so far a miss for the next draws: queue every known recipe
    // again on the background schedule (bounded per frame; ones already built at this count are dropped by request()).
    if (samples_ != before && ok_ && spec_mode_ != SpecPipelines::Off && !recipes_.empty()) {
        std::vector<gfx::PrewarmItem> again;
        again.reserve(recipes_.size());
        for (const auto& r : recipes_) again.push_back(gfx::PrewarmItem{r.first, r.second.uses, r.second.order});
        prewarm_.add(std::move(again));
        ++pstats_.prewarm_requeues;
    }
}

// The bytes of a recipe as this renderer builds it: the sample count it was recorded with replaced by the one in force (the
// Mac harness records at 1x, the console draws at its preset's MSAA). Used for prewarmed.bin lookups.
std::vector<std::uint8_t> VkNvRenderer::at_current_samples(const std::vector<std::uint8_t>& req) const {
    std::vector<std::uint8_t> b = req;
    constexpr std::size_t kSamplesAt = 4 * 8 + 4;   // version, blend, sf, df, eq, mask (4 each), zk (8), zeta format (4)
    if (b.size() >= kSamplesAt + 4) {
        const auto s = static_cast<std::uint32_t>(samples_);
        for (int i = 0; i < 4; ++i) b[kSamplesAt + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(s >> (8 * i));
    }
    return b;
}

// MSAA (F2): draws go to a multisampled image of the target's size; the 1x target receives a resolve at a flip
// (snapshot/read), so presentation and readback are unchanged. Off: the 1x target itself.
VkNvRenderer::Img* VkNvRenderer::draw_target(const NvSurface& s) {
    Img* one = target(s);
    if (!one || samples_ == VK_SAMPLE_COUNT_1_BIT) return one;
    const std::uint64_t sk = skey(s.color_offset, s.w, s.h);
    auto it = mstargets_.find(sk);
    if (it != mstargets_.end() && (it->second.w != one->w || it->second.h != one->h || it->second.samples != samples_)) {
        if (park_targets_ && it->second.samples == samples_) {
            park(1, sk, it->second);   // rc11: a scale change parks instead of draining
        } else {
            wait_idle();
            destroy_image(it->second);
        }
        mstargets_.erase(it);
        it = mstargets_.end();
    }
    if (it == mstargets_.end()) {
        Img im;
        if (!(park_targets_ && unpark(1, sk, one->w, one->h, kFormat, samples_, false, &im)) &&
            !create_image(one->w, one->h, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                              VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                          &im, kFormat, 1, samples_))
            return nullptr;
        it = mstargets_.emplace(sk, im).first;
        if (!begin_cmd()) return nullptr;
        end_pass();
        gpu_mark(GpuSeg::ClearImage, &it->second);
        barrier(it->second, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
        const VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk_.CmdClearColorImage(cmd_, it->second.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
        barrier(it->second, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    it->second.last_use = flips_;
    return &it->second;
}

bool VkNvRenderer::resolve(const NvSurface& s) {
    auto ms = mstargets_.find(skey(s.color_offset, s.w, s.h));
    auto one = targets_.find(skey(s.color_offset, s.w, s.h));
    // Every reader of the 1x target (flip, readback, render target as texture) comes through here: owed ping-pong pixels
    // are copied in first, unless the resolve below overwrites the whole image.
    if (one != targets_.end()) {
        const bool whole = ms != mstargets_.end() && ms->second.ms_dirty && ms->second.w == one->second.w &&
                           ms->second.h == one->second.h;
        if (!settle_target(one->second, whole)) return false;
    }
    if (ms == mstargets_.end() || one == targets_.end() || !ms->second.ms_dirty) return true;
    if (ms->second.w != one->second.w || ms->second.h != one->second.h) return true;
    if (!begin_cmd()) return false;
    end_pass();
    gpu_mark(GpuSeg::Resolve, &one->second);
    barrier2(ms->second, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, one->second, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageResolve rs{};
    rs.srcSubresource = rs.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    rs.extent = {static_cast<std::uint32_t>(one->second.w), static_cast<std::uint32_t>(one->second.h), 1};
    vk_.CmdResolveImage(cmd_, ms->second.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, one->second.img,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rs);
    barrier2(ms->second, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, one->second, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    ms->second.ms_dirty = false;
    return true;
}

VkShared VkNvRenderer::shared() const {
    VkShared s;
    s.gipa = gipa_;
    s.instance = inst_;
    s.phys = phys_;
    s.device = dev_;
    s.queue_family = qfi_;
    s.queue = queue_;
    s.queue_lock = qlock_;
    s.anisotropy = aniso_;
    s.creation_feedback = feedback_;
    s.texture_bc = bc_feature_;
    s.eds1 = eds1_;
    return s;
}

VkResult VkNvRenderer::queue_submit(const VkSubmitInfo& si, VkFence f) {
    if (inject_ != VK_SUCCESS) {
        const VkResult r = inject_;
        inject_ = VK_SUCCESS;
        return r;
    }
    if (qlock_) {
        std::lock_guard<std::mutex> g(*qlock_);
        return vk_.QueueSubmit(queue_, 1, &si, f);
    }
    return vk_.QueueSubmit(queue_, 1, &si, f);
}

bool VkNvRenderer::open(PFN_vkGetInstanceProcAddr gipa) {
    close();
    gipa_ = gipa;
    if (!gipa_) return fail("vkGetInstanceProcAddr", VK_ERROR_INITIALIZATION_FAILED);
    auto create_instance = reinterpret_cast<PFN_vkCreateInstance>(gipa_(VK_NULL_HANDLE, "vkCreateInstance"));
    auto enum_iext = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        gipa_(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
    if (!create_instance || !enum_iext) return fail("loader entry points", VK_ERROR_INITIALIZATION_FAILED);
    std::uint32_t n = 0;
    enum_iext(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> ie(n);
    enum_iext(nullptr, &n, ie.data());
    std::vector<const char*> iexts;
    bool portability = false;
    for (const auto& e : ie)
        if (!std::strcmp(e.extensionName, "VK_KHR_portability_enumeration")) {
            iexts.push_back("VK_KHR_portability_enumeration");
            portability = true;
        }
    if (dynstate_requested())   // the feature query for VK_EXT_extended_dynamic_state (an API 1.0 instance needs the KHR alias)
        for (const auto& e : ie)
            if (!std::strcmp(e.extensionName, "VK_KHR_get_physical_device_properties2"))
                iexts.push_back("VK_KHR_get_physical_device_properties2");
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "ngb-pgraph";
    app.apiVersion = VK_API_VERSION_1_0;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &app;
    ci.enabledExtensionCount = static_cast<std::uint32_t>(iexts.size());
    ci.ppEnabledExtensionNames = iexts.data();
    if (portability) ci.flags |= 0x00000001;  // VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR
    VkResult r = create_instance(&ci, nullptr, &inst_);
    if (r != VK_SUCCESS) return fail("vkCreateInstance", r);
    own_ = true;
#define NGB_PG_LOAD_I(fn) vk_.fn = reinterpret_cast<PFN_vk##fn>(gipa_(inst_, "vk" #fn));
    NGB_PG_INSTANCE_FNS(NGB_PG_LOAD_I)
#undef NGB_PG_LOAD_I
    std::uint32_t pc = 0;
    vk_.EnumeratePhysicalDevices(inst_, &pc, nullptr);
    if (!pc) return fail("no Vulkan device", VK_ERROR_INITIALIZATION_FAILED);
    std::vector<VkPhysicalDevice> pds(pc);
    vk_.EnumeratePhysicalDevices(inst_, &pc, pds.data());
    phys_ = pds[0];
    std::uint32_t qc = 0;
    vk_.GetPhysicalDeviceQueueFamilyProperties(phys_, &qc, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qc);
    vk_.GetPhysicalDeviceQueueFamilyProperties(phys_, &qc, qf.data());
    qfi_ = UINT32_MAX;
    for (std::uint32_t i = 0; i < qc; ++i)
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qfi_ = i; break; }
    if (qfi_ == UINT32_MAX) return fail("no graphics queue", VK_ERROR_INITIALIZATION_FAILED);
    std::uint32_t dn = 0;
    vk_.EnumerateDeviceExtensionProperties(phys_, nullptr, &dn, nullptr);
    std::vector<VkExtensionProperties> de(dn);
    vk_.EnumerateDeviceExtensionProperties(phys_, nullptr, &dn, de.data());
    std::vector<const char*> dexts;
    bool eds_listed = false;
    for (const auto& e : de) {
        if (!std::strcmp(e.extensionName, "VK_KHR_portability_subset")) dexts.push_back("VK_KHR_portability_subset");
        if (!std::strcmp(e.extensionName, "VK_EXT_pipeline_creation_feedback")) {
            dexts.push_back("VK_EXT_pipeline_creation_feedback");   // pipeline-cache hit counts (ADR 0028)
            feedback_ = true;
        }
        if (!std::strcmp(e.extensionName, "VK_EXT_extended_dynamic_state")) eds_listed = true;
    }
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds_f{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    if (eds_listed && dynstate_requested()) {
        // The feature bit decides, not the extension list alone (vkGetPhysicalDeviceFeatures2, or its KHR alias).
        auto gf2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa_(inst_, "vkGetPhysicalDeviceFeatures2"));
        if (!gf2) gf2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa_(inst_, "vkGetPhysicalDeviceFeatures2KHR"));
        if (gf2) {
            VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            q.pNext = &eds_f;
            gf2(phys_, &q);
            if (eds_f.extendedDynamicState) {
                dexts.push_back("VK_EXT_extended_dynamic_state");
                eds1_ = true;
            }
        }
    }
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = qfi_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    auto get_features = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(gipa_(inst_, "vkGetPhysicalDeviceFeatures"));
    VkPhysicalDeviceFeatures have{}, want{};
    if (get_features) get_features(phys_, &have);
    want.samplerAnisotropy = have.samplerAnisotropy;
    aniso_ = have.samplerAnisotropy == VK_TRUE;
    want.textureCompressionBC = have.textureCompressionBC;   // DXT sampled as BC1-3 (MEM-7)
    bc_feature_ = have.textureCompressionBC == VK_TRUE;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pEnabledFeatures = &want;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<std::uint32_t>(dexts.size());
    dci.ppEnabledExtensionNames = dexts.data();
    if (eds1_) {
        eds_f.pNext = nullptr;
        dci.pNext = &eds_f;
    }
    r = vk_.CreateDevice(phys_, &dci, nullptr, &dev_);
    if (r != VK_SUCCESS) return fail("vkCreateDevice", r);
    return init_common();
}

bool VkNvRenderer::open_shared(const VkShared& s) {
    close();
    gipa_ = s.gipa;
    inst_ = s.instance;
    phys_ = s.phys;
    dev_ = s.device;
    qfi_ = s.queue_family;
    queue_ = s.queue;
    qlock_ = s.queue_lock;
    aniso_ = s.anisotropy;
    feedback_ = s.creation_feedback;
    bc_feature_ = s.texture_bc;
    eds1_ = s.eds1;
    own_ = false;
    if (!gipa_ || !inst_ || !phys_ || !dev_) return fail("shared device", VK_ERROR_INITIALIZATION_FAILED);
#define NGB_PG_LOAD_I(fn) vk_.fn = reinterpret_cast<PFN_vk##fn>(gipa_(inst_, "vk" #fn));
    NGB_PG_INSTANCE_FNS(NGB_PG_LOAD_I)
#undef NGB_PG_LOAD_I
    return init_common();
}

bool VkNvRenderer::init_common() {
    if (const char* e = std::getenv("NGB_PGRAPH_CONTEXTS")) set_submit_contexts(std::atoi(e));
#define NGB_PG_LOAD_D(fn) vk_.fn = reinterpret_cast<PFN_vk##fn>(vk_.GetDeviceProcAddr(dev_, "vk" #fn));
    NGB_PG_DEVICE_FNS(NGB_PG_LOAD_D)
#undef NGB_PG_LOAD_D
    if (!vk_.CreateGraphicsPipelines || !vk_.QueueSubmit) return fail("device entry points", VK_ERROR_INITIALIZATION_FAILED);
    dynstate_ = false;
    if (eds1_ && dynstate_requested()) {
#define NGB_PG_EDS(var, name) var = reinterpret_cast<decltype(var)>(vk_.GetDeviceProcAddr(dev_, name));
        NGB_PG_EDS(p_cull_, "vkCmdSetCullModeEXT") NGB_PG_EDS(p_front_, "vkCmdSetFrontFaceEXT")
        NGB_PG_EDS(p_dtest_, "vkCmdSetDepthTestEnableEXT") NGB_PG_EDS(p_dwrite_, "vkCmdSetDepthWriteEnableEXT")
        NGB_PG_EDS(p_dcmp_, "vkCmdSetDepthCompareOpEXT") NGB_PG_EDS(p_stest_, "vkCmdSetStencilTestEnableEXT")
        NGB_PG_EDS(p_sop_, "vkCmdSetStencilOpEXT")
#undef NGB_PG_EDS
        dynstate_ = p_cull_ && p_front_ && p_dtest_ && p_dwrite_ && p_dcmp_ && p_stest_ && p_sop_;
        std::fprintf(stderr, "[pgraph] dynstate %s: cull_mode front_face depth_test depth_write depth_compare stencil_test stencil_op "
                             "stencil_ref/masks dynamic\n", dynstate_ ? "on" : "unavailable (entry points)");
    } else if (dynstate_requested()) {
        std::fprintf(stderr, "[pgraph] dynstate requested but VK_EXT_extended_dynamic_state is not enabled on the device\n");
    }
    VkPhysicalDeviceProperties props;
    vk_.GetPhysicalDeviceProperties(phys_, &props);
    dev_name_ = props.deviceName;
    max_aniso_ = props.limits.maxSamplerAnisotropy;
    ms_supported_ = props.limits.framebufferColorSampleCounts & props.limits.framebufferDepthSampleCounts;
    ubo_align_ = std::max<VkDeviceSize>(props.limits.minUniformBufferOffsetAlignment, 16);
    vk_.GetPhysicalDeviceMemoryProperties(phys_, &memp_);
    // Z24S8 surfaces: D24S8 where the device renders to it, else D32S8 (Apple GPUs have no D24S8).
    for (VkFormat f : {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT}) {
        VkFormatProperties fp{};
        vk_.GetPhysicalDeviceFormatProperties(phys_, f, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) { fmt_z24s8_ = f; break; }
    }
    // Zeta formats a shadow-map stage can sample (map shadows).
    for (int i = 0; i < 2; ++i) {
        VkFormatProperties fp{};
        vk_.GetPhysicalDeviceFormatProperties(phys_, i ? fmt_z24s8_ : VK_FORMAT_D16_UNORM, &fp);
        (i ? z24_sampled_ : z16_sampled_) = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    }
    if (!queue_) vk_.GetDeviceQueue(dev_, qfi_, 0, &queue_);
    // GPU time per submit (local measurement): two timestamps per context when the device has them. What decides is
    // the queue family's timestampValidBits (a family with valid bits writes timestamps whatever
    // timestampComputeAndGraphics says, which only promises it for every graphics and compute family); results are
    // masked to those bits (gpu_ts_delta). rc11 R1: the console's NXVK reports both in the GPU_PASSES header line.
    {
        std::uint32_t qc = 0;
        if (vk_.GetPhysicalDeviceQueueFamilyProperties) vk_.GetPhysicalDeviceQueueFamilyProperties(phys_, &qc, nullptr);
        std::vector<VkQueueFamilyProperties> qf(qc);
        if (qc) vk_.GetPhysicalDeviceQueueFamilyProperties(phys_, &qc, qf.data());
        ts_bits_ = qfi_ < qc ? qf[qfi_].timestampValidBits : (props.limits.timestampComputeAndGraphics ? 64u : 0u);
        char t[128];
        std::snprintf(t, sizeof t, "ts_valid_bits=%u period_ns=%.3f compute_graphics=%d", ts_bits_,
                      static_cast<double>(props.limits.timestampPeriod), props.limits.timestampComputeAndGraphics ? 1 : 0);
        ts_status_ = t;
    }
    if (ts_bits_ > 0 && props.limits.timestampPeriod > 0 && vk_.CreateQueryPool) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        // NGB_PGRAPH_GPU_PASSES=1: room for a timestamp at every pass and transfer boundary (gpu_pass_prof.hpp).
        const char* pe = std::getenv("NGB_PGRAPH_GPU_PASSES");
        const std::uint32_t marks = pe && pe[0] == '1' ? 1022u : 0u;
        qi.queryCount = 2 + marks;
        if (vk_.CreateQueryPool(dev_, &qi, nullptr, &qpool_) == VK_SUCCESS &&
            vk_.CreateQueryPool(dev_, &qi, nullptr, &spare_.qpool) == VK_SUCCESS &&
            (contexts_ < 3 || vk_.CreateQueryPool(dev_, &qi, nullptr, &spare2_.qpool) == VK_SUCCESS)) {
            ts_period_ns_ = props.limits.timestampPeriod;
            work_.gpu_timed = true;
            pass_q_ = marks;
        }
    }
    // BC1-3 (MEM-7): the feature enabled and every format sampled with linear filtering, else DXT is decoded on the CPU.
    // TRANSFER_DST is a Vulkan 1.1 / KHR_maintenance1 format bit: a 1.0-style driver may leave it out although copies
    // into a sampled BC image are core 1.0 (every format with SAMPLED_IMAGE accepts vkCmdCopyBufferToImage). So it is
    // required only when the driver reports any TRANSFER bit for the format.
    bc_allowed_ = !std::getenv("NGB_PGRAPH_NO_BC");
    {
        const char* e = std::getenv("NGB_PGRAPH_MOVIE");
        movie_ok_ = !(e && e[0] == '0');
    }
    if (env_off("NGB_PGRAPH_ANISO_TITLE")) aniso_title_ = false;   // A/B: ignore the title's per-texture max anisotropy
    // GFX-12 (ADR 0028 amendment 4): NGB_PGRAPH_GPU_VP=1 runs transform programs on the GPU, =0 on the CPU interpreter
    // (host harness and console ngb-env.txt); unset keeps kDefaultGpuVp.
    if (const char* e = std::getenv("NGB_PGRAPH_GPU_VP")) gpu_vp_ = e[0] != '0';
    if (env_off("NGB_PGRAPH_CLEAR_FULL")) clear_full_ = false;   // rc8 A/B: whole-surface clears as quads again
    if (const char* e = std::getenv("NGB_PGRAPH_PRESENT_COPY")) present_swap_ = e[0] == '0';   // rc9 A/B: copy per flip
    if (const char* e = std::getenv("NGB_PGRAPH_INDEX_GEN")) index_gen_ = e[0] != '0';
    // #257: a software rasteriser (lavapipe in CI) compiles shader variants while it executes; its job raises the wait.
    if (const char* e = std::getenv("NGB_PGRAPH_FENCE_TIMEOUT_MS")) {
        const long ms = std::atol(e);
        if (ms > 0) fence_timeout_ns_ = static_cast<std::uint64_t>(ms) * 1000000ull;
    }
    // Kelvin::ShadowPolicy: the env A/B wins over the Shadows setting (NvQuality::shadow_maps).
    if (const char* e = std::getenv("NGB_PGRAPH_SHADOWS")) shadow_env_ = std::strcmp(e, "map") == 0 ? 1 : 0;
    shadow_maps_.store(shadow_env_ >= 0 ? shadow_env_ == 1 : quality_.shadow_maps, std::memory_order_relaxed);
    if (const char* e = std::getenv("NGB_PGRAPH_TARGET_PARK")) park_targets_ = e[0] != '0';   // rc11 A/B
    // Shadow PCF shed under a GPU overrun (gfx/shadow_pcf_budget.hpp). Off by default (supervisor 2026-12-23: no measured
    // gain yet; the Mac routes never engage it). Opt-in for a console A/B:
    //   NGB_PGRAPH_SHADOW_PCF_BUDGET=<draws>     draw budget (suggested kShadowPcfBudgetDraws), gated on the GPU time below
    //   NGB_PGRAPH_SHADOW_PCF_OVERRUN_MS=<ms>    that gate (default kShadowPcfOverrunMs; 0 = the rc11b rule, draw count only)
    //   NGB_PGRAPH_SHADOW_PCF_SPIKE_MS=<ms>      the spike step (suggested kShadowPcfSpikeMs), independent of the budget
    shadow_pcf_budget_.set_overrun_ms(gfx::kShadowPcfOverrunMs);
    if (const char* e = std::getenv("NGB_PGRAPH_SHADOW_PCF_BUDGET"))
        shadow_pcf_budget_.set_budget(static_cast<unsigned>(std::strtoul(e, nullptr, 10)));
    if (const char* e = std::getenv("NGB_PGRAPH_SHADOW_PCF_OVERRUN_MS")) shadow_pcf_budget_.set_overrun_ms(std::atof(e));
    if (const char* e = std::getenv("NGB_PGRAPH_SHADOW_PCF_SPIKE_MS")) shadow_pcf_budget_.set_spike(std::atof(e), gfx::kShadowPcfSpikeHold);
    if (const char* e = std::getenv("NGB_PGRAPH_SHADOW_PCF_SPIKE_MS")) shadow_pcf_budget_.set_spike(std::atof(e), gfx::kShadowPcfSpikeHold);
    // rc11 P3: both off by default (set_upload_budget(), set_staging_keep()).
    if (const char* e = std::getenv("NGB_PGRAPH_UPLOAD_BUDGET_KB")) upload_budget_ = std::strtoull(e, nullptr, 10) * 1024u;
    if (const char* e = std::getenv("NGB_PGRAPH_STAGING_KEEP")) staging_keep_ = e[0] == '1';
    // rc7: NGB_PGRAPH_DRAW_WAIT=skip|critical|all (DrawWait); unset or anything else keeps kDefaultDrawWait.
    if (const char* e = std::getenv("NGB_PGRAPH_DRAW_WAIT")) {
        const std::string v(e);
        if (v == "skip" || v == "0") draw_wait_ = DrawWait::Skip;
        else if (v == "critical") draw_wait_ = DrawWait::Critical;
        else if (v == "all" || v == "1") draw_wait_ = DrawWait::All;
    }
    bc_ok_ = bc_feature_;
    bc_status_ = bc_feature_ ? "bc=1" : "bc=0 reason=feature-off";
    for (VkFormat f : {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, VK_FORMAT_BC2_UNORM_BLOCK, VK_FORMAT_BC3_UNORM_BLOCK}) {
        if (!bc_feature_) break;
        VkFormatProperties fp{};
        vk_.GetPhysicalDeviceFormatProperties(phys_, f, &fp);
        const VkFormatFeatureFlags have = fp.optimalTilingFeatures;
        VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        if (have & (VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT))
            need |= VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if ((have & need) != need) {
            bc_ok_ = false;
            char b[96];
            std::snprintf(b, sizeof b, "bc=0 reason=format-%d features=0x%x", static_cast<int>(f), static_cast<unsigned>(have));
            bc_status_ = b;
            break;
        }
    }

    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = qfi_;
    VkResult r = vk_.CreateCommandPool(dev_, &cpi, nullptr, &pool_);
    if (r != VK_SUCCESS) return fail("vkCreateCommandPool", r);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool_;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    if ((r = vk_.AllocateCommandBuffers(dev_, &cai, &cmd_)) != VK_SUCCESS) return fail("vkAllocateCommandBuffers", r);
    if ((r = vk_.AllocateCommandBuffers(dev_, &cai, &spare_.cmd)) != VK_SUCCESS) return fail("vkAllocateCommandBuffers", r);
    if (contexts_ == 3 && (r = vk_.AllocateCommandBuffers(dev_, &cai, &spare2_.cmd)) != VK_SUCCESS)
        return fail("vkAllocateCommandBuffers", r);
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if ((r = vk_.CreateFence(dev_, &fci, nullptr, &fence_)) != VK_SUCCESS) return fail("vkCreateFence", r);
    if ((r = vk_.CreateFence(dev_, &fci, nullptr, &spare_.fence)) != VK_SUCCESS) return fail("vkCreateFence", r);
    if (contexts_ == 3 && (r = vk_.CreateFence(dev_, &fci, nullptr, &spare2_.fence)) != VK_SUCCESS) return fail("vkCreateFence", r);

    // Render pass: one RGBA8 colour attachment, load and store, kept in COLOR_ATTACHMENT_OPTIMAL.
    VkAttachmentDescription att{};
    att.format = kFormat;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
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
    if ((r = vk_.CreateRenderPass(dev_, &rpi, nullptr, &rp_)) != VK_SUCCESS) return fail("vkCreateRenderPass", r);

    // Set 0: binding 0 combiner state (dynamic UBO), bindings 1-4 t0-t3 samplers, and for the FF vertex shader
    // (ADR 0028) binding 5 the vertex ring as a storage buffer (raw attributes), 6 the per-draw attribute layout and
    // 7 the FF state (dynamic UBOs); the VP shader (amendment 4) reads its program from 7 and its state from 8.
    // Push constants: texture info.
    VkDescriptorSetLayoutBinding b[9]{};
    b[0].binding = 0;
    b[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    b[0].descriptorCount = 1;
    b[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    for (int i = 1; i < 5; ++i) {
        b[i].binding = static_cast<std::uint32_t>(i);
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    b[5].binding = 5;
    b[5].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    b[5].descriptorCount = 1;
    b[5].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    for (int i = 6; i < 9; ++i) {
        b[i].binding = static_cast<std::uint32_t>(i);
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 9;
    dli.pBindings = b;
    if ((r = vk_.CreateDescriptorSetLayout(dev_, &dli, nullptr, &dsl_)) != VK_SUCCESS) return fail("vkCreateDescriptorSetLayout", r);
    // texture info (64) + alpha test (16) + render-target regions (32) + the title's mip LOD bias per stage (16): 128
    // bytes, the minimum every device offers.
    VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &dsl_;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    if ((r = vk_.CreatePipelineLayout(dev_, &pli, nullptr, &pl_)) != VK_SUCCESS) return fail("vkCreatePipelineLayout", r);
    VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4 * kMaxSets},
                                  {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * kMaxSets},
                                  {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kMaxSets}};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = kMaxSets;
    dpi.poolSizeCount = 3;
    dpi.pPoolSizes = ps;
    if ((r = vk_.CreateDescriptorPool(dev_, &dpi, nullptr, &dpool_)) != VK_SUCCESS) return fail("vkCreateDescriptorPool", r);
    if ((r = vk_.CreateDescriptorPool(dev_, &dpi, nullptr, &spare_.dpool)) != VK_SUCCESS)
        return fail("vkCreateDescriptorPool", r);
    if (contexts_ == 3 && (r = vk_.CreateDescriptorPool(dev_, &dpi, nullptr, &spare2_.dpool)) != VK_SUCCESS)
        return fail("vkCreateDescriptorPool", r);

    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = sizeof(kPgraphVertSpv);
    smi.pCode = kPgraphVertSpv;
    if ((r = vk_.CreateShaderModule(dev_, &smi, nullptr, &vs_)) != VK_SUCCESS) return fail("vertex shader", r);
    smi.codeSize = sizeof(kPgraphFragSpv);
    smi.pCode = kPgraphFragSpv;
    if ((r = vk_.CreateShaderModule(dev_, &smi, nullptr, &fs_)) != VK_SUCCESS) return fail("fragment shader", r);
    smi.codeSize = sizeof(kPgraphFfVertSpv);
    smi.pCode = kPgraphFfVertSpv;
    if ((r = vk_.CreateShaderModule(dev_, &smi, nullptr, &ffvs_)) != VK_SUCCESS) return fail("FF vertex shader", r);
    smi.codeSize = sizeof(kPgraphVpVertSpv);
    smi.pCode = kPgraphVpVertSpv;
    if ((r = vk_.CreateShaderModule(dev_, &smi, nullptr, &vpvs_)) != VK_SUCCESS) return fail("VP vertex shader", r);
    smi.codeSize = sizeof(kPgraphSpecFragSpv);
    smi.pCode = kPgraphSpecFragSpv;
    if ((r = vk_.CreateShaderModule(dev_, &smi, nullptr, &specfs_)) != VK_SUCCESS) return fail("specialised combiner", r);
    smi.codeSize = sizeof(kPgraphBumpFragSpv);
    smi.pCode = kPgraphBumpFragSpv;
    if ((r = vk_.CreateShaderModule(dev_, &smi, nullptr, &bumpfs_)) != VK_SUCCESS) return fail("bump fragment shader", r);
    {   // An empty pipeline cache until open_pipeline_cache() replaces it with the one on disk.
        VkPipelineCacheCreateInfo pci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        if (vk_.CreatePipelineCache(dev_, &pci, nullptr, &pcache_) != VK_SUCCESS) pcache_ = VK_NULL_HANDLE;
    }
    pstats_.feedback = feedback_;
    start_worker();

    if (!create_buffer(kVtxRing, kVtxUsage, &vtx_) ||
        !create_buffer(kIdxRing, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &idx_) ||
        !create_buffer(kIdxRing, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &spare_.idx) ||
        !create_buffer(kUboRing, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &ubo_) ||
        !create_buffer(kStaging, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &staging_) ||
        !create_buffer(kVtxRing, kVtxUsage, &spare_.vtx) ||
        !create_buffer(kUboRing, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &spare_.ubo) ||
        !create_buffer(kStaging, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &spare_.staging))
        return false;
    if (contexts_ == 3 && (!create_buffer(kVtxRing, kVtxUsage, &spare2_.vtx) ||
                           !create_buffer(kIdxRing, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &spare2_.idx) ||
                           !create_buffer(kUboRing, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, &spare2_.ubo) ||
                           !create_buffer(kStaging, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &spare2_.staging)))
        return false;
    // 1x1 texture bound to unused sampler slots.
    if (!create_image(1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &dummy_)) return false;
    ok_ = true;
    if (!begin_cmd()) return false;
    const std::uint8_t px[4] = {0, 0, 0, 255};
    std::memcpy(staging_.map, px, 4);
    staging_.used = 4;
    barrier(dummy_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy cp{};
    cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.imageExtent = {1, 1, 1};
    vk_.CmdCopyBufferToImage(cmd_, staging_.buf, dummy_.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    barrier(dummy_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return wait_idle();
}

void VkNvRenderer::close() {
    stop_worker();
    if (dynstate_ && !raw_zk_.empty()) {
        std::set<std::uint64_t> norm;
        for (std::uint64_t z : raw_zk_) norm.insert(z & kDynKeep);
        std::fprintf(stderr, "[pgraph] dynstate: %zu distinct depth/stencil/cull states -> %zu pipeline state variants (%zu pipelines built)\n",
                     raw_zk_.size(), norm.size(), pipes_.size());
    }
    if (dev_ && ok_ && cache_fs_) save_pipeline_cache();
    if (!dev_) {
        if (own_ && inst_ && vk_.DestroyInstance) vk_.DestroyInstance(inst_, nullptr);
        inst_ = VK_NULL_HANDLE;
        return;
    }
    if (vk_.DeviceWaitIdle) {
        if (qlock_) {
            std::lock_guard<std::mutex> g(*qlock_);
            vk_.DeviceWaitIdle(dev_);
        } else {
            vk_.DeviceWaitIdle(dev_);
        }
    }
    if (vk_.DestroyPipeline) {
        for (auto& p : pipes_) vk_.DestroyPipeline(dev_, p.second, nullptr);
        for (auto& s : samplers_) vk_.DestroySampler(dev_, s.second, nullptr);
        for (auto& t : targets_) destroy_image(t.second);
        for (auto& t : mstargets_) destroy_image(t.second);
        for (auto& t : zetas_) destroy_image(t.second);
        for (auto& t : parked_) destroy_image(t.second);
        for (auto& p : present_) destroy_image(p);
        for (auto& r : rpz_) vk_.DestroyRenderPass(dev_, r.second, nullptr);
        for (auto& t : textures_) destroy_image(t.second);
        for (auto& m : movies_)
            for (auto& sl : m.second.slot) {
                destroy_image(sl.im);
                destroy_image(sl.up);
            }
        mfsr_close();
        for (auto& g : graveyard_) destroy_image(g.im);
        destroy_image(dummy_);
        destroy_buffer(vtx_);
        destroy_buffer(upload_);
        destroy_buffer(idx_);
        destroy_buffer(spare_.idx);
        destroy_buffer(ubo_);
        destroy_buffer(staging_);
        destroy_buffer(readback_);
        destroy_buffer(spare_.vtx);
        destroy_buffer(spare_.ubo);
        destroy_buffer(spare_.staging);
        if (spare_.dpool) vk_.DestroyDescriptorPool(dev_, spare_.dpool, nullptr);
        if (spare_.fence) vk_.DestroyFence(dev_, spare_.fence, nullptr);
        destroy_buffer(spare2_.idx);
        destroy_buffer(spare2_.vtx);
        destroy_buffer(spare2_.ubo);
        destroy_buffer(spare2_.staging);
        if (spare2_.dpool) vk_.DestroyDescriptorPool(dev_, spare2_.dpool, nullptr);
        if (spare2_.fence) vk_.DestroyFence(dev_, spare2_.fence, nullptr);
        if (spare2_.qpool) vk_.DestroyQueryPool(dev_, spare2_.qpool, nullptr);
        if (qpool_) vk_.DestroyQueryPool(dev_, qpool_, nullptr);
        if (spare_.qpool) vk_.DestroyQueryPool(dev_, spare_.qpool, nullptr);
        if (vs_) vk_.DestroyShaderModule(dev_, vs_, nullptr);
        if (ffvs_) vk_.DestroyShaderModule(dev_, ffvs_, nullptr);
        if (vpvs_) vk_.DestroyShaderModule(dev_, vpvs_, nullptr);
        if (specfs_) vk_.DestroyShaderModule(dev_, specfs_, nullptr);
        if (bumpfs_) vk_.DestroyShaderModule(dev_, bumpfs_, nullptr);
        for (auto& d : wdone_)
            if (d.pipe) vk_.DestroyPipeline(dev_, d.pipe, nullptr);
        if (pcache_) vk_.DestroyPipelineCache(dev_, pcache_, nullptr);
        if (fs_) vk_.DestroyShaderModule(dev_, fs_, nullptr);
        if (dpool_) vk_.DestroyDescriptorPool(dev_, dpool_, nullptr);
        if (pl_) vk_.DestroyPipelineLayout(dev_, pl_, nullptr);
        if (dsl_) vk_.DestroyDescriptorSetLayout(dev_, dsl_, nullptr);
        if (rp_) vk_.DestroyRenderPass(dev_, rp_, nullptr);
        if (fence_) vk_.DestroyFence(dev_, fence_, nullptr);
        if (pool_) vk_.DestroyCommandPool(dev_, pool_, nullptr);
    }
    pipes_.clear();
    samplers_.clear();
    targets_.clear();
    mstargets_.clear();
    zetas_.clear();
    rpz_.clear();
    textures_.clear();
    movies_.clear();
    movie_bytes_ = 0;
    graveyard_.clear();
    tex_bytes_ = 0;
    vs_ = fs_ = ffvs_ = specfs_ = VK_NULL_HANDLE;
    pcache_ = VK_NULL_HANDLE;
    wdone_.clear();
    wq_.clear();
    wq_uber_.clear();
    requested_.clear();
    demand_t_.clear();
    spec_demanded_.clear();
    spec_tab_.clear();
    spec_ids_.clear();
    spec_words_.clear();
    spec_id_ = 0;
    spec_serial_ = last_words_serial_ = ~0ull;
    last_pipe_ = VK_NULL_HANDLE;
    last_sk_ = PipeKey{};
    last_set_ = VK_NULL_HANDLE;
    for (int i = 0; i < 4; ++i) {
        smp_key_[i] = ~0u;
        smp_last_[i] = VK_NULL_HANDLE;
    }
    packed_words_.clear();
    packed_gen_ = 0;
    wq_pre_.clear();
    wq_early_.clear();
    recipes_.clear();
    recipe_by_key_.clear();
    last_use_ = nullptr;
    done_keys_.clear();
    phase_ = PrewarmPhase();
    phase_later_.clear();
    prewarm_ = gfx::PrewarmScheduler(prewarm_.limits());
    prewarm_started_ = false;
    prewarm_inflight_ = 0;
    cache_fs_ = nullptr;
    dpool_ = VK_NULL_HANDLE;
    pl_ = VK_NULL_HANDLE;
    dsl_ = VK_NULL_HANDLE;
    rp_ = VK_NULL_HANDLE;
    fence_ = VK_NULL_HANDLE;
    pool_ = VK_NULL_HANDLE;
    cmd_ = VK_NULL_HANDLE;
    spare_ = Ctx{};
    spare2_ = Ctx{};
    qpool_ = VK_NULL_HANDLE;
    timed_ = false;
    pending_ = false;
    if (own_) {
        if (vk_.DestroyDevice) vk_.DestroyDevice(dev_, nullptr);
        if (vk_.DestroyInstance) vk_.DestroyInstance(inst_, nullptr);
    }
    dev_ = VK_NULL_HANDLE;
    inst_ = VK_NULL_HANDLE;
    queue_ = VK_NULL_HANDLE;
    ok_ = recording_ = false;
    qlock_ = nullptr;
    inject_ = VK_SUCCESS;
    fatal_.store(VK_SUCCESS, std::memory_order_relaxed);
    pass_ = nullptr;
    pass_z_ = nullptr;
}

std::uint32_t VkNvRenderer::memory_type(std::uint32_t bits, VkMemoryPropertyFlags want) {
    for (std::uint32_t i = 0; i < memp_.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (memp_.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

bool VkNvRenderer::create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, Buffer* b) {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size;
    bi.usage = usage;
    VkResult r = vk_.CreateBuffer(dev_, &bi, nullptr, &b->buf);
    if (r != VK_SUCCESS) return fail("vkCreateBuffer", r);
    VkMemoryRequirements mr;
    vk_.GetBufferMemoryRequirements(dev_, b->buf, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) return fail("host-visible memory", VK_ERROR_OUT_OF_DEVICE_MEMORY);
    if ((r = vk_.AllocateMemory(dev_, &ai, nullptr, &b->mem)) != VK_SUCCESS) return fail("vkAllocateMemory", r);
    b->alloc = mr.size;
    dev_bytes_ += mr.size;
    work_.device_peak_bytes = std::max(work_.device_peak_bytes, dev_bytes_);
    vk_.BindBufferMemory(dev_, b->buf, b->mem, 0);
    if ((r = vk_.MapMemory(dev_, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map)) != VK_SUCCESS) return fail("vkMapMemory", r);
    b->size = size;
    b->used = 0;
    return true;
}

void VkNvRenderer::destroy_buffer(Buffer& b) {
    if (b.map) vk_.UnmapMemory(dev_, b.mem);
    if (b.buf) vk_.DestroyBuffer(dev_, b.buf, nullptr);
    if (b.mem) vk_.FreeMemory(dev_, b.mem, nullptr);
    dev_bytes_ -= std::min(dev_bytes_, static_cast<std::uint64_t>(b.alloc));
    b = Buffer{};
}

// Grows a ring of the current submit context to at least `need` (doubling, capped). Only called right after flush():
// the context's last submit is complete and nothing recorded references the buffer. Descriptor sets of this context
// name the UBO, so they are dropped with it.
bool VkNvRenderer::grow_ring(Buffer& b, VkDeviceSize need, VkDeviceSize cap, VkBufferUsageFlags usage) {
    VkDeviceSize n = b.size;
    while (n < need && n < cap) n *= 2;
    n = std::min(n, cap);
    if (n <= b.size) return true;
    // Allocate the larger buffer first: on failure (OOM is fatal via fail(): the owner falls back to the CPU renderer)
    // the old ring stays valid, never a zero-size ring that a later grow would double forever.
    Buffer nb;
    if (!create_buffer(n, usage, &nb)) {
        destroy_buffer(nb);
        return false;
    }
    destroy_buffer(b);
    b = nb;
    // Descriptor sets name the UBO ring (combiner and FF state) and the vertex ring (the FF shader's storage buffer).
    if (usage & (VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)) {
        dcache_.clear();
        last_set_ = VK_NULL_HANDLE;
        vk_.ResetDescriptorPool(dev_, dpool_, 0);
        dsets_used_ = 0;
        last_uoff_ = kNoOffset;
        last_ffoff_ = last_vpprog_off_ = last_vpst_off_ = kNoOffset;
    }
    ++work_.ring_grows;
    return true;
}

gfx::NvUploadRing VkNvRenderer::upload_ring(std::size_t bytes) {
    // Handed again (a new producer starts at its beginning): the GPU finishes every draw that named it first.
    if (upload_.buf && !wait_idle()) return {};
    if (!upload_.buf && ok_ && bytes &&
        !create_buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &upload_)) {
        destroy_buffer(upload_);
        return {};
    }
    return gfx::NvUploadRing{static_cast<std::uint8_t*>(upload_.map), static_cast<std::size_t>(upload_.size)};
}

std::uint64_t VkNvRenderer::ring_bytes() const {
    return vtx_.size + idx_.size + ubo_.size + staging_.size + spare_.vtx.size + spare_.idx.size + spare_.ubo.size +
           spare_.staging.size + spare2_.vtx.size + spare2_.idx.size + spare2_.ubo.size + spare2_.staging.size;
}

std::uint64_t VkNvRenderer::img_bytes(const Img& im) {
    const std::uint64_t bpp = im.format == VK_FORMAT_D16_UNORM ? 2 : im.format == VK_FORMAT_D32_SFLOAT_S8_UINT ? 8 : 4;
    return static_cast<std::uint64_t>(im.w) * static_cast<std::uint64_t>(im.h) * bpp * static_cast<std::uint64_t>(im.samples);
}

std::uint64_t VkNvRenderer::target_bytes() const {
    std::uint64_t n = 0;
    for (const auto* m : {&targets_, &mstargets_, &zetas_, &parked_})
        for (const auto& t : *m) n += img_bytes(t.second);
    return n;
}

// At a flip: render targets and zeta buffers not used in this or the previous frame are evicted, least recently used
// first, while the total is over the budget; any unused for 1800 frames (30 s at 60 Hz) goes regardless. A title that
// draws into an evicted surface again gets a fresh (black) one, as after a scale change.
void VkNvRenderer::evict_targets() {
    ++flips_;
    frame_wait_ms_ = 0;   // a new frame: a new draw-wait budget
    frame_wait_capped_ = false;
    end_upload_frame();
    // GPU time measured since the previous flip (the contexts whose fences were collected: usually the frame before).
    if (work_.gpu_ms > pcf_gpu_mark_) pcf_gpu_recent_ = work_.gpu_ms - pcf_gpu_mark_;
    pcf_gpu_mark_ = work_.gpu_ms;
    shadow_pcf_budget_.end_frame(work_.gpu_timed ? pcf_gpu_recent_ : -1.0);
    work_.shadow_pcf_shed_frames = shadow_pcf_budget_.shed_frames();
    // Textures (MEM-7): over the budget, least recently used first; any unused for 1800 frames regardless.
    evict_textures(0);
    evict_movies(false);
    reap_graveyard();
    if (!deferred_.empty()) drain_deferred();
    std::uint64_t total = target_bytes();
    work_.target_peak_bytes = std::max(work_.target_peak_bytes, total);
    struct Cand { std::uint64_t last; std::map<std::uint64_t, Img>* m; std::uint64_t key; };
    std::vector<Cand> c;
    for (auto* m : {&targets_, &mstargets_, &zetas_, &parked_})
        for (auto& t : *m)
            if (t.second.last_use + 2 <= flips_ && (total > target_budget_ || t.second.last_use + 1800 <= flips_))
                c.push_back({t.second.last_use, m, t.first});
    if (c.empty()) return;
    std::sort(c.begin(), c.end(), [](const Cand& a, const Cand& b) { return a.last < b.last; });
    if (!wait_idle()) return;
    for (const Cand& x : c) {
        auto it = x.m->find(x.key);
        if (it == x.m->end()) continue;
        if (total <= target_budget_ && it->second.last_use + 1800 > flips_) continue;
        total -= img_bytes(it->second);
        destroy_image(it->second);
        x.m->erase(it);
        ++work_.targets_evicted;
    }
}

bool VkNvRenderer::create_image(int w, int h, VkImageUsageFlags usage, Img* im, VkFormat fmt, int levels,
                                VkSampleCountFlagBits samples) {
    im->format = fmt;
    im->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    if (fmt == VK_FORMAT_D16_UNORM || fmt == VK_FORMAT_D32_SFLOAT) im->aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    if (fmt == VK_FORMAT_D24_UNORM_S8_UINT || fmt == VK_FORMAT_D32_SFLOAT_S8_UINT)
        im->aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent = {static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), 1};
    ii.mipLevels = static_cast<std::uint32_t>(levels);
    ii.arrayLayers = 1;
    ii.samples = samples;
    im->samples = samples;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = vk_.CreateImage(dev_, &ii, nullptr, &im->img);
    if (r != VK_SUCCESS) return fail("vkCreateImage", r);
    VkMemoryRequirements mr;
    vk_.GetImageMemoryRequirements(dev_, im->img, &mr);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = memory_type(mr.memoryTypeBits, 0);
    if ((r = vk_.AllocateMemory(dev_, &ai, nullptr, &im->mem)) != VK_SUCCESS) return fail("vkAllocateMemory (image)", r);
    im->alloc = mr.size;
    im->levels = levels;
    dev_bytes_ += mr.size;
    work_.device_peak_bytes = std::max(work_.device_peak_bytes, dev_bytes_);
    vk_.BindImageMemory(dev_, im->img, im->mem, 0);
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im->img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange = {im->aspect, 0, static_cast<std::uint32_t>(levels), 0, 1};
    if ((r = vk_.CreateImageView(dev_, &vi, nullptr, &im->view)) != VK_SUCCESS) return fail("vkCreateImageView", r);
    im->w = w;
    im->h = h;
    im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) {
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = render_pass_for(VK_FORMAT_UNDEFINED, samples);
        if (!fi.renderPass) return false;
        fi.attachmentCount = 1;
        fi.pAttachments = &im->view;
        fi.width = static_cast<std::uint32_t>(w);
        fi.height = static_cast<std::uint32_t>(h);
        fi.layers = 1;
        if ((r = vk_.CreateFramebuffer(dev_, &fi, nullptr, &im->fb)) != VK_SUCCESS) return fail("vkCreateFramebuffer", r);
    }
    return true;
}

void VkNvRenderer::destroy_image(Img& im) {
    // A cached descriptor set may name this image's view, and a new view can reuse the handle value.
    purge_view(im.view);
    if (im.depth_view) {
        purge_view(im.depth_view);
        vk_.DestroyImageView(dev_, im.depth_view, nullptr);
    }
    for (auto& f : im.fbz) vk_.DestroyFramebuffer(dev_, f.second, nullptr);
    // A zeta image going away: drop the colour targets' framebuffers that use it.
    if (im.aspect != VK_IMAGE_ASPECT_COLOR_BIT && im.view)
    {
        auto drop = [&](Img& t) {
            auto f = t.fbz.find(im.view);
            if (f != t.fbz.end()) {
                vk_.DestroyFramebuffer(dev_, f->second, nullptr);
                t.fbz.erase(f);
            }
        };
        for (auto* m : {&targets_, &mstargets_, &parked_})
            for (auto& t : *m) drop(t.second);
        for (Img& p : present_) drop(p);   // ping-pong: a present image was a target and keeps its framebuffers
    }
    if (im.fb) vk_.DestroyFramebuffer(dev_, im.fb, nullptr);
    if (im.view) vk_.DestroyImageView(dev_, im.view, nullptr);
    if (im.img) vk_.DestroyImage(dev_, im.img, nullptr);
    if (im.mem) vk_.FreeMemory(dev_, im.mem, nullptr);
    dev_bytes_ -= std::min(dev_bytes_, static_cast<std::uint64_t>(im.alloc));
    im = Img{};
}

bool VkNvRenderer::begin_cmd() {
    if (recording_) return true;
    if (fatal_.load(std::memory_order_relaxed) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk_.ResetCommandBuffer(cmd_, 0);
    const VkResult r = vk_.BeginCommandBuffer(cmd_, &bi);
    if (r != VK_SUCCESS) return fail("vkBeginCommandBuffer", r);
    recording_ = true;
    forget_binds(true);
    if (qpool_) {
        vk_.CmdResetQueryPool(cmd_, qpool_, 0, 2 + pass_q_);
        vk_.CmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool_, 0);
    }
    segs_.clear();
    if (pass_q_) gpu_mark(GpuSeg::Other);
    return true;
}

void VkNvRenderer::gpu_mark(GpuSeg kind, const Img* im, const Img* z) {
    if (!pass_q_ || !qpool_ || !recording_ || pass_) return;
    if (segs_.size() >= pass_q_) {
        pass_stats_.note_overflow();
        return;
    }
    vk_.CmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool_, 2 + static_cast<std::uint32_t>(segs_.size()));
    GpuSegMeta m;
    m.kind = kind;
    if (im) {
        m.w = im->w;
        m.h = im->h;
        m.samples = static_cast<std::uint8_t>(im->samples);
    }
    m.depth = z != nullptr;
    segs_.push_back(m);
}

// Adds the GPU time of a completed context's command buffer (its fence was waited for).
void VkNvRenderer::collect_gpu_time(VkQueryPool qp, bool* timed, std::vector<GpuSegMeta>* segs) {
    if (!*timed || !qp) return;
    *timed = false;
    std::uint64_t t[2] = {0, 0};
    if (vk_.GetQueryPoolResults(dev_, qp, 0, 2, sizeof t, t, sizeof t[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
        (ts_bits_ < 64 || t[1] >= t[0])) {
        const std::uint64_t span = gpu_ts_delta(t[0], t[1], ts_bits_);
        work_.gpu_ms += static_cast<double>(span) * ts_period_ns_ / 1e6;
        ++work_.gpu_submits;
        if (pass_q_ && segs && !segs->empty()) {
            const std::uint32_t n = static_cast<std::uint32_t>(segs->size());
            std::vector<std::uint64_t> m(n + 1, 0);
            if (vk_.GetQueryPoolResults(dev_, qp, 2, n, n * sizeof m[0], m.data(), sizeof m[0], VK_QUERY_RESULT_64_BIT) ==
                VK_SUCCESS) {
                m[n] = t[1];
                for (std::uint32_t i = 0; i < n; ++i) {
                    // Offsets from the command buffer's first timestamp (wrap-safe), clamped to the span. A timestamp
                    // written before its predecessor completed (BOTTOM_OF_PIPE is monotonic on one queue, but be safe):
                    // the segment counts as zero.
                    const std::uint64_t a = std::min(gpu_ts_delta(t[0], m[i], ts_bits_), span);
                    const std::uint64_t b = std::max(std::min(gpu_ts_delta(t[0], m[i + 1], ts_bits_), span), a);
                    const double ms = static_cast<double>(b - a) * ts_period_ns_ / 1e6;
                    pass_stats_.add((*segs)[i], ms);
                    pass_table_.add((*segs)[i], ms);
                }
            }
        }
    }
    if (segs) segs->clear();
}

void VkNvRenderer::forget_binds(bool command_buffer) {
    bound_pipe_ = VK_NULL_HANDLE;
    bound_set_ = VK_NULL_HANDLE;
    bound_uoff_[0] = bound_uoff_[1] = bound_uoff_[2] = bound_uoff_[3] = ~0u;
    bound_info_ok_ = bound_vp_ = bound_sc_ok_ = bound_bc_ok_ = bound_db_ok_ = bound_dyn_ok_ = false;
    if (command_buffer) bound_vtx_ = bound_idx_ = false;
}

void VkNvRenderer::end_pass() {
    if (pass_) {
        vk_.CmdEndRenderPass(cmd_);
        pass_ = nullptr;
        pass_z_ = nullptr;
    }
}

VkRenderPass VkNvRenderer::render_pass_for(VkFormat zf, VkSampleCountFlagBits samples) {
    if (zf == VK_FORMAT_UNDEFINED && samples == VK_SAMPLE_COUNT_1_BIT) return rp_;
    const std::uint64_t key = static_cast<std::uint64_t>(zf) | static_cast<std::uint64_t>(samples) << 32;
    auto it = rpz_.find(key);
    if (it != rpz_.end()) return it->second;
    VkAttachmentDescription att[2]{};
    att[0].format = kFormat;
    att[0].samples = samples;
    att[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    att[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att[0].initialLayout = att[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att[1] = att[0];
    att[1].format = zf;
    att[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    att[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    att[1].initialLayout = att[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkAttachmentReference cref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference zref{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &cref;
    sub.pDepthStencilAttachment = zf != VK_FORMAT_UNDEFINED ? &zref : nullptr;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = zf != VK_FORMAT_UNDEFINED ? 2 : 1;
    rpi.pAttachments = att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    VkRenderPass rp = VK_NULL_HANDLE;
    const VkResult r = vk_.CreateRenderPass(dev_, &rpi, nullptr, &rp);
    if (r != VK_SUCCESS) {
        fail("vkCreateRenderPass (depth)", r);
        return VK_NULL_HANDLE;
    }
    rpz_.emplace(key, rp);
    return rp;
}

bool VkNvRenderer::begin_pass(Img* tgt, Img* z) {
    if (pass_ == tgt && pass_z_ == z && pass_) return true;
    end_pass();
    gpu_mark(GpuSeg::Pass, tgt, z);
    if (z) barrier2(*tgt, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, *z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    else barrier(*tgt, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rb.renderPass = render_pass_for(VK_FORMAT_UNDEFINED, tgt->samples);
    rb.framebuffer = tgt->fb;
    if (tgt->samples != VK_SAMPLE_COUNT_1_BIT) tgt->ms_dirty = true;
    if (z) {
        rb.renderPass = render_pass_for(z->format, tgt->samples);
        if (!rb.renderPass) return false;
        VkFramebuffer& fb = tgt->fbz[z->view];
        if (!fb) {
            const VkImageView views[2] = {tgt->view, z->view};
            VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            fi.renderPass = rb.renderPass;
            fi.attachmentCount = 2;
            fi.pAttachments = views;
            fi.width = static_cast<std::uint32_t>(tgt->w);
            fi.height = static_cast<std::uint32_t>(tgt->h);
            fi.layers = 1;
            const VkResult r = vk_.CreateFramebuffer(dev_, &fi, nullptr, &fb);
            if (r != VK_SUCCESS) {
                tgt->fbz.erase(z->view);
                return fail("vkCreateFramebuffer (depth)", r);
            }
        }
        rb.framebuffer = fb;
    }
    rb.renderArea = {{0, 0}, {static_cast<std::uint32_t>(tgt->w), static_cast<std::uint32_t>(tgt->h)}};
    vk_.CmdBeginRenderPass(cmd_, &rb, VK_SUBPASS_CONTENTS_INLINE);
    ++work_.passes;
    // Dynamic state and bindings persist across render passes in a command buffer, but a new target needs its own
    // viewport and the pipeline's render pass may differ: start the pass with nothing assumed.
    forget_binds(false);
    pass_ = tgt;
    pass_z_ = z;
    return true;
}

VkFormat VkNvRenderer::zeta_vk_format(unsigned zf) const {
    return zf == 1 ? VK_FORMAT_D16_UNORM : zf == 2 ? fmt_z24s8_ : VK_FORMAT_UNDEFINED;
}

VkNvRenderer::Img* VkNvRenderer::zeta(const NvSurface& s) {
    if (!s.has_zeta()) return nullptr;
    const VkFormat f = zeta_vk_format(s.zeta_format);
    if (f == VK_FORMAT_UNDEFINED) return nullptr;
    auto it = zetas_.find(skey(s.zeta_offset, s.w, s.h));
    const int zw = scaled(s.w), zh = scaled(s.h);
    // Shadows turned on: a zeta image made without SAMPLED usage is made again (once per image; the title clears it).
    const bool want_sampled = shadow_maps_.load(std::memory_order_relaxed) && (s.zeta_format == 1 ? z16_sampled_ : z24_sampled_);
    const std::uint64_t sk = skey(s.zeta_offset, s.w, s.h);
    if (it != zetas_.end() &&
        (it->second.w != zw || it->second.h != zh || it->second.format != f || it->second.samples != samples_ ||
         (want_sampled && !it->second.sampled))) {
        // rc11: only a size change (scale) parks; a format, sample-count or usage change is rare and drains as before.
        const bool size_only = it->second.format == f && it->second.samples == samples_ && !(want_sampled && !it->second.sampled);
        if (park_targets_ && size_only) {
            park(2, sk, it->second);
        } else {
            wait_idle();
            destroy_image(it->second);
        }
        zetas_.erase(it);
        it = zetas_.end();
    }
    if (it == zetas_.end()) {
        Img im;
        // Map shadows: sampleable where the device samples the format (single-sampled ones only are sampled;
        // shadow_source() checks the usage).
        const VkImageUsageFlags su = want_sampled ? VK_IMAGE_USAGE_SAMPLED_BIT : 0;
        if (!(park_targets_ && unpark(2, sk, zw, zh, f, samples_, want_sampled, &im))) {
            if (!create_image(zw, zh, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | su, &im, f, 1,
                              samples_))
                return nullptr;
            im.sampled = su != 0;
            ++work_.targets_created;
        }
        it = zetas_.emplace(sk, im).first;
        if (!begin_cmd()) return nullptr;
        end_pass();
        gpu_mark(GpuSeg::ClearImage, &it->second);
        barrier(it->second, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearDepthStencilValue v{1.0f, 0};
        const VkImageSubresourceRange rng{it->second.aspect, 0, 1, 0, 1};
        vk_.CmdClearDepthStencilImage(cmd_, it->second.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &rng);
        barrier(it->second, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }
    it->second.last_use = flips_;
    return &it->second;
}

namespace {
// The pipeline stages and accesses an image in `l` is used with here (rc8 GPU: a transition waits for those stages only,
// not for all commands; the render passes, transfers and samplers of this renderer are the only users of these images).
void layout_scope(VkImageLayout l, VkPipelineStageFlags* st, VkAccessFlags* ac) {
    switch (l) {
        case VK_IMAGE_LAYOUT_UNDEFINED:
            *st = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            *ac = 0;
            return;
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            *st = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            *ac = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            return;
        case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
            *st = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            *ac = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            return;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            *st = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            *ac = VK_ACCESS_SHADER_READ_BIT;
            return;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            *st = VK_PIPELINE_STAGE_TRANSFER_BIT;
            *ac = VK_ACCESS_TRANSFER_READ_BIT;
            return;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            *st = VK_PIPELINE_STAGE_TRANSFER_BIT;
            *ac = VK_ACCESS_TRANSFER_WRITE_BIT;
            return;
        default:
            *st = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            *ac = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            return;
    }
}
}  // namespace

// Presented copies are also read by the consumer (compositor) on the shared queue with its own barriers: they keep the
// full all-commands dependency.
bool VkNvRenderer::is_present_image(const Img& im) const {
    for (const Img& p : present_)
        if (&p == &im) return true;
    return false;
}

void VkNvRenderer::barrier(Img& im, VkImageLayout to) {
    barrier2(im, to, im, to);
}

void VkNvRenderer::barrier2(Img& a, VkImageLayout ta, Img& b, VkImageLayout tb) {
    VkImageMemoryBarrier ib[2];
    VkPipelineStageFlags src = 0, dst = 0;
    std::uint32_t n = 0;
    for (int i = 0; i < 2; ++i) {
        Img& im = i ? b : a;
        const VkImageLayout to = i ? tb : ta;
        if (im.layout == to || (i && &b == &a)) continue;
        VkImageMemoryBarrier& m = ib[n++];
        m = VkImageMemoryBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        VkPipelineStageFlags s0, s1;
        if (im.handed_out || is_present_image(im)) {
            im.handed_out = false;
            s0 = s1 = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
            m.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            m.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        } else {
            layout_scope(im.layout, &s0, &m.srcAccessMask);
            layout_scope(to, &s1, &m.dstAccessMask);
            m.srcAccessMask &= ~(VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);   // reads need no flush
        }
        src |= s0;
        dst |= s1;
        m.oldLayout = im.layout;
        m.newLayout = to;
        m.srcQueueFamilyIndex = m.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        m.image = im.img;
        m.subresourceRange = {im.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
        im.layout = to;
        ++work_.barriers;
    }
    if (n) vk_.CmdPipelineBarrier(cmd_, src, dst, 0, 0, nullptr, 0, nullptr, n, ib);
}

void VkNvRenderer::swap_ctx() {
    std::swap(cmd_, spare_.cmd);
    std::swap(fence_, spare_.fence);
    std::swap(vtx_, spare_.vtx);
    std::swap(idx_, spare_.idx);
    std::swap(ubo_, spare_.ubo);
    std::swap(staging_, spare_.staging);
    std::swap(dpool_, spare_.dpool);
    std::swap(dsets_used_, spare_.dsets_used);
    std::swap(pending_, spare_.pending);
    std::swap(dcache_, spare_.dcache);
    last_set_ = VK_NULL_HANDLE;   // the previous draw's set belongs to the other context's pool
    std::swap(qpool_, spare_.qpool);
    std::swap(timed_, spare_.timed);
    std::swap(segs_, spare_.segs);
    // Three contexts: spare_ now holds the submit just made; the next one to record into is the older spare2_.
    if (contexts_ == 3) std::swap(spare_, spare2_);
    last_uoff_ = kNoOffset;   // the combiner state of the other context's ring is not in this one
    last_ffoff_ = last_vpprog_off_ = last_vpst_off_ = kNoOffset;
}

// Staging (MEM-7): a staging ring that grew for a burst of uploads goes back to its start size once its context's
// resets in a row over about 120 submits (60 with two contexts, 40 with three) used under a quarter of it. Called only
// while its context is idle.
// With NGB_PGRAPH_STAGING_KEEP=1 a ring never goes below the kept frame demand (staging_want_).
void VkNvRenderer::shrink_staging(Buffer& b) {
    const VkDeviceSize floor = std::max(kStaging, staging_keep_ ? staging_want_ : VkDeviceSize(0));
    if (b.size > floor && b.used < b.size / 4) {
        if (++b.low >= static_cast<std::uint32_t>(120 / contexts_)) {
            const VkDeviceSize n = std::max(floor, b.used * 2);
            Buffer nb;
            if (create_buffer(n, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &nb)) {
                destroy_buffer(b);
                b = nb;
                ++work_.staging_shrinks;
            } else {
                destroy_buffer(nb);
            }
        }
    } else {
        b.low = 0;
    }
}

void VkNvRenderer::reset_rings() {
    shrink_staging(staging_);
    // The context is idle: grow its rings to the demand another context saw (grow_ring's precondition holds). A failed
    // grow keeps the old ring (the overflow path then flushes as before). NGB_PGRAPH_RING_SIZING=0 turns it off.
    static const bool sizing = [] { const char* e = std::getenv("NGB_PGRAPH_RING_SIZING"); return !(e && e[0] == '0'); }();
    if (sizing) {
        if (vtx_want_ > vtx_.size) grow_ring(vtx_, vtx_want_, kVtxCap, kVtxUsage);
        if (idx_want_ > idx_.size) grow_ring(idx_, idx_want_, kIdxCap, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
        if (ubo_want_ > ubo_.size) grow_ring(ubo_, ubo_want_, kUboCap, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
    }
    if (staging_keep_ && staging_want_ > staging_.size)
        grow_ring(staging_, staging_want_, kStagingCap, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    last_uoff_ = kNoOffset;
    last_ffoff_ = last_vpprog_off_ = last_vpst_off_ = kNoOffset;
    vtx_.used = idx_.used = ubo_.used = staging_.used = 0;
    // rc6: the context's descriptor sets stay valid across its submits (they name its own rings, which only change in
    // grow_ring, and image views, purged when destroyed), so the cache is kept and the pool is reset only when three
    // quarters full. NGB_PGRAPH_DESC_PERSIST=0: reset every time, as before.
    if (!desc_persist() || dsets_used_ >= kMaxSets / 4 * 3) {
        dcache_.clear();
        last_set_ = VK_NULL_HANDLE;
        vk_.ResetDescriptorPool(dev_, dpool_, 0);
        dsets_used_ = 0;
    }
}

void VkNvRenderer::idle_ctx(Ctx& c) {
    collect_gpu_time(c.qpool, &c.timed, &c.segs);
    shrink_staging(c.staging);
    c.vtx.used = c.idx.used = c.ubo.used = c.staging.used = 0;
    if (!desc_persist() || c.dsets_used >= kMaxSets / 4 * 3) {
        vk_.ResetDescriptorPool(dev_, c.dpool, 0);
        c.dsets_used = 0;
        c.dcache.clear();
    }
}

void VkNvRenderer::purge_view(VkImageView v) {
    if (!v) return;
    for (DescCache* dc : {&dcache_, &spare_.dcache, &spare2_.dcache})
        for (auto it = dc->begin(); it != dc->end();) {
            const DescKey& k = it->first;
            if (k.view[0] == v || k.view[1] == v || k.view[2] == v || k.view[3] == v) it = dc->erase(it);
            else ++it;
        }
    if (bound_set_ != VK_NULL_HANDLE) bound_set_ = VK_NULL_HANDLE;   // never skip a bind on a stale handle
    last_set_ = VK_NULL_HANDLE;
}

// Submits the recording context without waiting for it, then makes the other context current. Only that context's
// previous submit is waited for (it is one submit older), so the CPU records the next batch while the GPU runs this one.
bool VkNvRenderer::flush() {
    if (recording_) {
        end_pass();
        if (qpool_) {
            vk_.CmdWriteTimestamp(cmd_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool_, 1);
            timed_ = true;
        }
        VkResult r = vk_.EndCommandBuffer(cmd_);
        recording_ = false;
        if (r != VK_SUCCESS) return fail("vkEndCommandBuffer", r);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd_;
        vk_.ResetFences(dev_, 1, &fence_);
        {
            ngb::prof::RenderScope phase(ngb::prof::kSubmit);
            r = queue_submit(si, fence_);
        }
        if (r != VK_SUCCESS) return fail("vkQueueSubmit", r);
        pending_ = true;
        ++submits_;
        ++work_.submits;
        swap_ctx();
    }
    if (pending_) {
        const auto t0 = std::chrono::steady_clock::now();
        ngb::prof::RenderScope wait_phase(ngb::prof::kRenderWait);
        const VkResult r = vk_.WaitForFences(dev_, 1, &fence_, VK_TRUE, fence_timeout_ns_);
        work_.ns_fence += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        work_.fence_wait_max_ms = std::max(
            work_.fence_wait_max_ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        if (r != VK_SUCCESS) return fail("vkWaitForFences", r == VK_TIMEOUT ? VK_ERROR_DEVICE_LOST : r);
        pending_ = false;
        // This context holds the oldest submit in flight: submits_ - 1 with two contexts, submits_ - 2 with three (one
        // queue: earlier submits are complete too).
        completed_ = std::max(completed_, submits_ - static_cast<std::uint64_t>(contexts_ - 1));
        collect_gpu_time(qpool_, &timed_, &segs_);
        reset_rings();
    }
    if (!spare_.pending && !spare2_.pending) completed_ = submits_;
    return true;
}

// Everything submitted so far is complete (before a readback or destroying an object the GPU may still use).
bool VkNvRenderer::wait_idle() {
    ngb::prof::RenderScope prof_phase(ngb::prof::kDrain);
    ++work_.idle_waits;
    const auto t0 = std::chrono::steady_clock::now();
    struct Clock {
        WorkCounters& w;
        std::chrono::steady_clock::time_point t0;
        ~Clock() {
            w.ns_idle += static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        }
    } clock{work_, t0};
    if (!flush()) return false;
    for (Ctx* c : {&spare_, &spare2_}) {   // oldest first
        if (!c->pending) continue;
        const VkResult r = vk_.WaitForFences(dev_, 1, &c->fence, VK_TRUE, fence_timeout_ns_);
        if (r != VK_SUCCESS) return fail("vkWaitForFences", r == VK_TIMEOUT ? VK_ERROR_DEVICE_LOST : r);
        c->pending = false;
        idle_ctx(*c);
    }
    completed_ = submits_;
    reap_graveyard();
    return true;
}

// Parks an image whose surface changed size: no drain, no destroy (the GPU may still use it; it is destroyed later by
// evict_targets, which drains first). Pixels owed to it from a present image are dropped: a taken-back image is cleared.
void VkNvRenderer::park(int kind, std::uint64_t sk, Img& im) {
    if (pass_ == &im || pass_z_ == &im) end_pass();
    im.fill_from = VK_NULL_HANDLE;
    im.ms_dirty = false;   // a taken-back twin is cleared: nothing of its old frame is resolved
    const std::uint64_t k = pkey(kind, sk, im.w, im.h);
    auto old = parked_.find(k);
    if (old != parked_.end()) {   // the same size parked twice (rare): the older one goes the drained way
        wait_idle();
        destroy_image(old->second);
        parked_.erase(old);
    }
    parked_.emplace(k, im);
    im = Img{};
    ++work_.targets_parked;
}

bool VkNvRenderer::unpark(int kind, std::uint64_t sk, int w, int h, VkFormat fmt, VkSampleCountFlagBits samples, bool need_sampled,
                          Img* out) {
    auto it = parked_.find(pkey(kind, sk, w, h));
    if (it == parked_.end()) return false;
    const Img& im = it->second;
    if (im.w != w || im.h != h || im.format != fmt || im.samples != samples || (need_sampled && !im.sampled)) return false;
    *out = im;
    parked_.erase(it);
    ++work_.targets_reused;
    return true;
}

VkNvRenderer::Img* VkNvRenderer::target(const NvSurface& s) {
    const std::uint64_t sk = skey(s.color_offset, s.w, s.h);
    auto it = targets_.find(sk);
    const int tw = scaled(s.w), th = scaled(s.h);
    if (it != targets_.end() && (it->second.w != tw || it->second.h != th)) {
        if (park_targets_) {
            park(0, sk, it->second);   // rc11: a scale change no longer drains the GPU per target
        } else {
            wait_idle();
            destroy_image(it->second);
        }
        targets_.erase(it);
        it = targets_.end();
    }
    if (it == targets_.end()) {
        Img im;
        if (!(park_targets_ && unpark(0, sk, tw, th, kFormat, VK_SAMPLE_COUNT_1_BIT, false, &im))) {
            if (!create_image(tw, th, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &im))
                return nullptr;
            ++work_.targets_created;
        }
        it = targets_.emplace(sk, im).first;
        if (!begin_cmd()) return nullptr;
        end_pass();  // no layout transitions inside a render pass
        gpu_mark(GpuSeg::ClearImage, &it->second);
        barrier(it->second, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
        const VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk_.CmdClearColorImage(cmd_, it->second.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
        barrier(it->second, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    // Ping-pong present: the pixels of the last flip are owed unless the caller clears the whole 1x surface next; a
    // depth/stencil clear (no_color_) only needs the target as the pass's colour attachment, which LOAD/STORE keeps.
    if (!no_color_ && !settle_target(it->second, whole_write_ && samples_ == VK_SAMPLE_COUNT_1_BIT)) return nullptr;
    it->second.last_use = flips_;
    return &it->second;
}

bool VkNvRenderer::settle_target(Img& t, bool whole) {
    if (!t.fill_from) return true;
    const VkImage from = t.fill_from;
    t.fill_from = VK_NULL_HANDLE;
    if (whole) {
        ++work_.present_fills_skipped;
        return true;
    }
    Img* src = nullptr;
    for (Img& p : present_)
        if (p.img == from) src = &p;
    // fill_targets_from() runs before a present image is reused or destroyed, so the source is always still there.
    if (!src || src->w != t.w || src->h != t.h) return true;
    if (!begin_cmd()) return false;
    end_pass();
    gpu_mark(GpuSeg::Copy, src);
    barrier2(*src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy cp{};
    cp.srcSubresource = cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.extent = {static_cast<std::uint32_t>(t.w), static_cast<std::uint32_t>(t.h), 1};
    vk_.CmdCopyImage(cmd_, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    barrier(t, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    ++work_.present_fills;
    return true;
}

bool VkNvRenderer::fill_targets_from(VkImage src) {
    if (!src) return true;
    for (auto& t : targets_)
        if (t.second.fill_from == src && !settle_target(t.second)) return false;
    return true;
}

VkRenderPass VkNvRenderer::render_pass_of(const PipeKey& k) {
    const VkSampleCountFlagBits psamples = static_cast<VkSampleCountFlagBits>(std::get<7>(k));
    const unsigned zfmt = std::get<6>(k);
    return zfmt ? render_pass_for(zeta_vk_format(zfmt), psamples) : render_pass_for(VK_FORMAT_UNDEFINED, psamples);
}

VkPipeline VkNvRenderer::pipeline(const PipeKey& k) {
    auto it = pipes_.find(k);
    if (it != pipes_.end()) return it->second;
    const VkRenderPass rp = render_pass_of(k);
    if (!rp) return VK_NULL_HANDLE;
    double took = 0;
    int hit = -1;
    VkPipeline p = build_pipeline(k, rp, nullptr, &took, &hit);
    work_.pipeline_ms += took;
    work_.pipeline_max_ms = std::max(work_.pipeline_max_ms, took);
    ++pstats_.sync_compiles;
    pstats_.sync_compile_ms += took;
    pstats_.sync_compile_max_ms = std::max(pstats_.sync_compile_max_ms, took);
    if (hit > 0) ++pstats_.cache_hits;
    else if (hit == 0) ++pstats_.cache_misses;
    if (!p) {
        fail("vkCreateGraphicsPipelines", VK_ERROR_INITIALIZATION_FAILED);
        return VK_NULL_HANDLE;
    }
    pipes_.emplace(k, p);
    return p;
}

VkPipeline VkNvRenderer::build_pipeline(const PipeKey& k, VkRenderPass rp, const std::int32_t* spec, double* took_ms,
                                        int* cache_hit) const {
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = vs_;
    st[0].pName = "main";
    // FF vertex shader (ADR 0028): specialised to the draw's variant; no vertex inputs (it reads the storage buffer).
    const std::uint32_t ffk = std::get<8>(k);
    const std::int32_t vspec[4] = {static_cast<std::int32_t>(ffk & 1), static_cast<std::int32_t>((ffk >> 1) & 7),
                                   static_cast<std::int32_t>((ffk >> 4) & 1), static_cast<std::int32_t>((ffk >> 5) & 1)};
    const VkSpecializationMapEntry sme[4] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}, {3, 12, 4}};
    VkSpecializationInfo si{4, sme, sizeof vspec, vspec};
    if (ffk == kVpVertexKey) {
        st[0].module = vpvs_;   // the VP uber shader: no specialisation
    } else if (ffk) {
        st[0].module = ffvs_;
        if (!(ffk & (1u << 30))) st[0].pSpecializationInfo = &si;   // bit 30: the unspecialised uber FF shader
    }
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = (std::get<5>(k) & kBumpKey) ? bumpfs_ : fs_;
    st[1].pName = "main";
    // Specialised combiner (ADR 0028 option 4): the stage configuration as specialisation constants.
    VkSpecializationMapEntry fme[gfx::kSpecConstants];
    for (std::uint32_t i = 0; i < gfx::kSpecConstants; ++i) fme[i] = {i, 4 * i, 4};
    VkSpecializationInfo fsi{static_cast<std::uint32_t>(gfx::kSpecConstants), fme, 4 * gfx::kSpecConstants, spec};
    if (spec) {
        st[1].module = specfs_;
        st[1].pSpecializationInfo = &fsi;
    }
    VkVertexInputBindingDescription vb{0, sizeof(NvVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[8];
    for (std::uint32_t i = 0; i < 7; ++i) va[i] = {i, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16 * i};
    va[7] = {7, 0, VK_FORMAT_R32_SFLOAT, 16 * 7};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    if (!ffk) {
        vi.vertexBindingDescriptionCount = 1;
        vi.pVertexBindingDescriptions = &vb;
        vi.vertexAttributeDescriptionCount = 8;
        vi.pVertexAttributeDescriptions = va;
    }
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    const std::uint64_t zk = std::get<5>(k);
    rs.cullMode = VK_CULL_MODE_NONE;
    if (zk & (1ull << 42))
        rs.cullMode = ((zk & (1ull << 43)) ? VK_CULL_MODE_FRONT_BIT : 0) | ((zk & (1ull << 44)) ? VK_CULL_MODE_BACK_BIT : 0);
    rs.frontFace = (zk & (1ull << 45)) ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    const VkSampleCountFlagBits psamples = static_cast<VkSampleCountFlagBits>(std::get<7>(k));
    ms.rasterizationSamples = psamples;
    VkPipelineColorBlendAttachmentState ba{};
    ba.blendEnable = std::get<0>(k) ? VK_TRUE : VK_FALSE;
    ba.srcColorBlendFactor = ba.srcAlphaBlendFactor = blend_factor(std::get<1>(k));
    ba.dstColorBlendFactor = ba.dstAlphaBlendFactor = blend_factor(std::get<2>(k));
    if (ba.srcAlphaBlendFactor == VK_BLEND_FACTOR_SRC_ALPHA_SATURATE) ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.colorBlendOp = ba.alphaBlendOp = blend_op(std::get<3>(k));
    const std::uint32_t m = std::get<4>(k);
    ba.colorWriteMask = ((m & 0x00010000u) ? VK_COLOR_COMPONENT_R_BIT : 0) | ((m & 0x00000100u) ? VK_COLOR_COMPONENT_G_BIT : 0) |
                        ((m & 0x00000001u) ? VK_COLOR_COMPONENT_B_BIT : 0) | ((m & 0x01000000u) ? VK_COLOR_COMPONENT_A_BIT : 0);
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    VkDynamicState dyn[16] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 3;   // viewport, scissor and the blend constants (NV097_SET_BLEND_COLOR, set per draw)
    if (zk & (1ull << 46)) {    // map shadows' polygon offset: depth bias set per draw
        rs.depthBiasEnable = VK_TRUE;
        dyn[ds.dynamicStateCount++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
    }
    if (dynstate_) {            // NGB_PGRAPH_DYNSTATE: set per draw, not in the pipeline (the key no longer carries them)
        for (VkDynamicState d : {VK_DYNAMIC_STATE_CULL_MODE_EXT, VK_DYNAMIC_STATE_FRONT_FACE_EXT,
                                 VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT,
                                 VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT,
                                 VK_DYNAMIC_STATE_STENCIL_OP_EXT, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                                 VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE})
            dyn[ds.dynamicStateCount++] = d;
    }
    ds.pDynamicStates = dyn;
    // Depth/stencil (the key packs NvDepthStencil, see draw_internal; VkCompareOp/VkStencilOp share its order).
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dss.depthTestEnable = (zk & 1) ? VK_TRUE : VK_FALSE;
    dss.depthWriteEnable = (zk & 2) ? VK_TRUE : VK_FALSE;
    dss.depthCompareOp = static_cast<VkCompareOp>((zk >> 2) & 7);
    dss.stencilTestEnable = (zk & (1ull << 5)) ? VK_TRUE : VK_FALSE;
    VkStencilOpState so{};
    so.compareOp = static_cast<VkCompareOp>((zk >> 6) & 7);
    so.reference = static_cast<std::uint32_t>((zk >> 9) & 0xFF);
    so.compareMask = static_cast<std::uint32_t>((zk >> 17) & 0xFF);
    so.writeMask = static_cast<std::uint32_t>((zk >> 25) & 0xFF);
    so.failOp = static_cast<VkStencilOp>((zk >> 33) & 7);
    so.depthFailOp = static_cast<VkStencilOp>((zk >> 36) & 7);
    so.passOp = static_cast<VkStencilOp>((zk >> 39) & 7);
    dss.front = dss.back = so;
    dss.minDepthBounds = 0.0f;
    dss.maxDepthBounds = 1.0f;
    const unsigned zfmt = std::get<6>(k);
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
    gi.renderPass = rp;
    if (zfmt) gi.pDepthStencilState = &dss;
    // Pipeline-cache hit or miss (VK_EXT_pipeline_creation_feedback, when the device has it).
    VkPipelineCreationFeedbackEXT fb{}, fbs[2]{};
    VkPipelineCreationFeedbackCreateInfoEXT fci{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO_EXT};
    fci.pPipelineCreationFeedback = &fb;
    fci.pipelineStageCreationFeedbackCount = 2;
    fci.pPipelineStageCreationFeedbacks = fbs;
    if (feedback_) gi.pNext = &fci;
    VkPipeline p = VK_NULL_HANDLE;
    const auto t0 = std::chrono::steady_clock::now();
    const VkResult r = vk_.CreateGraphicsPipelines(dev_, pcache_, 1, &gi, nullptr, &p);
    *took_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (r == VK_SUCCESS) {   // rc11 R3: the stages NVK compiles (module + specialisation data), PIPELINES stage_*
        auto stage_id = [](VkShaderModule mod, const VkSpecializationInfo* sp) {
            const std::uint64_t m = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(mod));
            return sp ? gfx::hash64_fast(sp->pData, sp->dataSize, m) : gfx::hash64_fast(&m, sizeof m);
        };
        stage_modules_.note(stage_id(st[0].module, st[0].pSpecializationInfo),
                            stage_id(st[1].module, st[1].pSpecializationInfo));
    }
    *cache_hit = -1;
    if (feedback_ && (fb.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT_EXT))
        *cache_hit = (fb.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT_EXT) ? 1 : 0;
    return r == VK_SUCCESS ? p : VK_NULL_HANDLE;
}

// ---- Specialised combiner pipelines: ids, the compile worker, the disk cache (ADR 0028 option 4) -----------------

std::size_t VkNvRenderer::SpecHash::operator()(const gfx::SpecConstants& k) const {
    return static_cast<std::size_t>(gfx::hash64_fast(k.data(), sizeof k));
}

std::uint32_t VkNvRenderer::spec_id_of(const gfx::SpecConstants& k) {
    auto it = spec_ids_.find(k);
    if (it == spec_ids_.end()) {
        spec_tab_.push_back(k);
        it = spec_ids_.emplace(k, static_cast<std::uint32_t>(spec_tab_.size())).first;
    }
    return it->second;
}

std::uint32_t VkNvRenderer::spec_id(const std::vector<std::uint32_t>& words) {
    if (spec_id_ && words == spec_words_) return spec_id_;   // consecutive draws usually share the combiner state
    gfx::SpecConstants k;
    gfx::pack_spec_constants(words, &k);
    spec_words_ = words;
    spec_id_ = spec_id_of(k);
    return spec_id_;
}

void VkNvRenderer::start_worker() {
    stop_worker();
    wstop_ = false;
    worker_ = std::thread([this] { worker_main(); });
    // rc11 P1: a second, urgent lane for the twins a draw needs now, so they never wait behind a background build in
    // flight (a console compile is 0.3-2.7 s; diag-004 hit the 400 ms draw-wait cap at scene entries with a warm cache).
    static const bool urgent = [] { const char* e = std::getenv("NGB_PGRAPH_URGENT_COMPILE"); return !(e && e[0] == '0'); }();
    if (urgent) uworker_ = std::thread([this] { worker_main(false, true); });
}

void VkNvRenderer::stop_worker() {
    if (!worker_.joinable()) return;
    {
        std::lock_guard<std::mutex> g(wmu_);
        wstop_ = true;
        wq_.clear();
        wq_uber_.clear();
        wq_pre_.clear();
        wq_early_.clear();
    }
    wcv_.notify_all();
    worker_.join();
    if (uworker_.joinable()) uworker_.join();
    for (std::thread& h : helpers_)
        if (h.joinable()) h.join();
    helpers_.clear();
    helpers_stop_ = false;
    drain_done();
}

bool VkNvRenderer::compile_delay_miss_only() {
    static const bool on = [] {
        const char* e = std::getenv("NGB_PGRAPH_COMPILE_DELAY_MS");
        const char* c = e ? std::strchr(e, ':') : nullptr;
        c = c ? std::strchr(c + 1, ':') : nullptr;
        return c && !std::strcmp(c + 1, "miss");
    }();
    return on;
}

double VkNvRenderer::compile_delay_ms(const PipeKey& k) {
    struct Model {
        double mean = 0, max = 0;
    };
    static const Model m = [] {
        Model r;
        const char* e = std::getenv("NGB_PGRAPH_COMPILE_DELAY_MS");
        if (!e) return r;
        r.mean = std::atof(e);
        const char* c = std::strchr(e, ':');
        r.max = c ? std::atof(c + 1) : -1;   // no max: a fixed delay (the rc8 form)
        return r;
    }();
    if (m.mean <= 0) return 0;
    if (m.max < 0) return m.mean;
    // Seed from every field of the key (splitmix64 steps).
    std::uint64_t h = 0x9E3779B97F4A7C15ull;
    std::apply([&](const auto&... f) {
        ((h = (h ^ static_cast<std::uint64_t>(f)) * 0xBF58476D1CE4E5B9ull, h ^= h >> 31), ...);
    }, k);
    h *= 0x94D049BB133111EBull;
    h ^= h >> 32;
    const double u = (static_cast<double>(h >> 11) + 0.5) * (1.0 / 9007199254740992.0);   // (0, 1)
    return std::min(m.max, -m.mean * std::log(u));
}

// Builds queued pipelines one at a time, off the render thread. The pipeline cache is internally synchronised; the
// render passes were created by the render thread before the request was queued.
void VkNvRenderer::worker_main(bool helper, bool urgent) {
    if (urgent) {
        if (compile_urgent_thread_start_hook) compile_urgent_thread_start_hook();
    } else if (!helper && compile_thread_start_hook) {
        compile_thread_start_hook();
    }
    for (;;) {
        SpecReq q;
        {
            std::unique_lock<std::mutex> g(wmu_);
            // The urgent lane takes only the twins a draw is asking for (wq_uber_), so it is free when a draw needs one:
            // a demand never queues behind a speculative build on it. Speculative twins (the prewarm queue's and the
            // early ones) are the background worker's first work after the demands, ahead of specialised pipelines,
            // except during the first-launch prewarm phase, whose screen must not wait for the early twins.
            auto pre_uber = [&] {
                for (auto it = wq_pre_.begin(); it != wq_pre_.end(); ++it)
                    if (it->uber) return it;
                return wq_pre_.end();
            };
            wcv_.wait(g, [&] {
                if (wstop_ || (helper && helpers_stop_)) return true;
                if (urgent) return !wq_uber_.empty() || (phase_w_ && (!wq_early_.empty() || pre_uber() != wq_pre_.end()));
                return !wq_uber_.empty() || !wq_.empty() || !wq_pre_.empty() || !wq_early_.empty() || (!helper && save_pending_);
            });
            if (wstop_ || (helper && helpers_stop_)) return;
            if (!helper && !urgent && save_pending_) {
                std::vector<std::vector<std::uint8_t>> r;
                std::vector<gfx::Key128> dn;
                r.swap(save_recipes_);
                dn.swap(save_done_);
                save_pending_ = false;
                ++wbusy_;
                g.unlock();
                write_cache(r, dn);
                g.lock();
                --wbusy_;
                widle_.notify_all();
                continue;
            }
            // On-demand compiles first: a draw is waiting on them; prewarm only fills the gaps. Among them the uber
            // twins go first: without its twin a draw is skipped (or waits), with it it only runs on the slower shader.
            // Urgent lane: draws' twins only. Others: draws' twins, speculative twins (prewarm queue, then early),
            // specialised on-demand, prewarm; during the prewarm phase the early twins go last instead. Twins before
            // the specialised pipelines in use: measured with the console compile model (500:2700 ms), the other order
            // cut uber draws by half but brought back the waits and skips (277 skipped draws against 4, 44 s of
            // stalled frames against 7 s), since every scene's twins then arrive as demands on one lane.
            // (During the phase no scene is drawn: the urgent lane helps with its twins and the early ones, as before.)
            const bool twins_first = (urgent ? phase_w_ : (!helper && !phase_w_)) && wq_uber_.empty();
            const auto pu = twins_first ? pre_uber() : wq_pre_.end();
            if (twins_first && pu != wq_pre_.end()) {
                q = *pu;
                wq_pre_.erase(pu);
            } else if (twins_first && !wq_early_.empty()) {
                q = wq_early_.front();
                wq_early_.pop_front();
            } else {
                std::deque<SpecReq>& src = (urgent || !wq_uber_.empty()) ? wq_uber_
                                           : !wq_.empty()                ? wq_
                                           : !wq_pre_.empty()            ? wq_pre_
                                                                         : wq_early_;
                q = src.front();
                src.pop_front();
            }
            ++wbusy_;
        }
        SpecDone d;
        d.key = q.key;
        d.prewarm = q.prewarm;
        d.uber = q.uber;
        ngb::prof::AuxScope aux(urgent ? ngb::prof::kAuxCompileUrgent : ngb::prof::kAuxCompile);
        d.pipe = build_pipeline(q.key, q.rp, q.uber ? nullptr : q.spec.data(), &d.ms, &d.hit);
        // Console proxy on the host (local A/B only): NGB_PGRAPH_COMPILE_DELAY_MS=n makes every worker build take n ms
        // more, as a ~200-300 ms A57 compile does (docs/perf/HITCHES.md 2.1). rc11: "mean:max" draws each build's delay
        // from an exponential with that mean, capped at max, seeded by the pipeline key (the same pipeline always gets
        // the same delay), shaped on the rc10 console logs (diag-003/004: about 0.5 s mean, tail to 2.7 s). Unset in the
        // game and in tests.
        // "mean:max:miss" delays only what a console with a warm cache would really compile: a build of a known recipe
        // (the prewarm list or an early twin) with a pipeline cache blob loaded, or a reported cache hit, is not delayed
        // (the console's second launch builds its ~300 known pipelines in about 50 ms).
        const bool model_hit = compile_delay_miss_only() && (d.hit > 0 || ((q.prewarm || q.early) && cache_blob_loaded_.load(std::memory_order_relaxed)));
        const double delay_ms = (model_hit ? 0.0 : compile_delay_ms(q.key)) + test_compile_delay_ms_.load(std::memory_order_relaxed);
        if (delay_ms > 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(static_cast<std::int64_t>(delay_ms * 1000.0)));
            d.ms += delay_ms;
        }
        if (urgent) {
            urgent_built_.fetch_add(1, std::memory_order_relaxed);
            urgent_us_.fetch_add(static_cast<std::uint64_t>(d.ms * 1000.0), std::memory_order_relaxed);
        }
        if (q.prewarm) {   // the prewarm phase's progress (read from the owning thread)
            pre_build_us_.fetch_add(static_cast<std::uint64_t>(d.ms * 1000.0), std::memory_order_relaxed);
            pre_built_.fetch_add(1, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> g(wmu_);
            wdone_.push_back(d);
            --wbusy_;
            wdone_any_.store(true, std::memory_order_release);
        }
        widle_.notify_all();
    }
}

void VkNvRenderer::request(const PipeKey& k, const gfx::SpecConstants& spec, bool prewarm) {
    if (!requested_.insert(k).second) {
        // Queued by the prewarm and now in use by a draw (which runs on the uber shader until this exists): moved to
        // the on-demand queue, once, instead of waiting for its turn in the prewarm order.
        if (!prewarm && worker_.joinable() && spec_demanded_.insert(k).second) {
            bool moved = false;
            {
                std::lock_guard<std::mutex> g(wmu_);
                for (auto it = wq_pre_.begin(); it != wq_pre_.end(); ++it) {
                    if (!it->uber && it->key == k) {
                        wq_.push_back(*it);
                        wq_pre_.erase(it);
                        moved = true;
                        break;
                    }
                }
            }
            if (moved) {
                ++pstats_.spec_promoted;
                wcv_.notify_all();
            }
        }
        return;
    }
    if (!prewarm) spec_demanded_.insert(k);
    SpecReq q;
    q.key = k;
    q.rp = render_pass_of(k);
    q.spec = spec;
    q.prewarm = prewarm;
    if (!q.rp) return;
    ++pstats_.spec_requested;
    if (!prewarm) ++pstats_.ondemand_compiles;
    if (cache_fs_) recipe_by_key_[k] = note_recipe(encode_req(k, spec), 0, nullptr);
    if (spec_mode_ == SpecPipelines::Sync || !worker_.joinable()) {
        SpecDone d;
        d.key = k;
        d.prewarm = prewarm;
        d.pipe = build_pipeline(k, q.rp, spec.data(), &d.ms, &d.hit);
        ++pstats_.sync_compiles;
        pstats_.sync_compile_ms += d.ms;
        pstats_.sync_compile_max_ms = std::max(pstats_.sync_compile_max_ms, d.ms);
        std::lock_guard<std::mutex> g(wmu_);
        wdone_.push_back(d);
        wdone_any_.store(true, std::memory_order_release);
        return;
    }
    {
        std::lock_guard<std::mutex> g(wmu_);
        (prewarm ? wq_pre_ : wq_).push_back(q);
        if (prewarm) pre_queued_.fetch_add(1, std::memory_order_relaxed);
    }
    wcv_.notify_all();   // all: a lane that will not take this job must not swallow the wake (rc11 urgent lane)
}

void VkNvRenderer::request_uber(const PipeKey& k, bool prewarm, bool early) {
    if (!async_uber_ || spec_mode_ != SpecPipelines::Async || !worker_.joinable()) return;
    if (!requested_.insert(k).second) {
        // Already queued as a speculative twin (prewarm or early): a draw asking for it now moves it to the front of
        // the demand queue, once (it is built next, on the urgent lane), instead of leaving it at its place in the FIFO.
        if (!prewarm && !early && pipes_.find(k) == pipes_.end() && demand_t_.find(k) == demand_t_.end()) promote_uber(k);
        return;
    }
    SpecReq q;
    q.key = k;
    q.rp = render_pass_of(k);
    q.prewarm = prewarm;
    q.uber = true;
    if (!q.rp) return;
    if (!prewarm && !early) demand_t_.emplace(k, std::chrono::steady_clock::now());
    {
        std::lock_guard<std::mutex> g(wmu_);
        if (early) {
            q.prewarm = false;   // not counted by the prewarm phase (its screen never waits for these)
            q.early = true;
            wq_early_.push_back(q);
        } else {
            (prewarm ? wq_pre_ : wq_uber_).push_back(q);
            if (prewarm) pre_queued_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // notify_all: notify_one could wake only a lane that will not take this job (the urgent lane ignores prewarm).
    wcv_.notify_all();
}

// Moves a queued speculative twin to the front of the demand queue. Returns false when it is not queued any more (in
// a build, or built). The demand's start time feeds demand_ms (request to built, read in drain_done).
bool VkNvRenderer::promote_uber(const PipeKey& k) {
    demand_t_.emplace(k, std::chrono::steady_clock::now());
    bool moved = false;
    {
        std::lock_guard<std::mutex> g(wmu_);
        for (auto it = wq_pre_.begin(); it != wq_pre_.end(); ++it) {
            if (it->uber && it->key == k) {
                wq_uber_.push_front(*it);
                wq_pre_.erase(it);
                moved = true;
                break;
            }
        }
        for (auto it = wq_early_.begin(); !moved && it != wq_early_.end(); ++it) {
            if (it->key == k) {
                wq_uber_.push_front(*it);
                wq_early_.erase(it);
                moved = true;
                break;
            }
        }
    }
    if (moved) {
        ++pstats_.uber_promoted;
        wcv_.notify_all();
    }
    return moved;
}

void VkNvRenderer::drain_done() {
    if (!wdone_any_.load(std::memory_order_acquire)) return;
    std::vector<SpecDone> done;
    {
        std::lock_guard<std::mutex> g(wmu_);
        done.swap(wdone_);
        wdone_any_.store(false, std::memory_order_relaxed);
    }
    for (const SpecDone& d : done) {
        if (d.uber) {
            const auto dt = demand_t_.find(d.key);
            if (dt != demand_t_.end() && dt->second != std::chrono::steady_clock::time_point{}) {
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - dt->second).count();
                ++pstats_.demand_twins;
                pstats_.demand_ms += ms;
                pstats_.demand_max_ms = std::max(pstats_.demand_max_ms, ms);
                dt->second = std::chrono::steady_clock::time_point{};   // kept: the key is never promoted again
            }
            if (!d.pipe) {
                uber_failed_.insert(d.key);
            } else if (!pipes_.emplace(d.key, d.pipe).second) {
                vk_.DestroyPipeline(dev_, d.pipe, nullptr);
            } else {
                if ((std::get<5>(d.key) & kBumpKey) && cache_fs_) {   // a bump twin's recipe is built (prewarmed.bin)
                    auto rk = recipe_by_key_.find(d.key);
                    if (rk != recipe_by_key_.end() && rk->second) done_keys_.insert(rk->second->key);
                }
                ++pstats_.uber_built;
                pstats_.uber_compile_ms += d.ms;
                if (d.hit > 0) ++pstats_.cache_hits;
                else if (d.hit == 0) ++pstats_.cache_misses;
            }
            continue;
        }
        if (d.prewarm && prewarm_inflight_ > 0) --prewarm_inflight_;
        if (!d.pipe) {
            ++pstats_.spec_failed;   // stays requested: the uber pipeline keeps drawing it
            continue;
        }
        if (!pipes_.emplace(d.key, d.pipe).second) {
            vk_.DestroyPipeline(dev_, d.pipe, nullptr);
            continue;
        }
        ++pstats_.spec_built;
        if (cache_fs_) {   // built on this driver: the next launch's prewarm phase skips it (prewarmed.bin)
            auto rk = recipe_by_key_.find(d.key);
            if (rk != recipe_by_key_.end() && rk->second) done_keys_.insert(rk->second->key);
        }
        if (d.prewarm) {
            ++pstats_.prewarmed;
            pstats_.prewarm_ms += d.ms;
        }
        pstats_.spec_compile_ms += d.ms;
        pstats_.spec_compile_max_ms = std::max(pstats_.spec_compile_max_ms, d.ms);
        if (d.hit > 0) ++pstats_.cache_hits;
        else if (d.hit == 0) ++pstats_.cache_misses;
    }
}

// A draw that must not be skipped (DrawWait) waits for its uber twin. A twin still in the prewarm queue moves to the
// front; the worker finishes the build in flight first (one pipeline: compiles are never cancelled).
bool VkNvRenderer::wait_uber(const PipeKey& k) {
    const double left = kDrawWaitFrameCapMs - frame_wait_ms_;
    if (left <= 0.0) {   // the frame's wait budget is spent: skip at once
        ++pstats_.draw_wait_timeouts;
        if (!frame_wait_capped_) {
            frame_wait_capped_ = true;
            ++pstats_.draw_wait_frame_caps;
        }
        return false;
    }
    ngb::prof::RenderScope prof_phase(ngb::prof::kPipeWait);
    const auto t0 = std::chrono::steady_clock::now();
    const auto cap = t0 + std::chrono::microseconds(static_cast<std::int64_t>(std::min(kDrawWaitCapMs, left) * 1000.0));
    if (demand_t_.find(k) == demand_t_.end()) promote_uber(k);
    wcv_.notify_all();
    bool built = false;
    for (;;) {
        drain_done();
        if (pipes_.count(k)) {
            built = true;
            break;
        }
        if (uber_failed_.count(k)) break;
        std::unique_lock<std::mutex> g(wmu_);
        if (!widle_.wait_until(g, cap, [&] { return wdone_any_.load(std::memory_order_acquire); })) break;
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    ++pstats_.draw_waits;
    if (!built && !uber_failed_.count(k)) ++pstats_.draw_wait_timeouts;
    pstats_.draw_wait_ms += ms;
    pstats_.draw_wait_max_ms = std::max(pstats_.draw_wait_max_ms, ms);
    frame_wait_ms_ += ms;
    pstats_.draw_wait_frame_max_ms = std::max(pstats_.draw_wait_frame_max_ms, frame_wait_ms_);
    return built;
}

void VkNvRenderer::wait_pipelines() {
    if (!prewarm_.done()) prewarm_recipes();   // "wait for everything" includes the rest of the prewarm
    {
        std::unique_lock<std::mutex> g(wmu_);
        widle_.wait(g, [&] {
            return wq_uber_.empty() && wq_.empty() && wq_pre_.empty() && wq_early_.empty() && wbusy_ == 0 && !save_pending_;
        });
    }
    drain_done();
}

VkNvRenderer::PipelineStats VkNvRenderer::pipeline_stats() const {
    PipelineStats s = pstats_;
    s.saves = saves_.load(std::memory_order_relaxed);
    s.urgent_built = urgent_built_.load(std::memory_order_relaxed);
    s.urgent_ms = static_cast<double>(urgent_us_.load(std::memory_order_relaxed)) / 1000.0;
    return s;
}

// Request record (recipes.bin): version, the pipeline key's fields, the specialisation constants.
std::vector<std::uint8_t> VkNvRenderer::encode_req(const PipeKey& k, const gfx::SpecConstants& spec) {
    std::vector<std::uint8_t> b;
    auto put = [&](std::uint64_t v, int n) {
        for (int i = 0; i < n; ++i) b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    };
    put(1, 4);
    put(std::get<0>(k) ? 1 : 0, 4);
    put(std::get<1>(k), 4);
    put(std::get<2>(k), 4);
    put(std::get<3>(k), 4);
    put(std::get<4>(k), 4);
    put(std::get<5>(k), 8);
    put(std::get<6>(k), 4);
    put(std::get<7>(k), 4);
    put(std::get<8>(k), 4);
    for (std::int32_t v : spec) put(static_cast<std::uint32_t>(v), 4);
    return b;
}

bool VkNvRenderer::decode_req(const std::vector<std::uint8_t>& b, PipeKey* k, gfx::SpecConstants* spec) {
    if (b.size() != 4 * 9 + 8 + 4 * gfx::kSpecConstants) return false;
    std::size_t at = 0;
    auto get = [&](int n) {
        std::uint64_t v = 0;
        for (int i = 0; i < n; ++i) v |= std::uint64_t(b[at + static_cast<std::size_t>(i)]) << (8 * i);
        at += static_cast<std::size_t>(n);
        return v;
    };
    if (get(4) != 1) return false;
    const bool blend = get(4) != 0;
    const auto sf = static_cast<std::uint32_t>(get(4)), df = static_cast<std::uint32_t>(get(4));
    const auto eq = static_cast<std::uint32_t>(get(4)), mask = static_cast<std::uint32_t>(get(4));
    const std::uint64_t zk = get(8);
    const auto zf = static_cast<unsigned>(get(4)), samples = static_cast<unsigned>(get(4));
    const auto ffk = static_cast<std::uint32_t>(get(4));
    for (auto& v : *spec) v = static_cast<std::int32_t>(static_cast<std::uint32_t>(get(4)));
    if (samples != 1 && samples != 2 && samples != 4) return false;
    if (zf > 2) return false;
    *k = PipeKey{blend, sf, df, eq, mask, zk, zf, samples, ffk, 0u};
    return true;
}

namespace {
constexpr std::size_t kReqBytes = 4 * 9 + 8 + 4 * gfx::kSpecConstants;
gfx::Key128 blob_key() { return gfx::key128("vk-pipeline-cache", 17); }
}  // namespace

bool VkNvRenderer::open_pipeline_cache(gfx::FileSystem& fs, const std::string& root) {
    if (!ok_) return false;
    VkPhysicalDeviceProperties props;
    vk_.GetPhysicalDeviceProperties(phys_, &props);
    gfx::DriverIdentity drv;
    drv.vendor_id = props.vendorID;
    drv.device_id = props.deviceID;
    drv.driver_version = props.driverVersion;
    std::memcpy(drv.pipeline_cache_uuid.data(), props.pipelineCacheUUID, VK_UUID_SIZE);
    // Epoch directory (RENDERER.md §7.2): our shaders' SPIR-V, the recipe format and the driver; any change starts an
    // empty directory and the older ones are pruned.
    gfx::CacheVersionInputs ver;
    ver.translator_version = "ngb-pgraph recipes 1";
    ver.backend_id = "vk";
    ver.driver = drv;
    {
        std::uint64_t h = gfx::hash64_fast(kPgraphVertSpv, sizeof kPgraphVertSpv);
        h = gfx::hash64_fast(kPgraphFfVertSpv, sizeof kPgraphFfVertSpv, h);
        h = gfx::hash64_fast(kPgraphVpVertSpv, sizeof kPgraphVpVertSpv, h);
        h = gfx::hash64_fast(kPgraphFragSpv, sizeof kPgraphFragSpv, h);
        h = gfx::hash64_fast(kPgraphSpecFragSpv, sizeof kPgraphSpecFragSpv, h);
        ver.uber_version = std::to_string(h);
    }
    const std::string epoch = gfx::cache_epoch(ver);
    const std::string dir = gfx::epoch_dir(root, epoch);
    cache_fs_ = &fs;
    cache_dir_ = dir;
    last_save_ = std::chrono::steady_clock::now();
    fs.make_dirs(dir);
    gfx::prune_old_epochs(fs, root, epoch);
    // L2: the VkPipelineCache blob, used only when its header names this driver (vendor, device, cache UUID).
    gfx::BlobCache l2(fs, gfx::join_path(dir, gfx::file_name_of(gfx::CacheKind::Pipelines)), gfx::CacheKind::Pipelines,
                      gfx::kCacheReadCap);
    l2.load();
    const std::vector<std::uint8_t>* blob = l2.peek(blob_key());
    if (blob && gfx::vk_pipeline_cache_header_matches(*blob, drv)) {
        VkPipelineCacheCreateInfo pci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        pci.initialDataSize = blob->size();
        pci.pInitialData = blob->data();
        VkPipelineCache c = VK_NULL_HANDLE;
        if (vk_.CreatePipelineCache(dev_, &pci, nullptr, &c) == VK_SUCCESS) {
            // Pipelines already built went into the old cache; nothing reads it after this point on this thread, and
            // the worker is idle (open_pipeline_cache runs before drawing).
            wait_pipelines();
            if (pcache_) vk_.DestroyPipelineCache(dev_, pcache_, nullptr);
            pcache_ = c;
            pstats_.cache_loaded_bytes = blob->size();
            cache_blob_loaded_.store(true, std::memory_order_relaxed);
        }
    }
    seed_status_ = seed_paths_.empty() ? "none" : pstats_.cache_loaded_bytes ? "skipped-own-cache" : "missing";
    for (const std::string& sp : seed_paths_) {
        if (pstats_.cache_loaded_bytes) break;
        VkPipelineCache c = VK_NULL_HANDLE;
        std::uint64_t n = 0;
        const char* st = try_pipeline_seed(fs, sp, drv, &c, &n);
        if (std::strcmp(st, "missing") != 0) seed_status_ = st;   // the first seed that exists decides
        if (!c) {
            if (std::strcmp(st, "missing") != 0) break;
            continue;
        }
        wait_pipelines();   // nothing is queued yet (the recipes are read below)
        if (pcache_) vk_.DestroyPipelineCache(dev_, pcache_, nullptr);
        pcache_ = c;
        pstats_.cache_loaded_bytes = n;
        cache_blob_loaded_.store(true, std::memory_order_relaxed);
        pstats_.cache_seeded = true;
    }
    // L3: recipes of the specialised pipelines earlier runs needed, in <root>/recipes.bin (driver- and build-independent,
    // see the header). A missing or corrupt file adds nothing (a damaged one is quarantined by BlobCache::load); a record
    // of the wrong size or with impossible values is skipped.
    recipes_path_ = gfx::join_path(root, gfx::file_name_of(gfx::CacheKind::Recipes));
    gfx::BlobCache l3(fs, recipes_path_, gfx::CacheKind::Recipes, gfx::kCacheReadCap);
    const gfx::LoadReport lr = l3.load();
    pstats_.recipes_status = gfx::to_string(lr.status);
    prewarm_ = gfx::PrewarmScheduler(prewarm_.limits());
    prewarm_started_ = false;
    prewarm_inflight_ = 0;
    merge_recipes(l3);
    {   // Older builds kept recipes.bin in the epoch directory: merge it once (it goes with the epoch when that is pruned).
        gfx::BlobCache old(fs, gfx::join_path(dir, gfx::file_name_of(gfx::CacheKind::Recipes)), gfx::CacheKind::Recipes,
                           gfx::kCacheReadCap);
        if (old.load().status == gfx::LoadReport::Status::Ok && merge_recipes(old) > 0 &&
            lr.status != gfx::LoadReport::Status::Ok)
            pstats_.recipes_status = "migrated";
    }
    {   // Recipes already built on this driver (the first-launch prewarm phase skips them).
        done_keys_.clear();
        gfx::BlobCache dk(fs, gfx::join_path(dir, "prewarmed.bin"), gfx::CacheKind::Recipes, gfx::kCacheReadCap);
        if (dk.load().status == gfx::LoadReport::Status::Ok)
            for (const gfx::Key128& k : dk.keys_lru_first()) done_keys_.insert(k);
    }
    if (spec_mode_ != SpecPipelines::Off) prewarm_tick();   // start now: the first batch is on the worker before frame 1
    return true;
}

// rc10.1: a VkPipelineCache blob shipped with a private package (a console's own pipelines.bin), tried by open_pipeline_cache
// only when no blob of this driver is on the card yet (a first launch). The header must name this driver (vendor, device,
// cache UUID) and the driver may still refuse it; either way nothing else changes (the prewarm compiles as without it).
const char* VkNvRenderer::try_pipeline_seed(gfx::FileSystem& fs, const std::string& path, const gfx::DriverIdentity& drv,
                                            VkPipelineCache* out, std::uint64_t* bytes) {
    if (fs.file_size(path) < 0) return "missing";
    gfx::BlobCache seed(fs, path, gfx::CacheKind::Pipelines, gfx::kCacheReadCap);
    if (seed.load().status != gfx::LoadReport::Status::Ok) return "rejected-file";
    const std::vector<std::uint8_t>* blob = seed.peek(blob_key());
    if (!blob) return "rejected-file";
    if (!gfx::vk_pipeline_cache_header_matches(*blob, drv)) return "rejected-driver";
    VkPipelineCacheCreateInfo pci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    pci.initialDataSize = blob->size();
    pci.pInitialData = blob->data();
    VkPipelineCache c = VK_NULL_HANDLE;
    if (vk_.CreatePipelineCache(dev_, &pci, nullptr, &c) != VK_SUCCESS || !c) return "rejected-by-driver";
    *out = c;
    *bytes = blob->size();
    return "accepted";
}

// Takes the records of a recipes store into recipes_ and the prewarm list; skips bad ones.
std::size_t VkNvRenderer::merge_recipes(gfx::BlobCache& store) {
    std::vector<gfx::PrewarmItem> items;
    for (const gfx::Key128& key : store.keys_lru_first()) {
        const auto* rec = store.peek(key);
        if (!rec) continue;
        std::vector<std::uint8_t> req;
        std::uint32_t uses = 0;
        PipeKey k;
        gfx::SpecConstants spec;
        if (!gfx::split_recipe_uses(*rec, kReqBytes, &req, &uses) || !decode_req(req, &k, &spec)) {
            ++pstats_.recipes_skipped;
            continue;
        }
        bool inserted = false;
        RecipeInfo* info = note_recipe(req, uses, &inserted);
        if (!inserted) continue;   // already known (a recipes file merged twice, or the shipped list and ours overlap)
        gfx::PrewarmItem it;
        it.bytes = std::move(req);
        it.uses = uses;
        it.order = info->order;
        items.push_back(std::move(it));
    }
    const std::size_t n = items.size();
    pstats_.recipes_loaded += n;
    request_twins(items);
    const std::size_t kept = prewarm_.add(std::move(items));
    pstats_.recipes_skipped += n - kept;
    return kept;
}

std::size_t VkNvRenderer::add_prewarm_recipes(gfx::FileSystem& fs, const std::string& path) {
    if (!ok_) return 0;
    if (fs.file_size(path) < 0) return 0;   // no list there (the shipped list is optional)
    gfx::BlobCache store(fs, path, gfx::CacheKind::Recipes, gfx::kCacheReadCap);
    const gfx::LoadReport lr = store.load();
    if (lr.status != gfx::LoadReport::Status::Ok) {
        ++pstats_.recipes_skipped;   // a bad recipe list is skipped as a whole
        return 0;
    }
    const std::size_t n = merge_recipes(store);
    if (spec_mode_ != SpecPipelines::Off) prewarm_tick();
    return n;
}

// rc11: the uber twin of every known recipe is queued as soon as the list is loaded, not when the prewarm schedule
// reaches the recipe (it releases a few per frame): twins are few (about 250 for the title) and the urgent compile lane
// builds them ahead of the specialised work, so a scene's first draws find their twin instead of waiting or being
// skipped. Frames are unchanged (the same pipelines, built earlier). NGB_PGRAPH_TWINS_EARLY=0: the rc10 drip.
void VkNvRenderer::request_twins(const std::vector<gfx::PrewarmItem>& items) {
    static const bool on = [] { const char* e = std::getenv("NGB_PGRAPH_TWINS_EARLY"); return !(e && e[0] == '0'); }();
    if (!on || !async_uber_ || spec_mode_ != SpecPipelines::Async) return;
    for (const gfx::PrewarmItem& it : items) {
        PipeKey k;
        gfx::SpecConstants spec;
        if (!decode_req(it.bytes, &k, &spec)) continue;
        if (dynstate_) std::get<5>(k) &= kDynKeep;
        std::get<7>(k) = it.samples ? static_cast<unsigned>(it.samples) : static_cast<unsigned>(samples_);
        std::get<9>(k) = 0;
        request_uber(k, true, true);
        ++pstats_.twins_early;
    }
}

void VkNvRenderer::release_prewarm(std::vector<gfx::PrewarmItem> items) {
    if (items.empty()) return;
    pstats_.prewarm_max_batch = std::max<std::uint64_t>(pstats_.prewarm_max_batch, items.size());
    for (const gfx::PrewarmItem& it : items) {
        PipeKey k;
        gfx::SpecConstants spec;
        if (!decode_req(it.bytes, &k, &spec)) continue;
        if (dynstate_) std::get<5>(k) &= kDynKeep;   // recipes name the full state; the key keeps only what the pipeline bakes
        // Portability (rc10): a recipe recorded elsewhere (the Mac harness's shipped list, another MSAA setting) names
        // the sample count it was drawn with; draws here go to targets with this renderer's count.
        std::get<7>(k) = it.samples ? static_cast<unsigned>(it.samples) : static_cast<unsigned>(samples_);
        if (std::get<5>(k) & kBumpKey) {
            // A bump twin (recorded by a bump draw): the uber shader's bump variant only, no specialised pipeline.
            std::get<9>(k) = 0;
            if (cache_fs_ && !recipe_by_key_.count(k)) recipe_by_key_[k] = note_recipe(encode_req(k, gfx::SpecConstants{}), 0, nullptr);
            // Its twin may be queued already (request_twins at load): counted either way.
            if (!requested_.count(k) && pipes_.find(k) == pipes_.end()) {
                request_uber(k, true);
                if (requested_.count(k)) ++pstats_.prewarm_released;
            }
            if (requested_.count(k) || pipes_.find(k) != pipes_.end()) ++pstats_.bump_prewarmed;
            continue;
        }
        std::get<9>(k) = spec_id_of(spec);
        const std::size_t before = pstats_.spec_requested;
        PipeKey uk = k;
        std::get<9>(uk) = 0;
        request_uber(uk, true);   // the first draw of every state goes through the uber twin: build it too
        request(k, spec, true);
        if (pstats_.spec_requested != before) {
            ++pstats_.prewarm_released;
            if (worker_.joinable() && spec_mode_ != SpecPipelines::Sync) ++prewarm_inflight_;
        }
    }
}

// One presented frame of the prewarm schedule (render thread, from snapshot()).
void VkNvRenderer::prewarm_tick() {
    if (!ok_) return;
    drain_done();
    // rc10.1: once the list is built at the MSAA in force (and no phase is showing), the other counts the presets use go on
    // the same background schedule, so switching preset in game finds its pipelines built (set_prewarm_also_samples).
    // Stable 30 (NvQuality::keep_other_msaa_warm): the same again whenever recipes were added since (a pipeline first
    // drawn in this session), so a later MSAA step compiles nothing; request() drops what is already built.
    const bool again = quality_.keep_other_msaa_warm && also_samples_.empty() && !also_keep_.empty() && recipes_.size() > other_recipes_;
    if (again) also_samples_ = also_keep_;
    if (prewarm_.done() && !phase_.active && !also_samples_.empty() && !recipes_.empty()) {
        std::vector<gfx::PrewarmItem> more;
        for (int n : also_samples_) {
            if (n == static_cast<int>(samples_) || !(ms_supported_ & static_cast<VkSampleCountFlags>(n))) continue;
            for (const auto& r : recipes_) {
                gfx::PrewarmItem it{r.first, r.second.uses, r.second.order};
                it.samples = static_cast<std::uint8_t>(n);
                more.push_back(std::move(it));
            }
        }
        also_keep_ = std::move(also_samples_);
        also_samples_.clear();
        other_recipes_ = recipes_.size();
        pstats_.prewarm_other_samples = more.size();
        if (!more.empty()) prewarm_.add(std::move(more));
    }
    if (!prewarm_.done()) {
        const auto now = std::chrono::steady_clock::now();
        if (!prewarm_started_) {
            prewarm_started_ = true;
            prewarm_t0_ = now;
        }
        const double elapsed = std::chrono::duration<double, std::milli>(now - prewarm_t0_).count();
        const double avg = pstats_.prewarmed ? pstats_.prewarm_ms / static_cast<double>(pstats_.prewarmed) : 0.0;
        release_prewarm(prewarm_.tick(avg, prewarm_inflight_, elapsed));
        pstats_.prewarm_timed_out = prewarm_.timed_out();
    }
    pstats_.prewarm_left = prewarm_.pending();
    pstats_.recipes_known = recipes_.size();
    pstats_.prewarm_other_ready = other_recipes_ > 0 && other_recipes_ == recipes_.size() && prewarm_.done() ? 1 : 0;
    if (pstats_.uber_draws != uber_at_tick_) ++pstats_.fallback_frames;
    uber_at_tick_ = pstats_.uber_draws;
    std::lock_guard<std::mutex> g(pub_mu_);
    pub_ = pstats_;
    pub_.saves = saves_.load(std::memory_order_relaxed);
    pub_.urgent_built = urgent_built_.load(std::memory_order_relaxed);
    pub_.urgent_ms = static_cast<double>(urgent_us_.load(std::memory_order_relaxed)) / 1000.0;
}

VkNvRenderer::PipelineStats VkNvRenderer::pipeline_stats_published() const {
    std::lock_guard<std::mutex> g(pub_mu_);
    return pub_;
}

void VkNvRenderer::note_use(const PipeKey& k) {
    if (last_use_ && last_use_copy_ == k) {
        if (last_use_->uses != UINT32_MAX) ++last_use_->uses;
        return;
    }
    auto it = recipe_by_key_.find(k);
    if (it == recipe_by_key_.end()) return;
    last_use_ = it->second;
    last_use_copy_ = k;
    if (last_use_->uses != UINT32_MAX) ++last_use_->uses;
}

// Everything still pending goes to the worker now (install-time prebuild, tests); returns the number queued.
std::size_t VkNvRenderer::prewarm_recipes() {
    if (!ok_ || spec_mode_ == SpecPipelines::Off) return 0;
    const std::uint64_t before = pstats_.prewarm_released;
    release_prewarm(prewarm_.release_all());
    return static_cast<std::size_t>(pstats_.prewarm_released - before);
}

VkNvRenderer::RecipeInfo* VkNvRenderer::note_recipe(const std::vector<std::uint8_t>& req, std::uint32_t uses, bool* inserted) {
    auto ins = recipes_.emplace(req, RecipeInfo{static_cast<std::uint32_t>(recipes_.size()), uses, gfx::Key128{}});
    if (ins.second) ins.first->second.key = gfx::key128(req.data(), req.size());
    if (inserted) *inserted = ins.second;
    return &ins.first->second;
}

std::size_t VkNvRenderer::begin_prewarm_phase(unsigned helpers, void (*helper_start)()) {
    phase_ = PrewarmPhase();
    if (!ok_ || spec_mode_ != SpecPipelines::Async || !worker_.joinable() || prewarm_.done()) return 0;
    drain_done();
    std::vector<gfx::PrewarmItem> all = prewarm_.release_all();
    std::vector<gfx::PrewarmItem> fresh;
    phase_later_.clear();
    for (gfx::PrewarmItem& it : all) {
        const std::vector<std::uint8_t> now = at_current_samples(it.bytes);   // built here at this count (prewarmed.bin)
        if (done_keys_.count(gfx::key128(now.data(), now.size()))) phase_later_.push_back(std::move(it));
        else fresh.push_back(std::move(it));
    }
    phase_.recipes_resumed = phase_later_.size();
    if (fresh.size() < phase_min_ || fresh.empty()) {   // nothing worth a screen: everything back to the background schedule
        for (gfx::PrewarmItem& it : fresh) phase_later_.push_back(std::move(it));
        prewarm_.add(std::move(phase_later_));
        phase_later_.clear();
        const std::uint64_t resumed = phase_.recipes_resumed;
        phase_ = PrewarmPhase();
        phase_.recipes_resumed = resumed;
        return 0;
    }
    phase_.recipes = fresh.size();
    phase_.active = true;
    phase_t0_ = std::chrono::steady_clock::now();
    phase_base_ = pre_built_.load(std::memory_order_acquire);
    phase_base_us_ = pre_build_us_.load(std::memory_order_relaxed);
    release_prewarm(std::move(fresh));
    phase_.total = pre_queued_.load(std::memory_order_relaxed) - phase_base_;   // includes builds released at open
    {
        std::lock_guard<std::mutex> g(wmu_);
        helpers_stop_ = false;
        phase_w_ = true;
    }
    wcv_.notify_all();
    for (unsigned i = 0; i < helpers; ++i)
        helpers_.emplace_back([this, helper_start] {
            if (helper_start) helper_start();
            worker_main(true);
        });
    phase_.threads = 1 + helpers;
    return static_cast<std::size_t>(phase_.recipes);
}

VkNvRenderer::PrewarmPhase VkNvRenderer::prewarm_phase() {
    if (!phase_.active) return phase_;
    drain_done();
    maybe_save();   // every 32 new pipelines or 15 s: a HOME close keeps what is built (resumable)
    const std::uint64_t built = pre_built_.load(std::memory_order_acquire) - phase_base_;
    phase_.done = std::min<std::uint64_t>(built, phase_.total);
    phase_.build_ms = static_cast<double>(pre_build_us_.load(std::memory_order_relaxed) - phase_base_us_) / 1000.0;
    phase_.elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - phase_t0_).count();
    const double left = static_cast<double>(phase_.total - phase_.done);
    phase_.eta_ms = phase_.done >= 4 ? phase_.elapsed_ms / static_cast<double>(phase_.done) * left
                                     : left * kPrewarmBuildMsEstimate / static_cast<double>(std::max(1u, phase_.threads));
    if (phase_.done >= phase_.total) {
        phase_.finished = true;
        phase_.eta_ms = 0;
    }
    return phase_;
}

void VkNvRenderer::end_prewarm_phase(bool skipped) {
    if (!phase_.active) return;
    prewarm_phase();
    phase_.active = false;
    phase_.skipped = skipped && !phase_.finished;
    phase_.ondemand_at_end = pstats_.ondemand_compiles;
    {
        std::lock_guard<std::mutex> g(wmu_);
        helpers_stop_ = true;   // they exit after the build in flight; joined at close
        phase_w_ = false;
    }
    wcv_.notify_all();
    if (!phase_later_.empty()) prewarm_.add(std::move(phase_later_));
    phase_later_.clear();
    if (cache_fs_ && worker_.joinable()) {   // save now (on the worker): what the phase built survives a HOME close
        built_at_save_ = pstats_.spec_built;
        last_save_ = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> g(wmu_);
            save_recipes_ = ordered_recipes();
            save_done_ = done_list();
            save_pending_ = true;
        }
        wcv_.notify_all();
    }
}

std::vector<std::vector<std::uint8_t>> VkNvRenderer::ordered_recipes() const {
    std::vector<std::pair<std::uint32_t, const std::pair<const std::vector<std::uint8_t>, RecipeInfo>*>> order;
    for (const auto& r : recipes_) order.emplace_back(r.second.order, &r);
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::vector<std::uint8_t>> out;
    out.reserve(order.size());
    for (const auto& o : order) out.push_back(gfx::recipe_with_uses(o.second->first, o.second->second.uses));
    return out;
}

// Writes pipelines.bin (the VkPipelineCache blob) and recipes.bin (first-seen order) atomically (BlobCache::flush).
// Touches only the pipeline cache (internally synchronised) and the files: the worker may call it. Returns the blob size
// (0 on failure).
std::uint64_t VkNvRenderer::write_cache(const std::vector<std::vector<std::uint8_t>>& recipes,
                                        const std::vector<gfx::Key128>& done) const {
    if (!cache_fs_ || !dev_ || !pcache_) return 0;
    // Nothing recorded this run (an exit before the first draw): leave the files as they are.
    if (recipes.empty() && done.empty()) return 0;
    std::size_t size = 0;
    if (vk_.GetPipelineCacheData(dev_, pcache_, &size, nullptr) != VK_SUCCESS || size == 0) return 0;
    std::vector<std::uint8_t> blob(size);
    if (vk_.GetPipelineCacheData(dev_, pcache_, &size, blob.data()) != VK_SUCCESS) return 0;
    blob.resize(size);
    gfx::BlobCache l2(*cache_fs_, gfx::join_path(cache_dir_, gfx::file_name_of(gfx::CacheKind::Pipelines)),
                      gfx::CacheKind::Pipelines, gfx::kCacheReadCap);
    l2.put(blob_key(), blob);
    bool ok = l2.flush();
    // Merge-only: the list on the card is read back first and only ever grows (a run that loaded fewer recipes, a list
    // written by another run in between, never shrinks it). Atomic: temp file, fsync, rename (BlobCache::flush).
    gfx::BlobCache l3(*cache_fs_, recipes_path_, gfx::CacheKind::Recipes, gfx::kCacheReadCap);
    l3.load();
    for (const auto& r : recipes) l3.put(gfx::key128(r.data(), kReqBytes), r);   // keyed by the request, not its count
    if (!recipes.empty()) ok = l3.flush() && ok;
    if (!done.empty()) {
        gfx::BlobCache dk(*cache_fs_, gfx::join_path(cache_dir_, "prewarmed.bin"), gfx::CacheKind::Recipes,
                          gfx::kCacheReadCap);
        dk.load();
        for (const gfx::Key128& k : done) dk.put(k, std::vector<std::uint8_t>(1, 1));
        ok = dk.flush() && ok;
    }
    if (ok) saves_.fetch_add(1, std::memory_order_relaxed);
    return ok ? size : 0;
}

bool VkNvRenderer::save_pipeline_cache() {
    if (!cache_fs_) return false;
    // An exit before anything was built or drawn (early relaunch, quit at the splash) leaves the files alone.
    if (pstats_.spec_built == 0 && pstats_.uber_built == 0 && pstats_.spec_draws == 0 && pstats_.uber_draws == 0) return false;
    const std::uint64_t n = write_cache(ordered_recipes(), done_list());
    if (n) pstats_.cache_saved_bytes = n;
    built_at_save_ = pstats_.spec_built;
    last_save_ = std::chrono::steady_clock::now();
    return n != 0;
}

void VkNvRenderer::maybe_save() {
    if (!cache_fs_ || !worker_.joinable() || pstats_.spec_built == built_at_save_) return;
    const auto now = std::chrono::steady_clock::now();
    if (pstats_.spec_built - built_at_save_ < 32 && now - last_save_ < std::chrono::seconds(15)) return;   // the founder may leave with HOME: lose at most 15 s of new recipes
    built_at_save_ = pstats_.spec_built;
    last_save_ = now;
    {
        std::lock_guard<std::mutex> g(wmu_);
        save_recipes_ = ordered_recipes();
        save_done_ = done_list();
        save_pending_ = true;
    }
    wcv_.notify_all();   // all: a lane that will not take this job must not swallow the wake (rc11 urgent lane)
}

VkSampler VkNvRenderer::sampler(const gfx::NvTexStage& st, int levels, int slot) {
    const int max_lod = st.mip ? levels - 1 : 0;
    // Anisotropic filtering (F2): the preset's level where the game asked for mipmapped linear minification (linear min
    // filter, nearest or linear between mip levels, several levels). Ninja Gaiden Black never uses trilinear (its
    // mipmapped textures are LINEAR_MIPMAP_NEAREST, min filter 4), so the trilinear-only rule never applied a preset.
    // UI, single-level and point-sampled textures keep the game's sampler (SETTINGS_GFX_MATRIX §2.2). Where the title set its own per-texture max (NvTexStage::max_aniso > 1, a linear min
    // filter) that is honoured as on the NV2A: at least that much, the preset may raise it (NGB_PGRAPH_ANISO_TITLE=0:
    // ignored, the earlier rule). Always capped by the device limit.
    int aniso = 1;
    if (aniso_ && st.min_linear) {
        int a = quality_.anisotropy > 1 && st.mip >= 1 && max_lod > 0 ? quality_.anisotropy : 1;
        if (aniso_title_ && st.max_aniso > 1) a = std::max(a, static_cast<int>(st.max_aniso));
        aniso = std::max(1, std::min(a, static_cast<int>(max_aniso_)));
    }
    const std::uint32_t key = (st.mag_linear ? 1u : 0u) | (st.min_linear ? 2u : 0u) | static_cast<std::uint32_t>(aniso) << 24 |
                              static_cast<std::uint32_t>(st.wrap_u) << 4 | static_cast<std::uint32_t>(st.wrap_v) << 8 |
                              static_cast<std::uint32_t>(st.mip) << 12 | static_cast<std::uint32_t>(max_lod) << 16;
    // rc11 P5: a texture stage usually keeps its sampler settings from draw to draw (samplers live until close()).
    const bool memo = slot >= 0 && slot < 4 && draw_cache();
    if (memo && smp_key_[slot] == key && smp_last_[slot]) {
        ++work_.smp_fast;
        return smp_last_[slot];
    }
    auto it = samplers_.find(key);
    if (it != samplers_.end()) {
        if (memo) {
            smp_key_[slot] = key;
            smp_last_[slot] = it->second;
        }
        return it->second;
    }
    auto mode = [](gfx::NvWrap w) {
        switch (w) {
        case gfx::NvWrap::Mirror: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case gfx::NvWrap::Clamp: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case gfx::NvWrap::Border: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    };
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = st.mag_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = st.min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = st.mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = mode(st.wrap_u);
    si.addressModeV = mode(st.wrap_v);
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    si.maxLod = static_cast<float>(max_lod);
    if (aniso > 1) {
        si.anisotropyEnable = VK_TRUE;
        si.maxAnisotropy = static_cast<float>(aniso);
    }
    {   // diag: each maxAnisotropy value once, the first time a sampler with it is made
        const unsigned bit = 1u << std::min(aniso, 16);
        if (!(aniso_logged_ & bit)) {
            aniso_logged_ |= bit;
            std::fprintf(stderr, "[pgraph] sampler maxAnisotropy=%d (preset %d, title %d, min_linear %d, mip %d, levels %d)\n", aniso,
                         quality_.anisotropy, static_cast<int>(st.max_aniso), st.min_linear ? 1 : 0, static_cast<int>(st.mip),
                         levels);
        }
    }
    VkSampler s = VK_NULL_HANDLE;
    if (vk_.CreateSampler(dev_, &si, nullptr, &s) != VK_SUCCESS) return VK_NULL_HANDLE;
    samplers_.emplace(key, s);
    if (memo) {
        smp_key_[slot] = key;
        smp_last_[slot] = s;
    }
    return s;
}

// A render target as a texture: resolved first when MSAA drew into its multisampled twin, then moved to
// SHADER_READ_ONLY outside any render pass (begin_pass() moves it back when the title draws into it again). Null if
// the surface was never drawn here.
VkNvRenderer::Img* VkNvRenderer::rt_source(const gfx::NvRtSource& rt) {
    auto it = targets_.find(skey(rt.color_offset, rt.surf_w, rt.surf_h));
    if (it == targets_.end()) return nullptr;
    NvSurface s;
    s.color_offset = rt.color_offset;
    s.w = rt.surf_w;
    s.h = rt.surf_h;
    if (!resolve(s)) return nullptr;
    Img& im = it->second;
    im.last_use = flips_;
    if (im.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        if (!begin_cmd()) return nullptr;
        end_pass();
        barrier(im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    ++rt_samples_;
    return &im;
}

// A zeta buffer as a shadow map: its depth aspect through a view of its own, moved to SHADER_READ_ONLY outside any
// render pass (begin_pass() moves it back when the title draws with it again).
VkNvRenderer::Img* VkNvRenderer::shadow_source(const gfx::NvShadowSource& zs) {
    if (!shadow_maps_.load(std::memory_order_relaxed)) return nullptr;
    auto it = zetas_.find(skey(zs.zeta_offset, zs.surf_w, zs.surf_h));
    if (it == zetas_.end()) return nullptr;
    Img& im = it->second;
    if (!im.sampled || im.samples != VK_SAMPLE_COUNT_1_BIT || pass_z_ == &im) return nullptr;
    if (!im.depth_view) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = im.img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = im.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        if (vk_.CreateImageView(dev_, &vi, nullptr, &im.depth_view) != VK_SUCCESS) {
            im.depth_view = VK_NULL_HANDLE;
            return nullptr;
        }
    }
    im.last_use = flips_;
    if (im.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        if (!begin_cmd()) return nullptr;
        end_pass();
        barrier(im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    ++shadow_samples_;
    return &im;
}

// Uploads every level of t into im through the staging ring, flushing or growing it as needed.
bool VkNvRenderer::upload_levels(Img& im, const gfx::NvTexture& t) {
    auto data = [&](int l) -> const std::vector<std::uint8_t>& {
        return t.bc ? t.blocks[static_cast<std::size_t>(l)] : t.level(l);
    };
    const auto t0 = std::chrono::steady_clock::now();
    VkDeviceSize bytes = 0;
    for (int l = 0; l < t.levels(); ++l) bytes += (data(l).size() + 15) & ~std::size_t(15);
    if (staging_.used + bytes > staging_.size) {
        ++work_.staging_flushes;
        // Kept staging (rc11 P3): remember this frame's upload demand so far (all its submits), up to kStagingKeep;
        // every context grows to it when idle (here right after the flush, the others in reset_rings()).
        if (staging_keep_)
            staging_want_ = std::max(staging_want_, std::min(kStagingKeep, std::max<VkDeviceSize>(staging_.used, frame_upload_bytes_) + bytes));
        if (!flush()) return false;
        if (bytes > staging_.size || staging_.used + bytes > staging_.size)
            if (!grow_ring(staging_, std::max(staging_.size * 2, bytes), kStagingCap, VK_BUFFER_USAGE_TRANSFER_SRC_BIT))
                return false;
        if (bytes > staging_.size) return false;
        if (staging_keep_ && staging_want_ > staging_.size)
            grow_ring(staging_, staging_want_, kStagingCap, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);   // fails: kept as is
    }
    if (!begin_cmd()) return false;
    end_pass();
    if (!gpu_seg() || gpu_seg()->kind != GpuSeg::Upload) gpu_mark(GpuSeg::Upload);   // back-to-back uploads: one segment
    barrier(im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    for (int l = 0; l < t.levels(); ++l) {
        const std::vector<std::uint8_t>& d = data(l);
        const VkDeviceSize off = staging_.used, n = d.size();
        std::memcpy(static_cast<std::uint8_t*>(staging_.map) + off, d.data(), static_cast<std::size_t>(n));
        staging_.used = (off + n + 15) & ~VkDeviceSize(15);
        VkBufferImageCopy cp{};
        cp.bufferOffset = off;
        cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, static_cast<std::uint32_t>(l), 0, 1};
        cp.imageExtent = {static_cast<std::uint32_t>(t.level_w(l)), static_cast<std::uint32_t>(t.level_h(l)), 1};
        vk_.CmdCopyBufferToImage(cmd_, staging_.buf, im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    }
    barrier(im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const auto ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    work_.ns_upload += ns;
    work_.upload_bytes += bytes;
    frame_upload_ns_ += ns;
    frame_upload_bytes_ += bytes;
    return true;
}

bool VkNvRenderer::prefetch_texture(const std::shared_ptr<const gfx::NvTexture>& tp) {
    if (!tp || !ok_ || tp->movie || textures_.count(tp->hash)) return false;
    if (upload_budget_ && frame_upload_bytes_ > 0) {
        std::uint64_t bytes = 0;
        for (int l = 0; l < tp->levels(); ++l)
            bytes += tp->bc ? tp->blocks[static_cast<std::size_t>(l)].size() : tp->level(l).size();
        if (frame_upload_bytes_ + bytes > upload_budget_) {   // a frame's first upload always goes (never starved)
            if (deferred_.size() >= kMaxDeferredUploads) deferred_.pop_front();
            deferred_.push_back(tp);
            ++work_.uploads_deferred;
            ++frame_deferred_;
            return false;
        }
    }
    return texture(tp) != nullptr;
}

// At a flip, budget on: one UPLOAD line for a frame over the budget or with deferred uploads; the frame's counts reset.
void VkNvRenderer::end_upload_frame() {
    if (upload_budget_ && frame_upload_bytes_ > upload_budget_ && frame_deferred_ == 0) ++work_.upload_over_frames;
    if (upload_budget_ && (frame_upload_bytes_ > upload_budget_ || frame_deferred_) && upload_lines_ < kMaxUploadLines) {
        ++upload_lines_;
        std::fprintf(stderr, "UPLOAD flip=%llu bytes=%llu deferred=%llu pending=%zu ms=%.3f budget_kb=%llu\n",
                     static_cast<unsigned long long>(flips_), static_cast<unsigned long long>(frame_upload_bytes_),
                     static_cast<unsigned long long>(frame_deferred_), deferred_.size(), frame_upload_ns_ / 1e6,
                     static_cast<unsigned long long>(upload_budget_ / 1024u));
    }
    frame_upload_bytes_ = frame_upload_ns_ = frame_deferred_ = 0;
}

// At a flip: prefetched textures that waited for budget, oldest first, under the new frame's budget.
void VkNvRenderer::drain_deferred() {
    while (!deferred_.empty()) {
        std::shared_ptr<const gfx::NvTexture> tp = std::move(deferred_.front());
        deferred_.pop_front();
        if (tp.use_count() == 1) continue;   // Kelvin dropped these texels: nothing will sample them
        const std::uint64_t before = work_.uploads_deferred;
        prefetch_texture(tp);
        if (work_.uploads_deferred != before) {   // over the budget again: back at the front, stop for this frame
            deferred_.pop_back();
            --work_.uploads_deferred;
            --frame_deferred_;
            deferred_.push_front(std::move(tp));
            break;
        }
    }
}

// Texture cache (MEM-7): one image per content hash, its device bytes counted against the budget. DXT stays BC1-3
// when the device samples it (a quarter of RGBA8, DXT1 an eighth).
VkNvRenderer::Img* VkNvRenderer::texture(const std::shared_ptr<const gfx::NvTexture>& tp) {
    PhaseTimer phase(work_.ns_tex);
    ngb::prof::RenderScope prof_phase(ngb::prof::kTexture);
    const gfx::NvTexture& t = *tp;
    if (t.movie) return movie_texture(t);
    auto it = textures_.find(t.hash);
    if (it != textures_.end()) {
        ++work_.tex_hits;   // cache hit (uploads are the misses)
        it->second.last_use = flips_;
        it->second.serial = submits_ + 1;   // the batch being recorded
        if (it->second.src.expired()) it->second.src = tp;   // same texels again (another address, or back): alive
        return &it->second;
    }
    if (t.bc && !(bc_ok_ && bc_allowed_)) return nullptr;   // Kelvin keeps blocks only when texture_bc() is true
    const int levels = t.levels();
    if (levels < 1) return nullptr;
    const VkFormat fmt = t.snorm ? VK_FORMAT_R8G8B8A8_SNORM
                         : t.bc == 1 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK
                         : t.bc == 2 ? VK_FORMAT_BC2_UNORM_BLOCK
                         : t.bc == 3 ? VK_FORMAT_BC3_UNORM_BLOCK
                                     : kFormat;
    Img im;
    if (!create_image(t.w, t.h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &im, fmt, levels))
        return nullptr;
    // Over the budget with this one: make room now (textures not used this or the previous frame), so the cap holds
    // inside a frame too, not only at flips.
    if (tex_bytes_ + im.alloc > tex_budget_) evict_textures(im.alloc);
    if (!upload_levels(im, t)) {
        retire(im);
        return nullptr;
    }
    im.last_use = flips_;
    im.serial = submits_ + 1;
    im.src = tp;
    if (t.bc) ++work_.tex_bc;
    ++work_.tex_uploads;
    if (evicted_hashes_.erase(t.hash)) ++work_.tex_reuploads;
    tex_bytes_ += im.alloc;
    work_.tex_peak_bytes = std::max(work_.tex_peak_bytes, tex_bytes_);
    return &textures_.emplace(t.hash, im).first->second;
}

// A movie frame (rc11): the stream's slot holding it, else the frame is uploaded into a slot the GPU no longer reads
// (the least recently used such one), else into a new image while the ring has room, else the oldest slot is retired
// (destroyed once its batches complete) and remade. No hash and no decode: the BGRA bytes are copied once into staging.
// The ring is 3 images (one being recorded, two on the GPU) and 4 with three command contexts (three on the GPU), so a
// steady 1-submit-per-frame movie always finds an idle slot and never makes an image after the first frames.
VkNvRenderer::MovieSlot* VkNvRenderer::movie_slot(const gfx::NvTexture& t) {
    if (t.levels() != 1 || t.rgba.size() != static_cast<std::size_t>(t.w) * t.h * 4) return nullptr;
    MovieStream& ms = movies_[t.movie];
    ms.last_use = flips_;
    const std::size_t ring = std::min<std::size_t>(kMovieSlots, static_cast<std::size_t>(std::max(2, contexts_ + 1)));
    MovieSlot* pick = nullptr;
    for (std::size_t k = 0; k < ring; ++k) {
        MovieSlot& sl = ms.slot[k];
        if (sl.im.img && sl.hash == t.hash) {
            ++work_.movie_hits;
            sl.im.last_use = flips_;
            sl.im.serial = submits_ + 1;
            return &sl;
        }
    }
    auto older = [](const MovieSlot* a, const MovieSlot& b) { return !a || b.im.serial < a->im.serial; };
    for (std::size_t k = 0; k < ring; ++k) {   // idle and the right size first
        MovieSlot& sl = ms.slot[k];
        if (sl.im.img && sl.im.serial <= completed_ && sl.im.w == t.w && sl.im.h == t.h && older(pick, sl)) pick = &sl;
    }
    for (std::size_t k = 0; !pick && k < ring; ++k)   // then an empty slot
        if (!ms.slot[k].im.img) pick = &ms.slot[k];
    if (!pick)   // then the oldest (retired below)
        for (std::size_t k = 0; k < ring; ++k)
            if (older(pick, ms.slot[k])) pick = &ms.slot[k];
    if (pick->im.img && (pick->im.serial > completed_ || pick->im.w != t.w || pick->im.h != t.h)) {
        movie_bytes_ -= std::min(movie_bytes_, static_cast<std::uint64_t>(pick->im.alloc));
        retire(pick->im);
    }
    if (!pick->im.img) {
        pick->hash = 0;
        pick->up_hash = 0;
        if (!create_image(t.w, t.h, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &pick->im,
                          VK_FORMAT_B8G8R8A8_UNORM, 1)) {
            pick->im = Img{};
            return nullptr;
        }
        ++work_.movie_images;
        movie_bytes_ += pick->im.alloc;
    }
    if (!upload_levels(pick->im, t)) {
        movie_bytes_ -= std::min(movie_bytes_, static_cast<std::uint64_t>(pick->im.alloc));
        retire(pick->im);
        pick->hash = 0;
        return nullptr;
    }
    pick->hash = t.hash;
    pick->im.last_use = flips_;
    pick->im.serial = submits_ + 1;
    ++work_.movie_uploads;
    return pick;
}

VkNvRenderer::Img* VkNvRenderer::movie_texture(const gfx::NvTexture& t) {
    MovieSlot* sl = movie_slot(t);
    if (!sl) return nullptr;
    if (Img* up = movie_fsr(*sl, t)) return up;
    return &sl->im;
}

bool VkNvRenderer::mfsr_fail(const char* step, VkResult r) {
    mfsr_error_ = std::string(step) + " failed (VkResult " + std::to_string(static_cast<int>(r)) + ")";
    mfsr_failed_ = true;
    std::fprintf(stderr, "[pgraph] movie upscaling off: %s\n", mfsr_error_.c_str());
    return false;
}

// The movie-upscaling objects, once: a linear clamp sampler (EASU gathers; RCAS uses texelFetch), one combined-image
// set layout, a 32-byte push range (the fsr_*.frag Pc block), one colour render pass (whole image written, left ready
// for sampling) and the EASU / RCAS full-screen-triangle pipelines. The shaders are the compositor's (#313).
bool VkNvRenderer::mfsr_open() {
    if (mfsr_rcas_) return true;
    if (mfsr_failed_) return false;
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkResult r = vk_.CreateSampler(dev_, &si, nullptr, &mfsr_smp_);
    if (r != VK_SUCCESS) return mfsr_fail("vkCreateSampler (movie fsr)", r);
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 1;
    dli.pBindings = &b;
    if ((r = vk_.CreateDescriptorSetLayout(dev_, &dli, nullptr, &mfsr_dsl_)) != VK_SUCCESS)
        return mfsr_fail("vkCreateDescriptorSetLayout (movie fsr)", r);
    VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &mfsr_dsl_;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    if ((r = vk_.CreatePipelineLayout(dev_, &pli, nullptr, &mfsr_pl_)) != VK_SUCCESS)
        return mfsr_fail("vkCreatePipelineLayout (movie fsr)", r);
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    const std::pair<const std::uint32_t*, std::size_t> code[3] = {{kFsrVertSpv, sizeof(kFsrVertSpv)},
                                                                   {kFsrEasuFragSpv, sizeof(kFsrEasuFragSpv)},
                                                                   {kFsrRcasFragSpv, sizeof(kFsrRcasFragSpv)}};
    VkShaderModule* mods[3] = {&mfsr_vs_, &mfsr_easu_fs_, &mfsr_rcas_fs_};
    for (int i = 0; i < 3; ++i) {
        smi.pCode = code[i].first;
        smi.codeSize = code[i].second;
        if ((r = vk_.CreateShaderModule(dev_, &smi, nullptr, mods[i])) != VK_SUCCESS)
            return mfsr_fail("vkCreateShaderModule (movie fsr)", r);
    }
    // Every pixel is written (contents discarded on load); the result is sampled next (EASU's by RCAS, RCAS's by the
    // title's draw). The first dependency orders the write after earlier reads of the same image (the shared
    // intermediate: the previous movie frame's RCAS).
    VkAttachmentDescription att{};
    att.format = VK_FORMAT_R8G8B8A8_UNORM;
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
    if ((r = vk_.CreateRenderPass(dev_, &rpi, nullptr, &mfsr_rp_)) != VK_SUCCESS)
        return mfsr_fail("vkCreateRenderPass (movie fsr)", r);
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = mfsr_vs_;
    st[0].pName = st[1].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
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
    gi.layout = mfsr_pl_;
    gi.renderPass = mfsr_rp_;
    st[1].module = mfsr_easu_fs_;
    if ((r = vk_.CreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gi, nullptr, &mfsr_easu_)) != VK_SUCCESS)
        return mfsr_fail("vkCreateGraphicsPipelines (movie easu)", r);
    st[1].module = mfsr_rcas_fs_;
    if ((r = vk_.CreateGraphicsPipelines(dev_, VK_NULL_HANDLE, 1, &gi, nullptr, &mfsr_rcas_)) != VK_SUCCESS)
        return mfsr_fail("vkCreateGraphicsPipelines (movie rcas)", r);
    return true;
}

void VkNvRenderer::mfsr_close() {
    destroy_image(mfsr_mid_);
    for (VkPipeline p : {mfsr_easu_, mfsr_rcas_})
        if (p) vk_.DestroyPipeline(dev_, p, nullptr);
    for (VkShaderModule m : {mfsr_vs_, mfsr_easu_fs_, mfsr_rcas_fs_})
        if (m) vk_.DestroyShaderModule(dev_, m, nullptr);
    if (mfsr_rp_) vk_.DestroyRenderPass(dev_, mfsr_rp_, nullptr);
    if (mfsr_pl_) vk_.DestroyPipelineLayout(dev_, mfsr_pl_, nullptr);
    if (mfsr_dsl_) vk_.DestroyDescriptorSetLayout(dev_, mfsr_dsl_, nullptr);
    if (mfsr_smp_) vk_.DestroySampler(dev_, mfsr_smp_, nullptr);
    mfsr_easu_ = mfsr_rcas_ = VK_NULL_HANDLE;
    mfsr_vs_ = mfsr_easu_fs_ = mfsr_rcas_fs_ = VK_NULL_HANDLE;
    mfsr_rp_ = VK_NULL_HANDLE;
    mfsr_pl_ = VK_NULL_HANDLE;
    mfsr_dsl_ = VK_NULL_HANDLE;
    mfsr_smp_ = VK_NULL_HANDLE;
}

bool VkNvRenderer::mfsr_fb(Img& im) {
    if (im.fb) return true;
    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    fi.renderPass = mfsr_rp_;
    fi.attachmentCount = 1;
    fi.pAttachments = &im.view;
    fi.width = static_cast<std::uint32_t>(im.w);
    fi.height = static_cast<std::uint32_t>(im.h);
    fi.layers = 1;
    const VkResult r = vk_.CreateFramebuffer(dev_, &fi, nullptr, &im.fb);
    return r == VK_SUCCESS || mfsr_fail("vkCreateFramebuffer (movie fsr)", r);
}

// Movie upscaling (settings v14 movie_upscaling, NvQuality::movie_fsr): the movie frame in `sl` upscaled with FSR1 to
// the size of the render target the title is drawing into (movie_out_w_ x movie_out_h_, its guest surface times the
// internal scale), when that is larger than the frame on one axis and smaller on none. The title's draw then samples
// this image instead: its texture coordinates are normalised by the frame's own size (unnormalized rectangles divide by
// NvTexture::w/h), so the same rectangle maps onto the larger image. Once per movie frame; later draws of the same frame
// reuse it. Null: sample the frame as uploaded (off, too small, no upscale, or the objects failed).
VkNvRenderer::Img* VkNvRenderer::movie_fsr(MovieSlot& sl, const gfx::NvTexture& t) {
    const int ow = movie_out_w_, oh = movie_out_h_;
    if (!quality_.movie_fsr || mfsr_failed_ || t.w < movie_min_w_ || t.h < movie_min_h_ || ow < t.w || oh < t.h ||
        (ow == t.w && oh == t.h))
        return nullptr;
    Img& up = sl.up;
    if (up.img && sl.up_hash == sl.hash && up.w == ow && up.h == oh) {
        ++work_.movie_fsr_hits;
        up.last_use = flips_;
        up.serial = submits_ + 1;
        return &up;
    }
    if (!mfsr_open()) return nullptr;
    auto drop = [&](Img& im) {
        if (im.img && im.alloc && &im != &mfsr_mid_) movie_bytes_ -= std::min(movie_bytes_, static_cast<std::uint64_t>(im.alloc));
        retire(im);
    };
    if (up.img && (up.serial > completed_ || up.w != ow || up.h != oh)) drop(up);   // still read by the GPU, or resized
    if (mfsr_mid_.img && (mfsr_mid_.w != ow || mfsr_mid_.h != oh)) drop(mfsr_mid_);
    const VkImageUsageFlags use = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!mfsr_mid_.img && (!create_image(ow, oh, use, &mfsr_mid_) || !mfsr_fb(mfsr_mid_))) {
        if (!mfsr_failed_) mfsr_fail("movie fsr intermediate image", VK_ERROR_OUT_OF_DEVICE_MEMORY);
        destroy_image(mfsr_mid_);
        return nullptr;
    }
    if (!up.img) {
        sl.up_hash = 0;
        if (!create_image(ow, oh, use, &up)) return nullptr;   // out of memory now: the frame as uploaded, try again later
        movie_bytes_ += up.alloc;
        if (!mfsr_fb(up)) {
            drop(up);
            return nullptr;
        }
    }
    VkDescriptorSetLayout layouts[2] = {mfsr_dsl_, mfsr_dsl_};
    VkDescriptorSet sets[2];
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = dpool_;   // this context's pool: reset only once its batches completed
    dai.descriptorSetCount = 2;
    dai.pSetLayouts = layouts;
    if (dsets_used_ + 2 > kMaxSets || vk_.AllocateDescriptorSets(dev_, &dai, sets) != VK_SUCCESS) return nullptr;
    dsets_used_ += 2;
    VkDescriptorImageInfo ii[2] = {{mfsr_smp_, sl.im.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                   {mfsr_smp_, mfsr_mid_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkWriteDescriptorSet w[2]{};
    for (int i = 0; i < 2; ++i) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = sets[i];
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[i].pImageInfo = &ii[i];
    }
    vk_.UpdateDescriptorSets(dev_, 2, w, 0, nullptr);
    if (!begin_cmd()) return nullptr;
    end_pass();
    gpu_mark(GpuSeg::MovieFsr, &up);
    struct {
        float size[4];
        std::int32_t origin[2];
        float sharp, pad;
    } pc{{static_cast<float>(t.w), static_cast<float>(t.h), static_cast<float>(ow), static_cast<float>(oh)}, {0, 0}, 0.25f, 0.0f};
    const VkViewport vp{0.0f, 0.0f, static_cast<float>(ow), static_cast<float>(oh), 0.0f, 1.0f};
    const VkRect2D sc{{0, 0}, {static_cast<std::uint32_t>(ow), static_cast<std::uint32_t>(oh)}};
    const std::pair<Img*, VkPipeline> passes[2] = {{&mfsr_mid_, mfsr_easu_}, {&up, mfsr_rcas_}};
    for (int i = 0; i < 2; ++i) {
        VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rb.renderPass = mfsr_rp_;
        rb.framebuffer = passes[i].first->fb;
        rb.renderArea = sc;
        vk_.CmdBeginRenderPass(cmd_, &rb, VK_SUBPASS_CONTENTS_INLINE);
        vk_.CmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, passes[i].second);
        vk_.CmdSetViewport(cmd_, 0, 1, &vp);
        vk_.CmdSetScissor(cmd_, 0, 1, &sc);
        vk_.CmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, mfsr_pl_, 0, 1, &sets[i], 0, nullptr);
        vk_.CmdPushConstants(cmd_, mfsr_pl_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
        vk_.CmdDraw(cmd_, 3, 1, 0, 0);
        vk_.CmdEndRenderPass(cmd_);
        passes[i].first->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        passes[i].first->serial = submits_ + 1;
        passes[i].first->last_use = flips_;
    }
    forget_binds(false);   // our pipeline, sets, viewport and scissor replaced the draws' bindings
    sl.up_hash = sl.hash;
    ++work_.movie_fsr;
    return &up;
}


// At a flip: streams not drawn for kMovieIdle flips give their images back (retired: freed once the GPU is done).
void VkNvRenderer::evict_movies(bool all) {
    for (auto it = movies_.begin(); it != movies_.end();) {
        if (all || it->second.last_use + kMovieIdle < flips_) {
            for (MovieSlot& sl : it->second.slot)
                for (Img* im : {&sl.im, &sl.up})
                    if (im->img) {
                        movie_bytes_ -= std::min(movie_bytes_, static_cast<std::uint64_t>(im->alloc));
                        retire(*im);
                    }
            it = movies_.erase(it);
        } else {
            ++it;
        }
    }
}

// Evicts textures not used in this or the previous frame until `need` more bytes fit under the budget; at a flip
// (need 0) also any unused for 1800 frames, and dead ones unused for 30 (so the cache holds about the live set, not
// the budget's worth of overwritten texels: rc9 fight, two 720x480 A8R8G8B8 images the guest rewrites every few
// frames were 99 % of the uploads and filled the 768 MiB cap). Dead entries go first (Kelvin replaced their decoded texture: the guest
// wrote new texels at that address, so these bytes come back only if the old texels do), then least recently used.
// Which entries stay never changes a frame: a texture evicted and drawn again is uploaded again from the same texels.
// An evicted image the GPU may still read (its last batch has not completed) is destroyed later (reap_graveyard), so
// eviction never waits for the GPU. NGB_PGRAPH_TEX_EVICT=lru restores plain LRU for same-binary A/Bs.
void VkNvRenderer::evict_textures(std::uint64_t need) {
    static const bool lru_only = [] {
        const char* e = std::getenv("NGB_PGRAPH_TEX_EVICT");
        return e && !std::strcmp(e, "lru");
    }();
    const std::uint64_t limit = need >= tex_budget_ ? 0 : tex_budget_ - need;
    struct Cand {
        bool live;   // sort key: dead entries first (always true for NGB_PGRAPH_TEX_EVICT=lru)
        std::uint64_t last_use, hash;
        bool dead;
        bool operator<(const Cand& o) const {
            return live != o.live ? !live : last_use != o.last_use ? last_use < o.last_use : hash < o.hash;
        }
    };
    // At a flip: idle long enough to go even under the budget.
    auto idle = [&](const Img& im, bool dead) {
        return need == 0 && (im.last_use + 1800 <= flips_ || (dead && !lru_only && im.last_use + 30 <= flips_));
    };
    std::vector<Cand> tc;
    for (const auto& t : textures_) {
        if (t.second.last_use + 2 > flips_) continue;
        const bool dead = t.second.src.expired();
        if (tex_bytes_ <= limit && !idle(t.second, dead)) continue;
        tc.push_back(Cand{lru_only || !dead, t.second.last_use, t.first, dead});
    }
    if (tc.empty()) return;
    std::sort(tc.begin(), tc.end());
    for (const auto& c : tc) {
        auto it = textures_.find(c.hash);
        if (it == textures_.end()) continue;
        if (tex_bytes_ <= limit && !idle(it->second, c.dead)) {
            if (need != 0) break;
            continue;
        }
        tex_bytes_ -= std::min(tex_bytes_, static_cast<std::uint64_t>(it->second.alloc));
        retire(it->second);
        textures_.erase(it);
        ++work_.textures_evicted;
        if (c.dead) ++work_.tex_evicted_dead;
        if (evicted_hashes_.size() < 65536) evicted_hashes_.insert(c.hash);
    }
}

// Destroys an image now if no batch that used it can still be running, else when that batch has completed.
void VkNvRenderer::retire(Img& im) {
    if (im.serial <= completed_) {
        destroy_image(im);
        return;
    }
    graveyard_.push_back(Dead{im, im.serial});
    graveyard_bytes_ += im.alloc;
    im = Img{};
}

void VkNvRenderer::reap_graveyard() {
    std::size_t keep = 0;
    for (std::size_t i = 0; i < graveyard_.size(); ++i) {
        if (graveyard_[i].serial <= completed_) {
            graveyard_bytes_ -= std::min(graveyard_bytes_, static_cast<std::uint64_t>(graveyard_[i].im.alloc));
            destroy_image(graveyard_[i].im);
        } else {
            graveyard_[keep++] = graveyard_[i];
        }
    }
    graveyard_.resize(keep);
}

void VkNvRenderer::clear(const NvSurface& s, const IRect& rect, const gfx::Vec4& c, unsigned channel_mask) {
    // A rectangle drawn with "out = v0" and the channel mask as colour write mask (exact for integer rectangles).
    const int x0 = std::max(0, rect.x0), y0 = std::max(0, rect.y0), x1 = std::min(s.w, rect.x1), y1 = std::min(s.h, rect.y1);
    if (x0 >= x1 || y0 >= y1 || s.w <= 0 || s.h <= 0) return;
    // rc8: a clear of the whole surface, all four channels, is a vkCmdClearAttachments in the pass (the same pixels and
    // values as the quad below: it covers the whole target, nothing is blended, depth is not touched; a fast clear on
    // the console's GPU). Anything partial keeps the quad, whose edges follow the rasteriser at fractional scales.
    if ((channel_mask & 0xF) == 0xF && x0 == 0 && y0 == 0 && x1 == s.w && y1 == s.h && clear_full_ && ok_) {
        if (!begin_cmd()) return;
        whole_write_ = true;   // ping-pong present: the owed pixels of the last flip are not copied back for this
        Img* tgt = draw_target(s);
        whole_write_ = false;
        if (!tgt) return;
        Img* zt = zeta(s);
        if (!begin_pass(tgt, zt)) return;
        VkClearAttachment ca{};
        ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ca.colorAttachment = 0;
        ca.clearValue.color.float32[0] = static_cast<float>(c.r);
        ca.clearValue.color.float32[1] = static_cast<float>(c.g);
        ca.clearValue.color.float32[2] = static_cast<float>(c.b);
        ca.clearValue.color.float32[3] = static_cast<float>(c.a);
        VkClearRect cr{};
        cr.rect = {{0, 0}, {static_cast<std::uint32_t>(tgt->w), static_cast<std::uint32_t>(tgt->h)}};
        cr.layerCount = 1;
        vk_.CmdClearAttachments(cmd_, 1, &ca, 1, &cr);
        ++work_.full_clears;
        if (GpuSegMeta* g = gpu_seg()) ++g->att_clears;
        return;
    }
    NvDrawState st;
    st.color_mask = mask_from_channels(channel_mask);
    gfx::FinalStage& f = st.combiner.fin;
    f.a = f.b = f.c = f.e = f.f = gfx::Input{};
    f.d = gfx::Input{gfx::Reg::V0, gfx::Map::UnsignedIdentity, gfx::Chan::Rgb};
    f.g = gfx::Input{gfx::Reg::V0, gfx::Map::UnsignedIdentity, gfx::Chan::Alpha};
    st.combiner.num_stages = 1;
    st.scissor = IRect{x0, y0, x1, y1};
    auto vtx = [&](int x, int y) {
        NvVertex v;
        v.pos[0] = 2.0f * x / s.w - 1.0f;
        v.pos[1] = 2.0f * y / s.h - 1.0f;
        v.pos[2] = 0.0f;
        v.pos[3] = 1.0f;
        v.v0[0] = static_cast<float>(c.r);
        v.v0[1] = static_cast<float>(c.g);
        v.v0[2] = static_cast<float>(c.b);
        v.v0[3] = static_cast<float>(c.a);
        return v;
    };
    const std::vector<NvVertex> q = {vtx(x0, y0), vtx(x1, y0), vtx(x1, y1), vtx(x0, y0), vtx(x1, y1), vtx(x0, y1)};
    draw_internal(s, st, q);
    if (GpuSegMeta* g = gpu_seg()) ++g->quad_clears;
}

void VkNvRenderer::draw(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& tris) {
    draw_internal(s, st, tris);
}

void VkNvRenderer::draw_indexed(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& verts,
                                const std::vector<std::uint32_t>& idx) {
    draw_internal(s, st, verts, &idx);
}

void VkNvRenderer::draw_ff(const NvSurface& s, const NvDrawState& st, const gfx::NvFfDraw& d) {
    if (d.idx || d.gen.count) draw_internal(s, st, no_verts_, d.idx, &d);
}

void VkNvRenderer::draw_vp(const NvSurface& s, const NvDrawState& st, const gfx::NvVpDraw& d) {
    if ((d.idx || d.gen.count) && d.program) draw_internal(s, st, no_verts_, d.idx, nullptr, &d);
}

namespace {
// The attribute streams of a GPU fixed-function draw, merged where they overlap (interleaved vertex buffers): each
// range is copied into the vertex ring once.
struct FfRange {
    std::uintptr_t lo = 0, hi = 0;
};
int ff_ranges(const std::array<gfx::NvFfAttr, 16>& attr, FfRange* r /* 16 */, int* of /* 16: range per attribute */) {
    int order[16], n = 0;
    for (int i = 0; i < 16; ++i)
        if (attr[static_cast<std::size_t>(i)].count && attr[static_cast<std::size_t>(i)].data) order[n++] = i;
    std::sort(order, order + n, [&](int a, int b) {
        return reinterpret_cast<std::uintptr_t>(attr[static_cast<std::size_t>(a)].data) <
               reinterpret_cast<std::uintptr_t>(attr[static_cast<std::size_t>(b)].data);
    });
    int nr = 0;
    for (int k = 0; k < n; ++k) {
        const gfx::NvFfAttr& a = attr[static_cast<std::size_t>(order[k])];
        const std::uintptr_t lo = reinterpret_cast<std::uintptr_t>(a.data), hi = lo + a.bytes;
        if (nr && lo <= r[nr - 1].hi + 256) {
            r[nr - 1].hi = std::max(r[nr - 1].hi, hi);
        } else {
            r[nr].lo = lo;
            r[nr].hi = hi;
            ++nr;
        }
        of[order[k]] = nr - 1;
    }
    return nr;
}
}  // namespace

void VkNvRenderer::draw_internal(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& tris,
                                 const std::vector<std::uint32_t>* idx, const gfx::NvFfDraw* ff, const gfx::NvVpDraw* vp) {
    PhaseTimer phase(work_.ns_draw);
    // Raw guest attributes (FF or VP shader) instead of pre-transformed vertices.
    const std::array<gfx::NvFfAttr, 16>* raw = ff ? &ff->attr : vp ? &vp->attr : nullptr;
    // Raw draws without a list: Kelvin's index description, written straight into the index ring below (no list, no
    // copy). A sequential triangle list (vertex k = position k) needs no indices at all: a plain draw names the same
    // vertices in the same order (gl_VertexIndex = firstVertex 0 + k, as index k with vertexOffset 0).
    const gfx::NvIndexGen* gen = raw && !idx ? (ff ? &ff->gen : &vp->gen) : nullptr;
    const std::size_t icount = idx ? idx->size() : gen ? gen->count : 0;
    // Upload ring (rc9): the attribute bytes, and the triangle list when ring_idx is set, are already in upload_ at the
    // offsets the producer chose (the same packing ff_ranges gives): nothing is copied, the draw names them there.
    const gfx::NvRingRef* rref = raw && upload_.buf ? (ff ? &ff->ring : &vp->ring) : nullptr;
    const bool in_ring = rref && rref->in_ring;
    const std::uint32_t* ring_idx = in_ring && gen ? rref->ring_idx : nullptr;
    const bool seq = gen && !ring_idx && !gen->gidx && gen->prim == gfx::vtx::kTriangles;
    if (!ok_ || (raw ? icount == 0 : tris.empty()) || s.w <= 0 || s.h <= 0 || (idx && idx->empty())) return;
    movie_out_w_ = scaled(s.w);   // movie upscaling (movie_fsr): the size this draw's movie frame is upscaled to
    movie_out_h_ = scaled(s.h);
    FfRange ranges[16];
    int range_of[16] = {};
    int nranges = 0;
    // Pre-transformed draws address the ring in whole vertices (firstVertex); FF draws leave it at any byte.
    VkDeviceSize vbytes = tris.size() * sizeof(NvVertex) + sizeof(NvVertex);
    if (raw) {
        nranges = ff_ranges(*raw, ranges, range_of);
        vbytes = 8;   // slack: the shader's unaligned reads touch the word after an attribute
        for (int i = 0; i < nranges; ++i) vbytes += (ranges[i].hi - ranges[i].lo) + 8;
        if (in_ring) vbytes = 0;   // nothing goes into the context's vertex ring
    }
    const VkDeviceSize ibytes = seq || ring_idx ? 0 : icount * sizeof(std::uint32_t);
    const VkDeviceSize ubytes = kUberBytes + ubo_align_ + (ff ? kFfStateBytes + kFfDrawBytes + 2 * ubo_align_ : 0) +
                                (vp ? kVpProgSlice + kVpStateBytes + kFfDrawBytes + 3 * ubo_align_ : 0);
    const bool vfull = vtx_.used + vbytes > vtx_.size, ifull = idx_.used + ibytes > idx_.size;
    const bool ufull = ubo_.used + ubytes > ubo_.size;
    if (vfull || ifull || ufull || dsets_used_ >= kMaxSets) {
        ++work_.ring_flushes;
        // Demand of this frame in one context (the fill so far plus this draw), for reset_rings() of either context.
        if (vfull) vtx_want_ = std::max(vtx_want_, vtx_.used + vbytes + sizeof(NvVertex));
        if (ifull) idx_want_ = std::max(idx_want_, idx_.used + ibytes);
        if (ufull) ubo_want_ = std::max(ubo_want_, ubo_.used + ubytes);
        if (!flush()) return;
        // The current context is idle now: a ring that filled up within a frame doubles (up to its cap).
        if (vfull && !grow_ring(vtx_, std::max(vtx_.size * 2, vbytes), kVtxCap, kVtxUsage)) return;
        if (ifull && !grow_ring(idx_, std::max(idx_.size * 2, ibytes), kIdxCap, VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) return;
        if (ufull && !grow_ring(ubo_, std::max(ubo_.size * 2, ubytes), kUboCap, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)) return;
        if (vbytes > vtx_.size || ibytes > idx_.size) return;   // over the cap: dropped
    }
    // Texture cache cap (crude; a real cache evicts by age, RENDERER.md §8). Trimmed here, before this draw looks up
    // its stages, so no Img* taken for an earlier stage of the same draw is destroyed under it.
    if (textures_.size() + 4 > kMaxTextures) {
        if (!wait_idle()) return;
        for (auto& x : textures_) destroy_image(x.second);
        textures_.clear();
        tex_bytes_ = 0;
    }
    if (!begin_cmd()) return;
    Img* tgt = draw_target(s);
    if (!tgt) return;
    Img* zt = zeta(s);
    // Textures first (uploads end the render pass).
    Img* tex[4] = {&dummy_, &dummy_, &dummy_, &dummy_};
    // 4 x texture info, then alpha test (x = func, 7 = always; y = reference 0-255), then per stage the share of its
    // render target a render-to-texture stage covers (x, y pairs).
    bool bump_draw = false;   // a BumpEnv / BumpEnvLum stage: the bump twin of the uber shader draws it
    float info[kInfoFloats] = {};   // [28..31]: the title's own mip LOD bias per stage (SET_TEXTURE_FILTER), in levels
    info[16] = st.alpha.enable ? static_cast<float>(st.alpha.func & 7) : 7.0f;
    info[17] = static_cast<float>(st.alpha.ref);
    // z = bit i set when stage i samples a texture that has mip levels to choose from (the only stages the texture-detail
    // bias applies to: HUD, fonts and render targets have one level), w = the bias in mip levels.
    int mip_stages = 0;
    info[19] = quality_.lod_bias;
    for (int i = 0; i < 4; ++i) {
        const gfx::NvTexStage& ts = st.stages[static_cast<std::size_t>(i)];
        const bool bump_stage = (ts.mode == gfx::NvTexMode::BumpEnv || ts.mode == gfx::NvTexMode::BumpEnvLum) && i > 0;
        bump_draw = bump_draw || bump_stage;
        // A bump stage is a project2d lookup for ngb_sample; the bump twin (pgraph_bump.glsl) offsets its coordinates.
        info[4 * i] = bump_stage ? 1.0f : static_cast<float>(static_cast<int>(ts.mode));
        info[4 * i + 1] = info[4 * i + 2] = 1.0f;
        info[4 * i + 3] = 0.0f;  // 1 = texture bound
        const bool sampled = ts.mode == gfx::NvTexMode::Project2D || bump_stage;
        if (sampled && ts.rt.valid()) {
            // Render to texture: sample the target itself, at the internal resolution. Normalised coordinates span the
            // texture (tex_w of the surface's surf_w pixels); unnormalised ones are texels of the surface.
            // The texture may cover only part of the surface: its wrap mode applies to its own region, so the
            // shader wraps or clamps in texture space and then scales into the region (the sampler clamps).
            if (Img* im = rt_source(ts.rt)) {
                tex[i] = im;
                auto wrap_bits = [](gfx::NvWrap w, int shift) {
                    return w == gfx::NvWrap::Wrap ? 1 << shift : w == gfx::NvWrap::Mirror ? 4 << shift : 0;
                };
                const int flags = (ts.rt.opaque ? 1 : 0) | wrap_bits(ts.wrap_u, 1) | wrap_bits(ts.wrap_v, 2);
                info[4 * i + 3] = 100.0f + static_cast<float>(flags);
                info[4 * i + 1] = ts.unnormalized ? 1.0f / ts.rt.tex_w : 1.0f;
                info[4 * i + 2] = ts.unnormalized ? 1.0f / ts.rt.tex_h : 1.0f;
                info[20 + 2 * i] = static_cast<float>(ts.rt.tex_w) / ts.rt.surf_w;
                info[21 + 2 * i] = static_cast<float>(ts.rt.tex_h) / ts.rt.surf_h;
            }
        } else if (ts.mode == gfx::NvTexMode::Shadow) {
            // Shadow map (NGB_PGRAPH_SHADOWS=map): w = 200 + compare function + 8 when filtered (2x2 PCF), yz and the
            // region as for a render target, bias = 1 / the depth divisor of the pass that drew the map. Without the
            // zeta image (w stays 0) the shader reads the stage lit.
            if (Img* im = ts.zs.valid() ? shadow_source(ts.zs) : nullptr) {
                tex[i] = im;
                // Shadows Low (NvQuality::shadow_pcf false): one compare instead of the 2x2 PCF (rc10.1 shadow cost).
                // rc11b: NGB_PGRAPH_SHADOW_PCF_BUDGET sheds the PCF for a frame after one with many shadow-map draws.
                shadow_pcf_budget_.draw();
                const bool pcf = ts.mag_linear && quality_.shadow_pcf && shadow_pcf_budget_.pcf();
                info[4 * i + 3] = 200.0f + static_cast<float>((ts.zs.func & 7) | (pcf ? 8 : 0));
                info[4 * i + 1] = ts.unnormalized ? 1.0f / ts.zs.tex_w : 1.0f;
                info[4 * i + 2] = ts.unnormalized ? 1.0f / ts.zs.tex_h : 1.0f;
                info[20 + 2 * i] = static_cast<float>(ts.zs.tex_w) / ts.zs.surf_w;
                info[21 + 2 * i] = static_cast<float>(ts.zs.tex_h) / ts.zs.surf_h;
                info[28 + i] = 1.0f / ts.zs.zdiv;
            }
        } else if (sampled && ts.tex) {
            if (Img* im = texture(ts.tex)) {
                tex[i] = im;
                info[4 * i + 3] = 1.0f;
                if (ts.mip != 0 && im->levels > 1) {
                    mip_stages |= 1 << i;
                    info[28 + i] = ts.lod_bias;
                }
                if (ts.unnormalized) {
                    info[4 * i + 1] = 1.0f / ts.tex->w;
                    info[4 * i + 2] = 1.0f / ts.tex->h;
                }
            }
        }
    }
    info[18] = static_cast<float>(mip_stages);
    std::uint64_t zk = 0;
    if (st.raster.cull)
        zk |= 1ull << 42 | (st.raster.cull_front ? 1ull << 43 : 0) | (st.raster.cull_back ? 1ull << 44 : 0);
    if (st.raster.front_ccw) zk |= 1ull << 45;
    if (st.raster.poly_offset && zt) zk |= 1ull << 46;   // depth bias (dynamic), map shadows only
    if (zt) {
        const gfx::NvDepthStencil& z = st.zs;
        if (z.depth_test) zk |= 1u | (z.depth_write ? 2u : 0u) | static_cast<std::uint64_t>(z.depth_func & 7) << 2;
        if (z.stencil_test && s.has_stencil())
            zk |= 1ull << 5 | static_cast<std::uint64_t>(z.stencil_func & 7) << 6 |
                  static_cast<std::uint64_t>(z.stencil_ref) << 9 | static_cast<std::uint64_t>(z.stencil_read_mask) << 17 |
                  static_cast<std::uint64_t>(z.stencil_write_mask) << 25 | static_cast<std::uint64_t>(z.op_fail & 7) << 33 |
                  static_cast<std::uint64_t>(z.op_zfail & 7) << 36 | static_cast<std::uint64_t>(z.op_zpass & 7) << 39;
    }
    if (dynstate_) raw_zk_.insert(zk);
    PipeKey key{st.blend.enable, st.blend.sfactor, st.blend.dfactor, st.blend.equation, st.color_mask,
                (dynstate_ ? (zk & kDynKeep) : zk) | (bump_draw ? kBumpKey : 0),
                zt ? s.zeta_format : 0u, static_cast<unsigned>(tgt->samples),
                vp ? kVpVertexKey : ff ? (ff_specialise_ ? ff->variant.key() : 3u << 30) : 0u, 0u};
    if (bump_draw && spec_mode_ != SpecPipelines::Off) {
        // The bump twin is a recipe of its own (the key with kBumpKey, no specialisation constants): recorded so the
        // next launch's prewarm builds it before the first bump draw. While it is still compiling (async), the draw
        // goes through the ordinary pipelines for this state with the stage as project2d (no offset) instead of
        // being skipped or waited for.
        drain_done();
        if (cache_fs_ && !recipe_by_key_.count(key)) recipe_by_key_[key] = note_recipe(encode_req(key, gfx::SpecConstants{}), 0, nullptr);
        if (cache_fs_) note_use(key);
        if (async_uber_ && spec_mode_ == SpecPipelines::Async && worker_.joinable() && !uber_failed_.count(key) &&
            pipes_.find(key) == pipes_.end()) {
            request_uber(key, false);
            drain_done();
            if (pipes_.find(key) == pipes_.end()) {
                bump_draw = false;
                std::get<5>(key) &= ~kBumpKey;
                ++pstats_.bump_fallback_draws;
            }
        }
    }
    // Combiner: the specialised pipeline for this state when it is built, else the uber pipeline (UBO interpreter)
    // while the worker compiles it (ADR 0028 option 4).
    PhaseTimer pipe_phase(work_.ns_pipe);
    const bool same_comb = st.combiner_gen != 0 && st.combiner_gen == packed_gen_ && st.fog_color.r == packed_fog_.r &&
                           st.fog_color.g == packed_fog_.g && st.fog_color.b == packed_fog_.b && st.fog_color.a == packed_fog_.a;
    if (!same_comb) {
        gfx::pack_uber_state(st.combiner, st.fog_color, &packed_words_);
        packed_gen_ = st.combiner_gen;
        packed_fog_ = st.fog_color;
        ++packed_serial_;
    }
    if (bump_draw) {
        // The combiner words, then the bump-env block. Never the previous draw's UBO slice (it may be a short one).
        bump_words_.assign(packed_words_.begin(), packed_words_.end());
        bump_words_.resize(gfx::kUberWords + kBumpWords, 0u);
        for (int i = 1; i < 4; ++i) {
            const gfx::NvTexStage& ts = st.stages[static_cast<std::size_t>(i)];
            if (ts.mode != gfx::NvTexMode::BumpEnv && ts.mode != gfx::NvTexMode::BumpEnvLum) continue;
            const std::size_t o = gfx::kUberWords + static_cast<std::size_t>(8 * (i - 1));
            std::memcpy(&bump_words_[o], ts.bump.mat, 16);
            const float lum[4] = {ts.bump.scale, ts.bump.offset, static_cast<float>(ts.bump.input),
                                  (ts.mode == gfx::NvTexMode::BumpEnvLum ? 2.0f : 1.0f) + (ts.bump.src_signed ? 0.0f : 4.0f)};
            std::memcpy(&bump_words_[o + 4], lum, 16);
        }
        last_uoff_ = kNoOffset;
    }
    const std::vector<std::uint32_t>& words = bump_draw ? bump_words_ : packed_words_;
    const bool dcache_on = draw_cache();
    VkPipeline pipe = VK_NULL_HANDLE;
    PipeKey sk = key;
    if (spec_mode_ != SpecPipelines::Off && !bump_draw) {
        drain_done();
        // rc6: the specialisation id follows the packed words; while they are the ones it was computed for (same
        // serial) the word compare inside spec_id() is skipped, and a draw with the previous draw's key reuses its
        // pipeline without a map lookup (pipelines are never destroyed before close()).
        if (!(dcache_on && spec_serial_ == packed_serial_ && spec_id_)) {
            spec_id(words);
            spec_serial_ = packed_serial_;
        }
        std::get<9>(sk) = spec_id_;
        auto it = pipes_.end();
        if (dcache_on && last_pipe_ && sk == last_sk_) {
            pipe = last_pipe_;
        } else {
            it = pipes_.find(sk);
        }
        if (!pipe && it == pipes_.end()) {
            if (async_uber_ && pipes_.find(key) == pipes_.end()) request_uber(key, false);   // ahead of the specialised build
            request(sk, spec_tab_[std::get<9>(sk) - 1], false);
            drain_done();   // Sync: built just now
            it = pipes_.find(sk);
        }
        if (!pipe && it != pipes_.end()) {
            pipe = it->second;
            last_sk_ = sk;
            last_pipe_ = pipe;
        }
    }
    if (cache_fs_ && spec_mode_ != SpecPipelines::Off && !bump_draw) note_use(sk);
    const bool spec_pipe = pipe != VK_NULL_HANDLE;
    if (pipe) ++pstats_.spec_draws;
    else ++pstats_.uber_draws;
    if (!pipe) {
        if (async_uber_ && spec_mode_ == SpecPipelines::Async && worker_.joinable() && !uber_failed_.count(key)) {
            // Never compile on this thread (it holds the device lock the presenter's snapshot needs): the uber twin is
            // built on the worker too, and a draw whose twin is not ready yet is skipped for a frame or two.
            auto u = pipes_.find(key);
            if (u == pipes_.end()) {
                request_uber(key, false);
                drain_done();
                u = pipes_.find(key);
            }
            // A 2D draw (depth test off: full-screen quads, fades, loading screens, HUD) or, with All, any draw waits
            // for the twin instead of vanishing for a frame (DrawWait).
            if (u == pipes_.end() && (draw_wait_ == DrawWait::All || (draw_wait_ == DrawWait::Critical && !(zk & 1u)))) {
                if (wait_uber(key)) u = pipes_.find(key);
            }
            if (u == pipes_.end()) {
                ++pstats_.skipped_draws;
                return;
            }
            pipe = u->second;
        } else {
            pipe = pipeline(key);
        }
    }
    if (!pipe) return;
    pipe_phase.stop();
    // Scissor first: an empty one draws nothing, so nothing is written into the rings for it.
    IRect sc = st.scissor;
    if (sc.w() <= 0 || sc.h() <= 0) {
        sc = IRect{0, 0, tgt->w, tgt->h};
    } else if (tgt->w != s.w || tgt->h != s.h) {
        // Guest pixels to target pixels, edge by edge (adjacent rectangles stay adjacent; RENDERER.md §9).
        const double sx = static_cast<double>(tgt->w) / s.w, sy = static_cast<double>(tgt->h) / s.h;
        sc = IRect{static_cast<int>(std::lround(sc.x0 * sx)), static_cast<int>(std::lround(sc.y0 * sy)),
                   static_cast<int>(std::lround(sc.x1 * sx)), static_cast<int>(std::lround(sc.y1 * sy))};
    }
    sc.x0 = std::max(0, sc.x0);
    sc.y0 = std::max(0, sc.y0);
    sc.x1 = std::min(tgt->w, sc.x1);
    sc.y1 = std::min(tgt->h, sc.y1);
    if (sc.x1 <= sc.x0 || sc.y1 <= sc.y0) return;
    // Descriptor set: one per distinct (views, samplers) per submit context; the combiner state is a dynamic offset.
    DescKey dk;
    for (int i = 0; i < 4; ++i) {
        const gfx::NvTexStage& sst = st.stages[static_cast<std::size_t>(i)];
        dk.view[i] = tex[i]->view;
        if (sst.mode == gfx::NvTexMode::Shadow && tex[i] != &dummy_) {   // depth aspect, texels fetched by the shader
            dk.view[i] = tex[i]->depth_view;
            gfx::NvTexStage c;
            c.wrap_u = c.wrap_v = gfx::NvWrap::Clamp;
            dk.smp[i] = sampler(c, 1, i);
        } else if (sst.rt.valid() && tex[i] != &dummy_) {   // render target: the shader wraps within the region
            gfx::NvTexStage c = sst;
            c.wrap_u = c.wrap_v = gfx::NvWrap::Clamp;
            dk.smp[i] = sampler(c, 1, i);
        } else {
            dk.smp[i] = sampler(sst, tex[i] != &dummy_ && sst.tex ? tex[i]->levels : 1, i);
        }
    }
    dk.vbuf = in_ring ? upload_.buf : vtx_.buf;
    VkDescriptorSet set = VK_NULL_HANDLE;
    PhaseTimer desc_phase(work_.ns_desc);
    auto ds = dcache_.end();
    if (dcache_on && last_set_ && dk == last_dk_) {   // rc11 P5: the previous draw's set (same views and samplers)
        set = last_set_;
        ++dset_hits_;
        ++work_.desc_fast;
    } else if ((ds = dcache_.find(dk)) != dcache_.end()) {
        set = ds->second;
        ++dset_hits_;
    } else {
        VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        dai.descriptorPool = dpool_;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &dsl_;
        if (vk_.AllocateDescriptorSets(dev_, &dai, &set) != VK_SUCCESS) return;
        ++dsets_used_;
        VkDescriptorBufferInfo ubi{ubo_.buf, 0, kUberBytes};
        VkDescriptorBufferInfo vbi{dk.vbuf, 0, VK_WHOLE_SIZE}, dbi{ubo_.buf, 0, kFfDrawBytes}, sbi{ubo_.buf, 0, kFfStateBytes};
        VkDescriptorBufferInfo pbi{ubo_.buf, 0, kVpStateBytes};
        VkDescriptorImageInfo ii[4];
        VkWriteDescriptorSet w[9]{};
        w[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[0].dstSet = set;
        w[0].dstBinding = 0;
        w[0].descriptorCount = 1;
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        w[0].pBufferInfo = &ubi;
        for (int i = 0; i < 4; ++i) {
            ii[i] = VkDescriptorImageInfo{dk.smp[i], dk.view[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            w[i + 1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i + 1].dstSet = set;
            w[i + 1].dstBinding = static_cast<std::uint32_t>(i + 1);
            w[i + 1].descriptorCount = 1;
            w[i + 1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            w[i + 1].pImageInfo = &ii[i];
        }
        const VkDescriptorBufferInfo* bi[4] = {&vbi, &dbi, &sbi, &pbi};
        for (int i = 5; i < 9; ++i) {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstSet = set;
            w[i].dstBinding = static_cast<std::uint32_t>(i);
            w[i].descriptorCount = 1;
            w[i].descriptorType = i == 5 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            w[i].pBufferInfo = bi[i - 5];
        }
        vk_.UpdateDescriptorSets(dev_, 9, w, 0, nullptr);
        dcache_.emplace(dk, set);
    }
    last_dk_ = dk;
    last_set_ = set;
    desc_phase.stop();
    // Combiner state (packed above): written once per distinct state per context (consecutive draws usually share it).
    VkDeviceSize uoff;
    if (last_uoff_ != kNoOffset &&
        ((dcache_on && last_words_serial_ == packed_serial_) || words == last_words_)) {
        uoff = last_uoff_;
        last_words_serial_ = packed_serial_;
    } else {
        uoff = (ubo_.used + ubo_align_ - 1) / ubo_align_ * ubo_align_;
        std::memcpy(static_cast<std::uint8_t*>(ubo_.map) + uoff, words.data(), std::min(kUberBytes, words.size() * 4));
        ubo_.used = uoff + kUberBytes;
        last_words_ = words;
        last_words_serial_ = packed_serial_;
        last_uoff_ = uoff;
    }
    // Fixed-function draw: the FF state block (written once per distinct state per context), the attribute ranges
    // (each at the same address alignment as in guest memory, so aligned attributes stay aligned) and their layout.
    // Vertex-program draw (ADR 0028 amendment 4): the program block (once per distinct program per context, keyed by
    // its hash) and the state block (once per distinct header and constants, keyed by the constant generation).
    std::uint32_t ff_off[3] = {0, 0, 0};   // dynamic offsets of bindings 6, 7 and 8
    VkDeviceSize voff = vtx_.used;
    auto ubo_slice = [&](const void* src, std::size_t bytes, std::size_t reserve) {
        const VkDeviceSize at = (ubo_.used + ubo_align_ - 1) / ubo_align_ * ubo_align_;
        std::memcpy(static_cast<std::uint8_t*>(ubo_.map) + at, src, bytes);
        ubo_.used = at + reserve;
        return at;
    };
    if (ff) {
        if (last_ffoff_ == kNoOffset || std::memcmp(last_ff_.data(), ff->state.data(), kFfStateBytes) != 0) {
            last_ffoff_ = ubo_slice(ff->state.data(), kFfStateBytes, kFfStateBytes);
            last_ff_ = ff->state;
            ++work_.ff_state_writes;
        }
        ff_off[1] = static_cast<std::uint32_t>(last_ffoff_);
    }
    if (vp) {
        const bool same_prog = last_vpprog_off_ != kNoOffset &&
                               (vp->program_hash ? vp->program_hash == last_vp_hash_
                                                 : std::memcmp(last_vp_prog_.data(), vp->program, kVpProgBytes) == 0);
        if (!same_prog) {
            last_vpprog_off_ = ubo_slice(vp->program, kVpProgBytes, kVpProgSlice);
            std::memcpy(last_vp_prog_.data(), vp->program, kVpProgBytes);
            last_vp_hash_ = vp->program_hash;
            ++work_.vp_prog_writes;
        }
        const bool same_state =
            last_vpst_off_ != kNoOffset &&
            (vp->const_gen ? vp->const_gen == last_vp_gen_ &&
                                 std::memcmp(last_vp_state_.data(), vp->state.data(), kVpHeaderBytes) == 0
                           : std::memcmp(last_vp_state_.data(), vp->state.data(), kVpStateBytes) == 0);
        if (!same_state) {
            last_vpst_off_ = ubo_slice(vp->state.data(), kVpStateBytes, kVpStateBytes);
            last_vp_state_ = vp->state;
            last_vp_gen_ = vp->const_gen;
            ++work_.vp_state_writes;
        }
        ff_off[1] = static_cast<std::uint32_t>(last_vpprog_off_);
        ff_off[2] = static_cast<std::uint32_t>(last_vpst_off_);
    }
    VkDeviceSize ring_bytes = 0;   // bytes the draw reads from the upload ring (counted as vertex bytes)
    if (raw) {
        VkDeviceSize rbase[16];
        const std::uintptr_t ubase = reinterpret_cast<std::uintptr_t>(upload_.map);
        for (int i = 0; i < nranges; ++i) {
            const VkDeviceSize len = ranges[i].hi - ranges[i].lo;
            if (in_ring) {   // in place, where the producer put it
                rbase[i] = ranges[i].lo - ubase;
                ring_bytes += len;
                continue;
            }
            const VkDeviceSize at = (vtx_.used + 3) / 4 * 4 + (ranges[i].lo & 3);
            std::memcpy(static_cast<std::uint8_t*>(vtx_.map) + at, reinterpret_cast<const void*>(ranges[i].lo), len);
            rbase[i] = at;
            vtx_.used = at + len;
        }
        if (!in_ring) vtx_.used += 8;
        if (ring_idx) ring_bytes += icount * sizeof(std::uint32_t);
        std::uint32_t layout[gfx::kNvFfDrawWords] = {};
        for (int i = 0; i < 16; ++i) {
            const gfx::NvFfAttr& a = (*raw)[static_cast<std::size_t>(i)];
            if (!a.count || !a.data) continue;
            const int ri = range_of[i];
            layout[2 * i] = static_cast<std::uint32_t>(rbase[ri] + (reinterpret_cast<std::uintptr_t>(a.data) - ranges[ri].lo));
            layout[2 * i + 1] = (a.stride & 0xFFFFu) | std::uint32_t(a.type) << 16 | std::uint32_t(a.count) << 24;
        }
        const VkDeviceSize doff = (ubo_.used + ubo_align_ - 1) / ubo_align_ * ubo_align_;
        std::memcpy(static_cast<std::uint8_t*>(ubo_.map) + doff, layout, kFfDrawBytes);
        ubo_.used = doff + kFfDrawBytes;
        ff_off[0] = static_cast<std::uint32_t>(doff);
        vbytes = vtx_.used - voff;
    } else {
        voff = (voff + sizeof(NvVertex) - 1) / sizeof(NvVertex) * sizeof(NvVertex);
        vbytes = tris.size() * sizeof(NvVertex);
        std::memcpy(static_cast<std::uint8_t*>(vtx_.map) + voff, tris.data(), vbytes);
        vtx_.used = voff + vbytes;
    }
    const VkDeviceSize ioff =
        ring_idx ? static_cast<VkDeviceSize>(reinterpret_cast<const std::uint8_t*>(ring_idx) - static_cast<std::uint8_t*>(upload_.map))
                 : idx_.used;
    if (idx) {
        std::memcpy(static_cast<std::uint8_t*>(idx_.map) + ioff, idx->data(), ibytes);
        idx_.used += ibytes;
    } else if (gen && !seq && !ring_idx) {   // (a ring list is in place: the producer wrote it)
        std::uint32_t* out = reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(idx_.map) + ioff);
        gfx::vtx::tri_list(gen->prim, gen->n, gen->gidx, gen->base, out);
        idx_.used += ibytes;
    }
    // Render pass on the target; state is only re-bound when it changes within the pass.
    if (!begin_pass(tgt, zt)) return;
    if (bound_pipe_ != pipe) {
        vk_.CmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        bound_pipe_ = pipe;
        ++work_.bind_pipe;
    } else {
        ++work_.bind_skipped;
    }
    // Dynamic offsets in binding order: combiner state (0), draw layout (6), FF state or VP program (7), VP state (8).
    const std::uint32_t dyn_off[4] = {static_cast<std::uint32_t>(uoff), ff_off[0], ff_off[1], ff_off[2]};
    static_assert(sizeof dyn_off == sizeof bound_uoff_, "the dynamic-offset shadow holds every offset");
    if (bound_set_ != set || std::memcmp(bound_uoff_, dyn_off, sizeof dyn_off) != 0) {
        vk_.CmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, pl_, 0, 1, &set, 4, dyn_off);
        bound_set_ = set;
        std::memcpy(bound_uoff_, dyn_off, sizeof dyn_off);
        ++work_.bind_set;
    } else {
        ++work_.bind_skipped;
    }
    static_assert(sizeof info == sizeof bound_info_, "the push-constant shadow holds the whole block");
    if (!bound_info_ok_ || std::memcmp(bound_info_, info, sizeof info) != 0) {
        vk_.CmdPushConstants(cmd_, pl_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof info, info);
        std::memcpy(bound_info_, info, sizeof info);
        bound_info_ok_ = true;
        ++work_.bind_push;
    } else {
        ++work_.bind_skipped;
    }
    if (!bound_vp_) {   // the viewport is the whole target, fixed for the pass
        VkViewport vpt{0.0f, 0.0f, static_cast<float>(tgt->w), static_cast<float>(tgt->h), 0.0f, 1.0f};
        vk_.CmdSetViewport(cmd_, 0, 1, &vpt);
        bound_vp_ = true;
    }
    const VkRect2D r2{{sc.x0, sc.y0}, {static_cast<std::uint32_t>(sc.w()), static_cast<std::uint32_t>(sc.h())}};
    if (!bound_sc_ok_ || std::memcmp(&bound_sc_, &r2, sizeof r2) != 0) {
        vk_.CmdSetScissor(cmd_, 0, 1, &r2);
        bound_sc_ = r2;
        bound_sc_ok_ = true;
        ++work_.bind_dyn;
    }
    if (!bound_bc_ok_ || bound_bc_ != st.blend.color) {   // CONSTANT_COLOR/ALPHA factors read it (ARGB, as the CPU reference)
        const std::uint32_t c = st.blend.color;
        const float bc[4] = {((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f,
                             ((c >> 24) & 255) / 255.0f};
        vk_.CmdSetBlendConstants(cmd_, bc);
        bound_bc_ = c;
        bound_bc_ok_ = true;
        ++work_.bind_dyn;
    }
    if (zk & (1ull << 46)) {   // polygon offset: guest depth units are steps of the zeta format; slope per target pixel
        const float db[2] = {st.raster.offset_units, st.raster.offset_factor * static_cast<float>(tgt->w) / s.w};
        if (!bound_db_ok_ || bound_db_[0] != db[0] || bound_db_[1] != db[1]) {
            vk_.CmdSetDepthBias(cmd_, db[0], 0.0f, db[1]);
            bound_db_[0] = db[0];
            bound_db_[1] = db[1];
            bound_db_ok_ = true;
        }
    }
    if (dynstate_) {   // the states the pipeline no longer carries; zk is the full (un-normalised) draw state
        const std::uint64_t dz = zk & ~kDynKeep;
        if (!bound_dyn_ok_ || bound_dyn_zk_ != dz) {
            p_cull_(cmd_, (dz & (1ull << 42))
                              ? (((dz & (1ull << 43)) ? VK_CULL_MODE_FRONT_BIT : 0) | ((dz & (1ull << 44)) ? VK_CULL_MODE_BACK_BIT : 0))
                              : VK_CULL_MODE_NONE);
            p_front_(cmd_, (dz & (1ull << 45)) ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
            p_dtest_(cmd_, (dz & 1) ? VK_TRUE : VK_FALSE);
            p_dwrite_(cmd_, (dz & 2) ? VK_TRUE : VK_FALSE);
            p_dcmp_(cmd_, static_cast<VkCompareOp>((dz >> 2) & 7));
            p_stest_(cmd_, (dz & (1ull << 5)) ? VK_TRUE : VK_FALSE);
            p_sop_(cmd_, VK_STENCIL_FACE_FRONT_AND_BACK, static_cast<VkStencilOp>((dz >> 33) & 7),
                   static_cast<VkStencilOp>((dz >> 39) & 7), static_cast<VkStencilOp>((dz >> 36) & 7),
                   static_cast<VkCompareOp>((dz >> 6) & 7));
            vk_.CmdSetStencilReference(cmd_, VK_STENCIL_FACE_FRONT_AND_BACK, static_cast<std::uint32_t>((dz >> 9) & 0xFF));
            vk_.CmdSetStencilCompareMask(cmd_, VK_STENCIL_FACE_FRONT_AND_BACK, static_cast<std::uint32_t>((dz >> 17) & 0xFF));
            vk_.CmdSetStencilWriteMask(cmd_, VK_STENCIL_FACE_FRONT_AND_BACK, static_cast<std::uint32_t>((dz >> 25) & 0xFF));
            bound_dyn_zk_ = dz;
            bound_dyn_ok_ = true;
            work_.bind_dyn += 10;
        } else {
            ++work_.bind_skipped;
        }
    }
    if (!bound_vtx_) {   // one binding at offset 0 per command buffer; draws index it with firstVertex
        const VkDeviceSize zero = 0;
        vk_.CmdBindVertexBuffers(cmd_, 0, 1, &vtx_.buf, &zero);
        bound_vtx_ = true;
    }
    if (seq) {
        vk_.CmdDraw(cmd_, static_cast<std::uint32_t>(icount), 1, 0, 0);
    } else if (idx || gen) {
        // Like the vertex ring: one binding per command buffer and source (the context's ring or the upload ring), draws
        // use firstIndex/vertexOffset.
        const VkBuffer ib = ring_idx ? upload_.buf : idx_.buf;
        if (!bound_idx_ || bound_ibuf_ != ib) {
            vk_.CmdBindIndexBuffer(cmd_, ib, 0, VK_INDEX_TYPE_UINT32);
            bound_idx_ = true;
            bound_ibuf_ = ib;
        }
        vk_.CmdDrawIndexed(cmd_, static_cast<std::uint32_t>(icount), 1, static_cast<std::uint32_t>(ioff / 4),
                           raw ? 0 : static_cast<std::int32_t>(voff / sizeof(NvVertex)), 0);
    } else {
        vk_.CmdDraw(cmd_, static_cast<std::uint32_t>(tris.size()), 1, static_cast<std::uint32_t>(voff / sizeof(NvVertex)), 0);
    }
    ++work_.draws;
    if (st.blend.enable) ++work_.blended_draws;
    if (GpuSegMeta* g = gpu_seg()) {
        ++g->draws;
        if (st.blend.enable) ++g->blended;
        if (!spec_pipe) ++g->uber;
    }
    if (ff) ++work_.ff_draws;
    if (vp) ++work_.vp_draws;
    work_.vertex_bytes += vbytes + ibytes + ring_bytes;
}

void VkNvRenderer::clear_zs(const NvSurface& s, const IRect& rect, bool depth, float d, bool stencil, std::uint8_t sv) {
    if (!ok_ || s.w <= 0 || s.h <= 0 || !s.has_zeta()) return;
    const int x0 = std::max(0, rect.x0), y0 = std::max(0, rect.y0), x1 = std::min(s.w, rect.x1), y1 = std::min(s.h, rect.y1);
    if (x0 >= x1 || y0 >= y1) return;
    if (!begin_cmd()) return;
    no_color_ = true;   // ping-pong present: a depth/stencil clear leaves the colour alone, the owed pixels stay owed
    Img* tgt = draw_target(s);
    no_color_ = false;
    Img* zt = tgt ? zeta(s) : nullptr;
    if (!zt || !begin_pass(tgt, zt)) return;
    const double sx = static_cast<double>(tgt->w) / s.w, sy = static_cast<double>(tgt->h) / s.h;
    const int cx0 = static_cast<int>(std::lround(x0 * sx)), cy0 = static_cast<int>(std::lround(y0 * sy));
    const int cx1 = std::min(tgt->w, static_cast<int>(std::lround(x1 * sx)));
    const int cy1 = std::min(tgt->h, static_cast<int>(std::lround(y1 * sy)));
    if (cx0 >= cx1 || cy0 >= cy1) return;
    VkClearAttachment ca{};
    if (depth) ca.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if (stencil && (zt->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) ca.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!ca.aspectMask) return;
    ca.clearValue.depthStencil = {d, sv};
    VkClearRect cr{};
    cr.rect = {{cx0, cy0}, {static_cast<std::uint32_t>(cx1 - cx0), static_cast<std::uint32_t>(cy1 - cy0)}};
    cr.layerCount = 1;
    vk_.CmdClearAttachments(cmd_, 1, &ca, 1, &cr);
    if (GpuSegMeta* g = gpu_seg()) ++g->att_clears;
}

bool VkNvRenderer::snapshot(const NvSurface& s, GpuFrame* out, VkImage avoid) {
    if (!ok_) return false;
    PhaseTimer phase(work_.ns_snap);
    for (auto* m : {&targets_, &mstargets_}) {   // the presented surface stays, even when nothing drew into it
        auto p = m->find(skey(s.color_offset, s.w, s.h));
        if (p != m->end()) p->second.last_use = flips_;
    }
    evict_targets();
    if (!resolve(s)) return false;
    prewarm_tick();
    maybe_save();
    auto it = targets_.find(skey(s.color_offset, s.w, s.h));
    if (it == targets_.end()) return false;
    Img& src = it->second;
    std::size_t pick = present_seq_ % kPresentImages;
    if (avoid && present_[pick].img == avoid) pick = (pick + 1) % kPresentImages;
    Img& dst = present_[pick];
    // Targets still owed the frame this image holds get it now, before it is reused or destroyed.
    if (!fill_targets_from(dst.img)) return false;
    if (present_swap_ && samples_ == VK_SAMPLE_COUNT_1_BIT && dst.img && dst.fb && dst.w == src.w && dst.h == src.h &&
        dst.format == src.format) {
        // Ping-pong (rc9, FRAME_BUDGET option 5): the target's image itself is handed out and the oldest present image
        // becomes the target, owing the frame's pixels until the title overwrites the whole surface or reads it
        // (settle_target). Same pixels as the copy below; no 1080x720 copy when the title clears first.
        if (!begin_cmd()) return false;
        end_pass();
        std::swap(src, dst);
        std::swap(src.last_use, dst.last_use);
        src.fill_from = dst.img;
        src.handed_out = true;   // a consumer read it: its next transition waits for all commands
        dst.fill_from = VK_NULL_HANDLE;
        barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);   // a present image: full dependency
        ++work_.present_swaps;
        if (!flush()) return false;
        out->image = dst.img;
        out->view = dst.view;
        out->format = dst.format;
        out->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        out->w = dst.w;
        out->h = dst.h;
        out->seq = ++present_seq_;
        out->has_alpha = gfx::nv_format_has_alpha(s.color_format);
        return true;
    }
    if (dst.img && (dst.w != src.w || dst.h != src.h)) {
        // A consumer on the shared queue may still read the old image: the whole device goes idle first.
        wait_idle();
        if (qlock_) {
            std::lock_guard<std::mutex> g(*qlock_);
            vk_.DeviceWaitIdle(dev_);
        } else {
            vk_.DeviceWaitIdle(dev_);
        }
        destroy_image(dst);
    }
    // With ping-pong on, a present image can become a render target: same usage as a target.
    VkImageUsageFlags pu = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (present_swap_) pu |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (!dst.img && !create_image(src.w, src.h, pu, &dst)) return false;
    if (!begin_cmd()) return false;
    end_pass();
    gpu_mark(GpuSeg::Copy, &src);
    barrier2(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy cp{};
    cp.srcSubresource = cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.extent = {static_cast<std::uint32_t>(src.w), static_cast<std::uint32_t>(src.h), 1};
    vk_.CmdCopyImage(cmd_, src.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    barrier2(dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, src, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    ++work_.present_copies;
    // Submitted, not waited for: the consumer's barrier on the same queue orders its blit after this copy.
    if (!flush()) return false;
    out->image = dst.img;
    out->view = dst.view;
    out->format = dst.format;
    out->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    out->w = dst.w;
    out->h = dst.h;
    out->seq = ++present_seq_;
    out->has_alpha = gfx::nv_format_has_alpha(s.color_format);
    return true;
}

bool VkNvRenderer::snapshot_frame(const NvSurface& s, GpuFrameHandle* out, std::uint64_t avoid) {
    GpuFrame f;
    if (!snapshot(s, &f, reinterpret_cast<VkImage>(static_cast<std::uintptr_t>(avoid)))) return false;
    out->image = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(f.image));
    out->view = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(f.view));
    out->format = static_cast<std::uint32_t>(f.format);
    out->layout = static_cast<std::uint32_t>(f.layout);
    out->w = f.w;
    out->h = f.h;
    out->seq = f.seq;
    out->has_alpha = f.has_alpha;
    return true;
}

bool VkNvRenderer::read_snapshot(const GpuFrame& f, gfx::Image* out) {
    for (Img& p : present_)
        if (p.img == f.image) {
            // The consumer leaves it in TRANSFER_SRC_OPTIMAL; record that before copying.
            p.layout = f.layout;
            const bool ok = copy_to_buffer(p, out);
            if (ok && !f.has_alpha)
                for (std::size_t i = 3; i < out->rgba.size(); i += 4) out->rgba[i] = 255;
            return ok;
        }
    return false;
}

bool VkNvRenderer::read(const NvSurface& s, gfx::Image* out) {
    if (!ok_) return false;
    frame_wait_ms_ = 0;   // a readback flip (host frames, tests) ends the frame too: a new draw-wait budget
    frame_wait_capped_ = false;
    for (auto* m : {&targets_, &mstargets_}) {   // the presented surface stays, even when nothing drew into it
        auto p = m->find(skey(s.color_offset, s.w, s.h));
        if (p != m->end()) p->second.last_use = flips_;
    }
    evict_targets();
    if (!resolve(s)) return false;
    auto it = targets_.find(skey(s.color_offset, s.w, s.h));
    if (it == targets_.end()) return false;
    if (!copy_to_buffer(it->second, out)) return false;
    if (!gfx::nv_format_has_alpha(s.color_format))
        for (std::size_t i = 3; i < out->rgba.size(); i += 4) out->rgba[i] = 255;
    return true;
}

bool VkNvRenderer::copy_to_buffer(Img& im, gfx::Image* out) {
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(im.w) * im.h * 4;
    if (readback_.size < bytes) {
        if (!wait_idle()) return false;
        if (readback_.buf) destroy_buffer(readback_);
        if (!create_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &readback_)) return false;
    }
    if (!begin_cmd()) return false;
    end_pass();
    gpu_mark(GpuSeg::Readback, &im);
    barrier(im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy cp{};
    cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.imageExtent = {static_cast<std::uint32_t>(im.w), static_cast<std::uint32_t>(im.h), 1};
    vk_.CmdCopyImageToBuffer(cmd_, im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback_.buf, 1, &cp);
    if (im.fb) barrier(im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);  // colour targets go back to rendering
    if (!wait_idle()) return false;
    *out = gfx::Image(im.w, im.h);
    std::memcpy(out->rgba.data(), readback_.map, static_cast<std::size_t>(bytes));
    return true;
}

}  // namespace ngb::pgraph
