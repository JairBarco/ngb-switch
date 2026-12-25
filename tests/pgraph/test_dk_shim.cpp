// SPDX-License-Identifier: GPL-3.0-or-later
// DkNvRenderer (src/switch/gfx_dk, the console's deko3d backend, unchanged) on the host deko3d stand-in
// (src/pgraph/dkshim, Vulkan: MoltenVK here, lavapipe in CI): the synthetic Kelvin streams of tests/gfx/nv_streams.hpp
// against the CPU-reference goldens and against VkNvRenderer on the same device (the frame diff), the specialised
// combiner pack, and the stand-in's own detectors (lifetime, addresses, command lists, descriptor cache). A pass means
// "the backend's logic is right on Vulkan", never "right on a console" (docs/research/DEKO3D-SHIM.md). Prints SKIP and
// passes when no Vulkan 1.3 device exists. Synthetic data only.
#include "../gfx/nv_streams.hpp"
#include "../gfx/test_util.hpp"

#include "../../src/gfx/combiner_glsl.hpp"
#include "../../src/gfx/image.hpp"
#include "../../src/gfx/nv_capture.hpp"
#include "../../src/pgraph/dkshim/deko3d.h"
#include "../../src/pgraph/dkshim/dkshim.hpp"
#include "../../src/pgraph/dkshim/pgraph_programs.hpp"
#include "../../src/pgraph/vk_loader.hpp"
#include "../../src/pgraph/picture_scale.hpp"
#include "../../src/pgraph/render_split.hpp"
#include "../../src/pgraph/vk_renderer.hpp"
#include "../../src/switch/gfx_dk/dk_renderer.hpp"
#include "../../src/overlay/raster.hpp"
#include "../../src/switch/gfx_dk/dk_overlay.hpp"
#include "../../src/switch/dkprobe/probe_checks.hpp"

// Zero-copy present (DkNvRenderer::snapshot_frame, D-render's stack): tested when the renderer has its present slots.
#if __has_include("../../src/switch/gfx_dk/dk_present_slots.hpp")
#define NGB_TEST_DK_PRESENT 1
#endif

// Generated (scripts/gen-dkshim-dksh.py): the source key the renderer checks a pack against.
#include "pgraph_spec_key.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <vector>

using namespace ngb::gfx;
namespace dks = ngb::dkshim;

namespace {

// Scenes whose deko3d path is a known gap (docs/research/DEKO3D.md 3.2): reported, not failed. None left: shadow maps
// (the last one) compare on deko3d since #443 and match the golden.
const std::set<std::string> kGaps = {};

struct Collect final : NvRenderer {   // the combiner constants of every draw, as DkNvRenderer computes them
    std::vector<SpecConstants> sets;
    void clear(const NvSurface&, const IRect&, const Vec4&, unsigned) override {}
    void clear_zs(const NvSurface&, const IRect&, bool, float, bool, std::uint8_t) override {}
    void draw(const NvSurface&, const NvDrawState& st, const std::vector<NvVertex>&) override {
        std::vector<std::uint32_t> w;
        pack_uber_state(st.combiner, st.fog_color, &w);
        SpecConstants sc;
        pack_spec_constants(w, &sc);
        sets.push_back(sc);
    }
    void draw_indexed(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& v, const std::vector<std::uint32_t>&) override {
        draw(s, st, v);
    }
    bool read(const NvSurface&, Image*) override { return false; }
};

bool golden(const std::string& name, Image* g) {
    std::vector<std::uint8_t> b;
    return read_file_bytes("../gfx/golden/" + name + ".pam", &b) && decode_pam(b, g);
}

// A combiner pack (scripts/gen-combiner-dksh-pack.py's format) of stand-in DKSH for `sets`, under the build's key.
std::vector<std::uint8_t> make_pack(const std::vector<SpecConstants>& sets, std::uint64_t key) {
    std::vector<std::uint8_t> out(24, 0);
    std::memcpy(out.data(), "NGBD", 4);
    const std::uint32_t ver = 1, count = static_cast<std::uint32_t>(sets.size());
    std::memcpy(out.data() + 4, &ver, 4);
    std::memcpy(out.data() + 8, &key, 8);
    std::memcpy(out.data() + 16, &count, 4);
    for (const SpecConstants& sc : sets) {
        std::vector<std::int32_t> v(sc.begin(), sc.end());
        const std::vector<std::uint8_t> blob = dks::standin_dksh("pgraph_spec.frag", dks::Stage::Fragment, v);
        const std::uint32_t size = static_cast<std::uint32_t>(blob.size());
        const auto* c = reinterpret_cast<const std::uint8_t*>(sc.data());
        out.insert(out.end(), c, c + sizeof sc);
        out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(&size), reinterpret_cast<const std::uint8_t*>(&size) + 4);
        out.insert(out.end(), blob.begin(), blob.end());
        out.resize((out.size() + 3) & ~std::size_t(3), 0);
    }
    return out;
}

int g_failed = 0;
void check(bool ok, const char* what, const std::string& detail = "") {
    std::printf("  %s: %s%s%s\n", what, ok ? "ok" : "FAIL", detail.empty() ? "" : " ", detail.c_str());
    if (!ok) ++g_failed;
}

// ---- the stand-in's detectors, on the raw deko3d API

struct Errors {
    int n = 0;
    std::string last;
    static void cb(void* u, const char*, DkResult, const char* msg) {
        auto* e = static_cast<Errors*>(u);
        ++e->n;
        e->last = msg ? msg : "";
    }
};

// One device, queue, CPU-visible block and command buffer per check: a deko3d queue stays in its error state.
struct Rig {
    Errors err;
    DkDevice dev = nullptr;
    DkQueue q = nullptr;
    DkMemBlock data = nullptr, imem = nullptr;
    DkCmdBuf cb = nullptr;
    DkImageLayout layout{};
    Rig() {
        DkDeviceMaker dm;
        dkDeviceMakerDefaults(&dm);
        dm.userData = &err;
        dm.cbDebug = Errors::cb;
        dev = dkDeviceCreate(&dm);
        if (!dev) return;
        DkQueueMaker qm;
        dkQueueMakerDefaults(&qm, dev);
        qm.flags = DkQueueFlags_Graphics;
        q = dkQueueCreate(&qm);
        DkMemBlockMaker mm;
        dkMemBlockMakerDefaults(&mm, dev, 0x10000);
        data = dkMemBlockCreate(&mm);
        dkMemBlockMakerDefaults(&mm, dev, 0x100000);
        mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        imem = dkMemBlockCreate(&mm);
        DkCmdBufMaker cm;
        dkCmdBufMakerDefaults(&cm, dev);
        cb = dkCmdBufCreate(&cm);
        dkCmdBufAddMemory(cb, data, 0, 0x1000);
        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, dev);
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = lm.dimensions[1] = 16;
        dkImageLayoutInitialize(&layout, &lm);
    }
    ~Rig() {
        if (!dev) return;
        dkQueueWaitIdle(q);
        dkCmdBufDestroy(cb);
        dkQueueDestroy(q);
        if (imem) dkMemBlockDestroy(imem);
        if (data) dkMemBlockDestroy(data);
        dkDeviceDestroy(dev);
    }
    void upload(const DkImage& im, DkGpuAddr src_addr) {
        DkImageView v;
        dkImageViewDefaults(&v, &im);
        const DkCopyBuf src{src_addr, 0, 0};
        const DkImageRect r{0, 0, 0, 16, 16, 1};
        dkCmdBufCopyBufferToImage(cb, &src, &v, &r, 0);
    }
    void run() {
        dkQueueSubmitCommands(q, dkCmdBufFinishList(cb));
        dkQueueWaitIdle(q);
        dkCmdBufClear(cb);
    }
    bool saw(const char* text) const { return err.n > 0 && err.last.find(text) != std::string::npos; }
};

// Texture eviction (the shared policy, tex_policy.hpp), as test_vk_renderer checks it on Vulkan: synthetic textures of
// one colour each, magnified on a quad; a read is a presented frame for the caches. The stand-in's lifetime checks see
// every range the pool hands out again.
void eviction_tests(ngb::sw::DkNvRenderer& m) {
    auto solid = [](std::uint64_t id, int w, std::uint8_t r) {
        auto t = std::make_shared<NvTexture>();
        t->w = t->h = w;
        t->rgba.assign(static_cast<std::size_t>(w) * w * 4, 255);
        for (std::size_t i = 0; i < t->rgba.size(); i += 4) t->rgba[i] = r;
        t->hash = id;
        return std::shared_ptr<const NvTexture>(t);
    };
    auto draw_tex = [&](const std::shared_ptr<const NvTexture>& t, Image* out) {
        NvSurface s;
        s.color_offset = 0xC000;
        s.w = s.h = 16;
        NvDrawState st;
        st.stages[0].mode = NvTexMode::Project2D;
        st.stages[0].tex = t;
        st.combiner.fin.a = st.combiner.fin.b = st.combiner.fin.c = st.combiner.fin.e = st.combiner.fin.f = Input{};
        st.combiner.fin.d = Input{Reg::T0, Map::UnsignedIdentity, Chan::Rgb};
        st.combiner.fin.g = Input{Reg::T0, Map::UnsignedIdentity, Chan::Alpha};
        auto v = [&](float x, float y) {
            NvVertex n;
            n.pos[0] = x;
            n.pos[1] = y;
            n.t[0][0] = (x + 1) / 2;
            n.t[0][1] = (y + 1) / 2;
            n.t[0][3] = 1.0f;
            return n;
        };
        m.draw(s, st, {v(-1, -1), v(1, -1), v(1, 1), v(-1, -1), v(1, 1), v(-1, 1)});
        return m.read(s, out);
    };
    Image o;
    m.set_texture_budget(256ull << 20);
    for (int i = 0; i < 4; ++i) draw_tex(solid(0x1000 + i, 8, 1), &o);   // settle: nothing evicted at this budget
    m.set_texture_budget(1);
    for (int i = 0; i < 3; ++i) draw_tex(solid(0x1000, 8, 1), &o);        // everything else goes
    const std::uint64_t one = m.texture_bytes();
    check(m.textures() == 1 && m.texture_retired_bytes() == 0, "texture budget: entries unused for two frames go",
          "entries " + std::to_string(m.textures()) + " bytes " + std::to_string(one));
    m.set_texture_budget(256ull << 20);
    Image ia, ib, ic;
    auto A = solid(0xA0A0, 64, 200), B = solid(0xB0B0, 64, 100), C = solid(0xC0C0, 64, 50);
    bool cok = draw_tex(A, &ia) && draw_tex(B, &ib);
    const std::uint64_t each = m.texture_bytes() > one ? (m.texture_bytes() - one) / 2 : 0;
    m.set_texture_budget(one + 2 * each);   // room for exactly A and B next to the settled one
    draw_tex(solid(0x1000, 8, 1), &o);
    cok = cok && draw_tex(A, &ia);           // A used again: B is now the least recently used
    for (int i = 0; i < 2; ++i) cok = cok && draw_tex(solid(0x1000, 8, 1), &o);
    const std::uint64_t ev0 = m.work().textures_evicted, up0 = m.work().tex_uploads;
    cok = cok && draw_tex(C, &ic);           // C needs room: B goes, mid-frame, before the upload
    const bool c_evicted_b = m.work().textures_evicted == ev0 + 1 && m.texture_bytes() <= m.texture_budget();
    cok = cok && draw_tex(A, &ia);           // A still cached: no upload
    const bool a_kept = m.work().tex_uploads == up0 + 1;
    const std::uint64_t re0 = m.work().tex_reuploads;
    cok = cok && draw_tex(B, &ib);           // B uploaded again, with the right texels
    const bool b_back = m.work().tex_uploads == up0 + 2 && m.work().tex_reuploads == re0 + 1 && ib.px(8, 8)[0] == 100 &&
                        ic.px(8, 8)[0] == 50;
    check(cok && c_evicted_b && a_kept && b_back && each > 0, "texture cap + lru",
          "b evicted " + std::to_string(c_evicted_b) + " a kept " + std::to_string(a_kept) + " b back " + std::to_string(b_back));
    {   // A frame whose own textures exceed the budget keeps them (soft for that frame); the next frames reclaim.
        m.set_texture_budget(1);
        Image x;
        NvSurface s2;
        s2.color_offset = 0xC000;
        s2.w = s2.h = 16;
        NvDrawState st;
        st.stages[0].mode = NvTexMode::Project2D;
        st.stages[0].tex = solid(0xD1, 32, 10);
        st.stages[1].mode = NvTexMode::Project2D;
        st.stages[1].tex = solid(0xD2, 32, 20);
        NvVertex v0;
        v0.t[0][3] = v0.t[1][3] = 1.0f;
        NvVertex v1 = v0, v2 = v0;
        v1.pos[0] = 1;
        v2.pos[1] = 1;
        m.draw(s2, st, {v0, v1, v2});
        const bool both = m.textures() >= 2 && m.texture_bytes() > 1;
        for (int i = 0; i < 3; ++i) m.read(s2, &x);
        check(both && m.texture_bytes() == 0 && m.texture_retired_bytes() == 0, "texture cap soft within a frame, freed after");
    }
    {   // Dead first: D's decoded texture is gone (Kelvin replaced it), so D goes before A although A is older.
        m.set_texture_budget(256ull << 20);
        Image id, ie;
        bool dok = draw_tex(A, &ia) && draw_tex(solid(0xD0D0, 64, 77), &id);
        for (int i = 0; i < 2; ++i) dok = dok && draw_tex(solid(0x1000, 8, 1), &o);
        m.set_texture_budget(m.texture_bytes());
        const std::uint64_t dead0 = m.work().tex_evicted_dead, ev1 = m.work().textures_evicted;
        auto E = solid(0xE0E0, 64, 30);
        dok = dok && draw_tex(E, &ie);
        const bool d_went = m.work().tex_evicted_dead == dead0 + 1 && m.work().textures_evicted == ev1 + 1;
        const std::uint64_t up1 = m.work().tex_uploads;
        dok = dok && draw_tex(A, &ia);
        const bool a_stays = m.work().tex_uploads == up1 && ia.px(8, 8)[0] == 200 && ie.px(8, 8)[0] == 30;
        check(dok && d_went && a_stays, "texture eviction dead first", "d evicted " + std::to_string(d_went) + " a kept " + std::to_string(a_stays));
    }
    {   // Under the budget, a dead entry goes once idle for 30 frames; a live one (A) stays.
        m.set_texture_budget(256ull << 20);
        Image ig;
        bool gok = true;
        for (int i = 0; i < 40; ++i) gok = gok && draw_tex(A, &ia);   // older dead entries go first
        gok = gok && draw_tex(solid(0xF00D, 64, 9), &ig);
        const std::uint64_t dead1 = m.work().tex_evicted_dead, up2 = m.work().tex_uploads;
        for (int i = 0; i < 5; ++i) gok = gok && draw_tex(A, &ia);
        const bool held = m.work().tex_evicted_dead == dead1;
        for (int i = 0; i < 40; ++i) gok = gok && draw_tex(A, &ia);
        const bool freed = m.work().tex_evicted_dead == dead1 + 1;
        check(gok && held && freed && m.work().tex_uploads == up2, "texture dead entry freed once idle",
              "held " + std::to_string(held) + " freed " + std::to_string(freed));
    }
    {   // Freed ranges are reused: many frames of fresh textures under a small budget never grow the pool, and each
        // frame samples its own texels (a stale range or descriptor would show another colour).
        m.set_texture_budget(4 * each);
        Image t;
        bool rok = true;
        for (int i = 0; i < 6; ++i) rok = rok && draw_tex(solid(0x5000 + i, 64, static_cast<std::uint8_t>(i)), &t);
        const std::uint64_t pool0 = m.texture_pool_bytes();
        for (int i = 6; i < 200 && rok; ++i) rok = draw_tex(solid(0x5000 + i, 64, static_cast<std::uint8_t>(i)), &t) && t.px(8, 8)[0] == i;
        check(rok && m.texture_pool_bytes() <= pool0 && m.texture_bytes() <= m.texture_budget() + each, "texture pool reuses freed ranges",
              "pool " + std::to_string(pool0) + " -> " + std::to_string(m.texture_pool_bytes()));
    }
    m.set_texture_budget(256ull << 20);
}

// The overlay draw list as GPU quads (dk_overlay.hpp) against overlay::render, the CPU reference, on a cleared target:
// rectangles (one translucent), text at scale 1 and 2, two frames on both frame slots (the second needs new glyphs).
void overlay_tests() {
    Errors err;
    DkDeviceMaker dm;
    dkDeviceMakerDefaults(&dm);
    dm.userData = &err;
    dm.cbDebug = Errors::cb;
    DkDevice dev = dkDeviceCreate(&dm);
    if (!dev) return check(false, "overlay device");
    {
        DkQueueMaker qm;
        dkQueueMakerDefaults(&qm, dev);
        qm.flags = DkQueueFlags_Graphics;
        DkQueue q = dkQueueCreate(&qm);
        DkMemBlockMaker mm;
        dkMemBlockMakerDefaults(&mm, dev, 1u << 20);
        mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        DkMemBlock cmem = dkMemBlockCreate(&mm), rb = dkMemBlockCreate(&mm);
        const int w = 96, h = 64;
        DkImageLayoutMaker lm;
        dkImageLayoutMakerDefaults(&lm, dev);
        lm.flags = DkImageFlags_UsageRender;
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.dimensions[0] = w;
        lm.dimensions[1] = h;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &lm);
        dkMemBlockMakerDefaults(&mm, dev, (static_cast<std::uint32_t>(dkImageLayoutGetSize(&layout)) + 0xFFFF) & ~0xFFFFu);
        mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        DkMemBlock imem = dkMemBlockCreate(&mm);
        DkImage target;
        dkImageInitialize(&target, &layout, imem, 0);
        DkCmdBufMaker cm;
        dkCmdBufMakerDefaults(&cm, dev);
        DkCmdBuf cb = dkCmdBufCreate(&cm);
        ngb::sw::DkOverlayPass pass(dev);
        bool ok = pass.open();
        const ngb::overlay::Color bg{20, 40, 60, 255};
        for (int frame = 0; frame < 2 && ok; ++frame) {
            ngb::overlay::DrawList dl;
            dl.rect(4, 4, 40, 20, ngb::overlay::Color{200, 30, 30, 255});
            dl.rect(30, 10, 50, 30, ngb::overlay::Color{30, 220, 90, 128});
            dl.text(6, 30, 1, ngb::overlay::Color{255, 255, 255, 255}, frame ? "Lex 13" : "NGB ok");
            dl.text(40, 40, frame ? 2 : 1, ngb::overlay::Color{250, 210, 0, 200}, frame ? "Zq" : "x");
            dkCmdBufClear(cb);
            dkCmdBufAddMemory(cb, cmem, 0, 1u << 20);
            DkImageView tv;
            dkImageViewDefaults(&tv, &target);
            dkCmdBufBindRenderTarget(cb, &tv, nullptr);
            const DkScissor all{0, 0, w, h};
            dkCmdBufSetScissors(cb, 0, &all, 1);
            dkCmdBufClearColorFloat(cb, 0, DkColorMask_RGBA, bg.r / 255.0f, bg.g / 255.0f, bg.b / 255.0f, 1.0f);
            ok = pass.record(cb, frame, &target, w, h, dl);
            dkCmdBufBarrier(cb, DkBarrier_Full, 0);
            const DkImageRect r{0, 0, 0, w, h, 1};
            const DkCopyBuf dst{dkMemBlockGetGpuAddr(rb), 0, 0};
            dkCmdBufCopyImageToBuffer(cb, &tv, &r, &dst, 0);
            dkQueueSubmitCommands(q, dkCmdBufFinishList(cb));
            dkQueueWaitIdle(q);
            ngb::overlay::Image ref(w, h, bg);
            ngb::overlay::render(dl, ref);
            Image got, want;
            got.w = want.w = w;
            got.h = want.h = h;
            const auto* p = static_cast<const std::uint8_t*>(dkMemBlockGetCpuAddr(rb));
            got.rgba.assign(p, p + static_cast<std::size_t>(w) * h * 4);
            want.rgba = ref.rgba;
            for (std::size_t i = 3; i < got.rgba.size(); i += 4) got.rgba[i] = want.rgba[i] = 255;   // colour only
            const CompareResult c = compare_images(got, want, nullptr, 2);
            if (c.over_tolerance) write_file_bytes("dk-overlay-diff-" + std::to_string(frame) + ".png", encode_png(diff_image(got, want, nullptr, 2)));
            check(ok && !c.size_mismatch && c.over_tolerance == 0, ("overlay on the GPU matches overlay::render, frame " + std::to_string(frame)).c_str(),
                  "max " + std::to_string(c.max_delta) + " over " + std::to_string(c.over_tolerance) + " quads " + std::to_string(pass.quads()) +
                      " glyph uploads " + std::to_string(pass.glyph_uploads()) + (pass.error().empty() ? "" : " " + pass.error()));
        }
        check(err.n == 0, "overlay: no stand-in errors", err.last);
        pass.close();
        dkCmdBufDestroy(cb);
        dkQueueDestroy(q);
        for (DkMemBlock m : {cmem, rb, imem}) dkMemBlockDestroy(m);
    }
    dkDeviceDestroy(dev);
}

// The compositor's 2D-engine blit (dk_present.cpp) on the stand-in: at the picture size the rule picks nearest and the
// copy is exact; a linear upscale and downscale match texel-centre bilinear (the Vulkan blit's convention, which the
// console's 2D engine must match: [untested] there) within one step.
void blit_tests() {
    Errors err;
    DkDeviceMaker dm;
    dkDeviceMakerDefaults(&dm);
    dm.userData = &err;
    dm.cbDebug = Errors::cb;
    DkDevice dev = dkDeviceCreate(&dm);
    if (!dev) return check(false, "blit device");
    {
        DkQueueMaker qm;
        dkQueueMakerDefaults(&qm, dev);
        qm.flags = DkQueueFlags_Graphics;
        DkQueue q = dkQueueCreate(&qm);
        DkMemBlockMaker mm;
        dkMemBlockMakerDefaults(&mm, dev, 1u << 20);
        mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        DkMemBlock cmem = dkMemBlockCreate(&mm), buf = dkMemBlockCreate(&mm);
        dkMemBlockMakerDefaults(&mm, dev, 4u << 20);
        mm.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        DkMemBlock imem = dkMemBlockCreate(&mm);
        std::uint32_t used = 0;
        auto image = [&](int w, int h, DkImage* out) {
            DkImageLayoutMaker lm;
            dkImageLayoutMakerDefaults(&lm, dev);
            lm.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
            lm.format = DkImageFormat_RGBA8_Unorm;
            lm.dimensions[0] = static_cast<std::uint32_t>(w);
            lm.dimensions[1] = static_cast<std::uint32_t>(h);
            DkImageLayout layout;
            dkImageLayoutInitialize(&layout, &lm);
            used = (used + 0xFFFF) & ~0xFFFFu;
            dkImageInitialize(out, &layout, imem, used);
            used += static_cast<std::uint32_t>(dkImageLayoutGetSize(&layout));
        };
        DkCmdBufMaker cm;
        dkCmdBufMakerDefaults(&cm, dev);
        DkCmdBuf cb = dkCmdBufCreate(&cm);
        const int sw = 24, sh = 16;
        Image src;
        src.w = sw;
        src.h = sh;
        src.rgba.resize(static_cast<std::size_t>(sw) * sh * 4);
        for (int y = 0; y < sh; ++y)
            for (int x = 0; x < sw; ++x) {
                std::uint8_t* p = &src.rgba[(static_cast<std::size_t>(y) * sw + x) * 4];
                p[0] = static_cast<std::uint8_t>(x * 10);
                p[1] = static_cast<std::uint8_t>(y * 15);
                p[2] = ((x ^ y) & 1) ? 255 : 0;
                p[3] = 255;
            }
        DkImage si;
        image(sw, sh, &si);
        // One blit of the source into a dw x dh image, read back.
        auto run = [&](int dw, int dh, bool linear, Image* out) {
            DkImage di;
            image(dw, dh, &di);
            dkCmdBufClear(cb);
            dkCmdBufAddMemory(cb, cmem, 0, 1u << 20);
            std::memcpy(dkMemBlockGetCpuAddr(buf), src.rgba.data(), src.rgba.size());
            DkImageView sv, dv;
            dkImageViewDefaults(&sv, &si);
            dkImageViewDefaults(&dv, &di);
            const DkImageRect sr{0, 0, 0, static_cast<std::uint32_t>(sw), static_cast<std::uint32_t>(sh), 1};
            const DkImageRect dr{0, 0, 0, static_cast<std::uint32_t>(dw), static_cast<std::uint32_t>(dh), 1};
            const DkCopyBuf up{dkMemBlockGetGpuAddr(buf), 0, 0};
            dkCmdBufCopyBufferToImage(cb, &up, &sv, &sr, 0);
            dkCmdBufBarrier(cb, DkBarrier_Full, DkInvalidateFlags_Image);
            dkCmdBufBlitImage(cb, &sv, &sr, &dv, &dr, linear ? DkBlitFlag_FilterLinear : DkBlitFlag_FilterNearest, 0);
            dkCmdBufBarrier(cb, DkBarrier_Full, 0);
            const DkCopyBuf down{dkMemBlockGetGpuAddr(buf) + (512u << 10), 0, 0};
            dkCmdBufCopyImageToBuffer(cb, &dv, &dr, &down, 0);
            dkQueueSubmitCommands(q, dkCmdBufFinishList(cb));
            dkQueueWaitIdle(q);
            const auto* p = static_cast<const std::uint8_t*>(dkMemBlockGetCpuAddr(buf)) + (512u << 10);
            out->w = dw;
            out->h = dh;
            out->rgba.assign(p, p + static_cast<std::size_t>(dw) * dh * 4);
        };
        // Texel-centre bilinear with clamped edges (the Vulkan blit's filter).
        auto bilinear = [&](int dw, int dh) {
            Image r;
            r.w = dw;
            r.h = dh;
            r.rgba.resize(static_cast<std::size_t>(dw) * dh * 4);
            for (int y = 0; y < dh; ++y)
                for (int x = 0; x < dw; ++x) {
                    const float fx = std::clamp((x + 0.5f) * sw / dw - 0.5f, 0.0f, sw - 1.0f);
                    const float fy = std::clamp((y + 0.5f) * sh / dh - 0.5f, 0.0f, sh - 1.0f);
                    const int x0 = static_cast<int>(fx), y0 = static_cast<int>(fy);
                    const int x1 = std::min(x0 + 1, sw - 1), y1 = std::min(y0 + 1, sh - 1);
                    const float ax = fx - x0, ay = fy - y0;
                    for (int c = 0; c < 4; ++c) {
                        auto t = [&](int xx, int yy) { return static_cast<float>(src.rgba[(static_cast<std::size_t>(yy) * sw + xx) * 4 + c]); };
                        const float v = (t(x0, y0) * (1 - ax) + t(x1, y0) * ax) * (1 - ay) + (t(x0, y1) * (1 - ax) + t(x1, y1) * ax) * ay;
                        r.rgba[(static_cast<std::size_t>(y) * dw + x) * 4 + c] = static_cast<std::uint8_t>(std::lround(v));
                    }
                }
            return r;
        };
        using F = ngb::pgraph::Compositor::Filter;
        Image same;
        run(sw, sh, ngb::pgraph::picture_scale::linear_blit(F::Linear, sw, sh, sw, sh), &same);
        check(same.rgba == src.rgba && !ngb::pgraph::picture_scale::linear_blit(F::Linear, sw, sh, sw, sh),
              "compositor blit at the picture size: nearest, texel for texel");
        for (const auto& d : {std::pair<int, int>{60, 40}, std::pair<int, int>{16, 10}}) {
            Image got;
            run(d.first, d.second, ngb::pgraph::picture_scale::linear_blit(F::Linear, sw, sh, d.first, d.second), &got);
            const CompareResult c = compare_images(got, bilinear(d.first, d.second), nullptr, 1);
            check(!c.size_mismatch && c.over_tolerance == 0,
                  ("compositor linear blit " + std::to_string(sw) + "x" + std::to_string(sh) + " -> " + std::to_string(d.first) + "x" +
                   std::to_string(d.second) + " matches texel-centre bilinear").c_str(),
                  "max " + std::to_string(c.max_delta) + " over " + std::to_string(c.over_tolerance));
        }
        check(err.n == 0, "blit: no stand-in errors", err.last);
        dkCmdBufDestroy(cb);
        dkQueueDestroy(q);
        for (DkMemBlock m : {cmem, buf, imem}) dkMemBlockDestroy(m);
    }
    dkDeviceDestroy(dev);
}

void detector_tests() {
    {   // Image memory reuse: an image initialised over an older one's bytes kills the older one.
        Rig r;
        if (!r.dev) return check(false, "detector device");
        DkImage a, b;
        dkImageInitialize(&a, &r.layout, r.imem, 0);
        dkImageInitialize(&b, &r.layout, r.imem, 0);
        r.upload(b, dkMemBlockGetGpuAddr(r.data));
        r.run();
        const bool clean = r.err.n == 0;
        r.upload(a, dkMemBlockGetGpuAddr(r.data));
        r.run();
        check(clean && r.saw("reused"), "detects use of an image whose memory was reused", r.err.last);
    }
    {   // A GPU address that runs past the end of its block.
        Rig r;
        DkImage a;
        dkImageInitialize(&a, &r.layout, r.imem, 0);
        r.upload(a, dkMemBlockGetGpuAddr(r.data) + 0x10000 - 512);   // 1 KB of texels from 512 bytes
        r.run();
        check(r.saw("outside every live memory block"), "detects a GPU address past the end of a block", r.err.last);
    }
    {   // A memory block freed while a submitted list may still read it.
        Rig r;
        DkImage a;
        dkImageInitialize(&a, &r.layout, r.imem, 0);
        r.upload(a, dkMemBlockGetGpuAddr(r.data));
        dkQueueSubmitCommands(r.q, dkCmdBufFinishList(r.cb));
        dkMemBlockDestroy(r.imem);   // no dkQueueWaitIdle first
        r.imem = nullptr;
        // The GPU may have finished already (then it is legal): only a report that names the hazard counts.
        check(r.err.n == 0 || r.saw("still use"), "frees a block in use only with a report", r.err.last);
    }
    {   // A list submitted after dkCmdBufClear.
        Rig r;
        DkCmdList l = dkCmdBufFinishList(r.cb);
        dkCmdBufClear(r.cb);
        dkQueueSubmitCommands(r.q, l);
        check(r.saw("cleared"), "detects a command list used after dkCmdBufClear", r.err.last);
    }
    {   // A real (uam) DKSH: refused with a clear message, never "run".
        Rig r;
        std::vector<std::uint8_t> fake = dks::standin_dksh("pgraph.vert", dks::Stage::Vertex);
        std::memset(fake.data() + 64, 0, 8);
        DkMemBlockMaker km;
        dkMemBlockMakerDefaults(&km, r.dev, 0x10000);
        km.flags |= DkMemBlockFlags_Code;
        DkMemBlock code = dkMemBlockCreate(&km);
        DkShaderMaker sm;
        dkShaderMakerDefaults(&sm, code, 0);
        sm.control = fake.data();
        DkShader sh;
        dkShaderInitialize(&sh, &sm);
        check(!dkShaderIsValid(&sh) && r.saw("stand-in"), "refuses a real DKSH", r.err.last);
        dkMemBlockDestroy(code);
    }
}

// A synthetic capture of `make`'s stream taken at the frame's start, as test_vk_renderer builds it.
template <class Make>
NvCapture synthetic_capture(Make make) {
    ngbt_nv::Stream s = make();
    NvCapture c;
    {
        ngbt_nv::Stream pre = make();
        NvCpuRenderer cpu;
        Kelvin k(cpu, &pre.ram);
        k.capture_state(&c.preamble);
    }
    for (const auto& mp : s.m) c.methods.push_back({0x97, mp.first, mp.second});
    c.ramin.assign(0x100000, 0);
    for (const auto& mp : s.m)
        if (mp.first >= 0x0180 && mp.first <= 0x01A8 && (mp.second & 3) == 0 && mp.second + 12 <= c.ramin.size()) {
            const std::uint32_t lim = static_cast<std::uint32_t>(s.ram.bytes.size() - 1);
            std::memcpy(&c.ramin[mp.second + 4], &lim, 4);
        }
    c.ram = s.ram.bytes;
    c.meta = "synthetic";
    return c;
}

}  // namespace

// argv[1] (optional): where to write a synthetic capture for the ngb-dk-replay check (src/pgraph/Makefile).
int main(int argc, char** argv) {
    unsetenv("NGB_PGRAPH_SHADOWS");
    PFN_vkGetInstanceProcAddr gipa = ngb::pgraph::load_vulkan_loader();
    if (!gipa) {
        std::printf("dk_shim: SKIP (no Vulkan loader)\n");
        return 0;
    }
    dks::register_pgraph_programs();
    dks::reset_stats();
    ngb::sw::DkNvRenderer dk;
    if (!dk.open()) {
        std::printf("dk_shim: SKIP (%s)\n", dk.error().c_str());
        return 0;
    }
    ngb::pgraph::VkNvRenderer vk;
    const bool have_vk = vk.open(gipa);
    std::printf("dk_shim: DkNvRenderer on the deko3d stand-in; frame diff vs VkNvRenderer %s\n", have_vk ? vk.device_name().c_str() : "(no device)");

    int gaps = 0;
    for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
        Image img, gold, ref;
        const bool got = ngbt_nv::run(s, dk, &img);
        const bool gap = kGaps.count(s.name) != 0;
        if (!got || !golden(s.name, &gold)) {
            if (gap) {
                std::printf("  %s: GAP (no image)\n", s.name.c_str());
                ++gaps;
            } else {
                check(false, s.name.c_str(), "(no image or golden)");
            }
            continue;
        }
        const CompareResult cg = compare_images(img, gold, nullptr, 2);
        const bool gok = !cg.size_mismatch && cg.over_tolerance <= 8;
        std::string detail = "vs golden max " + std::to_string(cg.max_delta) + " over " + std::to_string(cg.over_tolerance);
        if (gap) {
            std::printf("  %s: %s %s\n", s.name.c_str(), gok ? "ok (gap closed? remove it from kGaps)" : "GAP", detail.c_str());
            gaps += gok ? 0 : 1;
            continue;
        }
        if (!gok) {
            write_file_bytes("dk-" + s.name + ".png", encode_png(img));
            write_file_bytes("dk-" + s.name + "-diff.png", encode_png(diff_image(img, gold, nullptr, 2)));
        }
        check(gok, s.name.c_str(), detail);
    }
    // The frame diff: the same streams on VkNvRenderer, tile for tile against deko3d's frames.
    if (have_vk) {
        std::vector<ngbt_nv::Stream> a = ngbt_nv::all_scenes(), b = ngbt_nv::all_scenes();
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (kGaps.count(a[i].name)) continue;
            Image di, vi;
            if (!ngbt_nv::run(a[i], dk, &di) || !ngbt_nv::run(b[i], vk, &vi)) {
                check(false, ("diff " + a[i].name).c_str(), "(no image)");
                continue;
            }
            const CompareResult c = compare_images(di, vi, nullptr, 2);
            const bool ok = !c.size_mismatch && c.over_tolerance <= 8;
            if (!ok) write_file_bytes("dk-vs-vk-" + a[i].name + "-diff.png", encode_png(diff_image(di, vi, nullptr, 2)));
            check(ok, ("diff vs vulkan " + a[i].name).c_str(), "max " + std::to_string(c.max_delta) + " over " + std::to_string(c.over_tolerance));
        }
    }

    // Internal resolution and MSAA (scale/MSAA parity): the same streams on both backends at each setting, deko3d's frames
    // tile for tile against Vulkan's at the same setting (both read back at the internal size).
    if (have_vk) {
        struct Q {
            double scale;
            int msaa;
        };
        int compared = 0, skipped = 0;
        for (const Q q : {Q{1.5, 1}, Q{2.0, 1}, Q{1.0, 2}, Q{1.0, 4}, Q{1.5, 4}}) {
            NvQuality nq;
            nq.scale = q.scale;
            nq.msaa = q.msaa;
            dk.set_quality(nq);
            vk.set_quality(nq);
            // A device without this sample count (lavapipe offers 1 and 4) runs Vulkan at a lower count while the
            // shim would ask for it anyway: no like-for-like pair, so the setting is skipped there.
            if (vk.samples() != q.msaa) {
                std::printf("  SKIP msaa=%d (device supports %d) at scale %.1f\n", q.msaa, vk.samples(), q.scale);
                ++skipped;
                continue;
            }
            ++compared;
            int worst = 0, over = 0, bad = 0, n = 0, w0 = 0, h0 = 0;
            std::string where;
            const std::uint64_t ms0 = dks::stats().images;
            std::vector<ngbt_nv::Stream> a = ngbt_nv::all_scenes(), b = ngbt_nv::all_scenes();
            for (std::size_t i = 0; i < a.size(); ++i) {
                if (kGaps.count(a[i].name)) continue;
                Image di, vi;
                if (!ngbt_nv::run(a[i], dk, &di) || !ngbt_nv::run(b[i], vk, &vi)) {
                    ++bad;
                    where += " " + a[i].name + "(no image)";
                    continue;
                }
                const CompareResult c = compare_images(di, vi, nullptr, 2);
                if (!n) w0 = di.w, h0 = di.h;
                ++n;
                worst = std::max(worst, c.max_delta);
                over += c.over_tolerance;
                if (c.size_mismatch || c.over_tolerance > 8) {
                    ++bad;
                    where += " " + a[i].name + (c.size_mismatch ? "(size)" : "(" + std::to_string(c.over_tolerance) + ")");
                    write_file_bytes("dk-vs-vk-q" + std::to_string(static_cast<int>(q.scale * 10)) + "m" + std::to_string(q.msaa) + "-" + a[i].name + "-diff.png",
                                     encode_png(diff_image(di, vi, nullptr, 2)));
                }
            }
            char t[96];
            std::snprintf(t, sizeof t, "diff vs vulkan at scale %.1f msaa %d", q.scale, q.msaa);
            check(bad == 0, t, "first frame " + std::to_string(w0) + "x" + std::to_string(h0) + ", images made " +
                                   std::to_string(dks::stats().images - ms0) + ", " + std::to_string(n) + " scenes, max " + std::to_string(worst) + " over " + std::to_string(over) + where);
        }
        // A skipped setting is never silent: it is counted, and a run that compared none of them fails.
        check(compared > 0, "scale/MSAA parity settings compared",
              std::to_string(compared) + " compared, " + std::to_string(skipped) + " skipped");
        dk.set_quality(NvQuality{});
        vk.set_quality(NvQuality{});
    }

    {   // Specialised combiners: a pack for the grid's 48 configurations; every draw takes its own program.
        Collect col;
        ngbt_nv::combiner_grid(col);
        const std::string path = "dk-shim-pack.bin";
        write_file_bytes(path, make_pack(col.sets, kPgraphSpecSourceKey));
        const std::size_t loaded = dk.load_combiner_pack(path.c_str());
        std::remove(path.c_str());
        const auto before = dk.pipeline_stats();
        const NvSurface s = ngbt_nv::combiner_grid(dk);
        Image img, gold;
        const bool ok = dk.read(s, &img) && golden("nv_combiner_grid", &gold);
        const auto after = dk.pipeline_stats();
        const CompareResult c = ok ? compare_images(img, gold, nullptr, 2) : CompareResult{};
        check(ok && loaded == col.sets.size() && after.spec_draws - before.spec_draws == 48 && after.uber_draws == before.uber_draws &&
                  !c.size_mismatch && c.over_tolerance <= 8,
              "combiner pack: 48 specialised programs, grid matches the golden",
              "loaded " + std::to_string(loaded) + " spec draws " + std::to_string(after.spec_draws - before.spec_draws) + " max " +
                  std::to_string(c.max_delta) + " over " + std::to_string(c.over_tolerance));
    }

#ifdef NGB_TEST_DK_PRESENT
    {   // Zero-copy present without a presenter taking frames: every snapshot writes a free or replaceable slot (3), the
        // copies go through the stand-in's lifetime and address checks, and the sequence numbers rise.
        bool ok = true;
        dk.set_consumer(true, nullptr);
        std::set<std::uint64_t> images;
        std::uint64_t last_seq = 0;
        for (int i = 0; i < 8 && ok; ++i) {
            ngbt_nv::Stream s = ngbt_nv::all_scenes()[static_cast<std::size_t>(i) % 4];
            NvSurface surf;
            bool flipped = false;
            {
                Kelvin k(dk, &s.ram);
                k.set_present([&](const NvSurface& sf) { surf = sf, flipped = true; });
                for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
            }
            ngb::pgraph::GpuFrameHandle h;
            if (flipped && dk.snapshot_frame(surf, &h, 0)) {
                ok = ok && h.seq > last_seq && h.w == surf.w && h.h == surf.h;
                last_seq = h.seq;
                images.insert(h.image);
            }
        }
        dk.set_consumer(false, nullptr);
        check(ok && last_seq > 0 && images.size() <= 3, "zero-copy present: snapshots rotate over the present slots",
              "slots " + std::to_string(images.size()) + " last seq " + std::to_string(last_seq));
    }
#endif
    {   // Frame capture replay (ngb-dk-replay's path): a synthetic capture replays on deko3d to the image the stream
        // draws directly on deko3d.
        bool ok = true;
        for (auto make : {ngbt_nv::scene_textured_quad, ngbt_nv::scene_vp_ops, ngbt_nv::scene_rtt}) {
            ngbt_nv::Stream s = make();
            Image want, got;
            ok = ok && ngbt_nv::run(s, dk, &want);
            const NvCapture c = synthetic_capture(make);
            const std::uint64_t flips =
                nv_capture_replay(c, dk, 1, Kelvin::ShadowPolicy::Legacy, [&](const NvSurface& surf) { dk.read(surf, &got); });
            ok = ok && flips >= 1 && got.w == want.w && got.rgba == want.rgba;
        }
        if (argc > 1) {
            std::vector<std::uint8_t> bytes;
            nv_capture_write(synthetic_capture(ngbt_nv::scene_textured_quad), &bytes);
            ok = ok && write_file_bytes(argv[1], bytes);
        }
        check(ok, "frame capture replays on deko3d to the same image");
    }

    {   // Upload ring: the scenes through RenderSplit, whose parse thread writes raw draws' attributes into DkNvRenderer's
        // ring (bound in place), give the frames of the direct run; NGB_SPLIT_RING=0 keeps the copy path.
        auto split_run = [&](ngbt_nv::Stream s, Image* out) {
            bool got = false;
            {
                ngb::pgraph::RenderSplit split(dk);
                split.start();
                Kelvin k(split, &s.ram);
                k.set_shadow_policy(s.shadows_map   ? Kelvin::ShadowPolicy::Map
                                    : s.shadows_lit ? Kelvin::ShadowPolicy::Lit
                                                    : Kelvin::ShadowPolicy::Legacy);   // as ngbt_nv::run
                k.set_present([&](const NvSurface& surf) { split.flip([&, surf] { got = dk.read(surf, out); }); });
                for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
                split.stop();
            }
            return got;
        };
        int bad = 0, n = 0;
        std::string where;
        const std::uint64_t r0 = dk.upload_ring_draws();
        std::uint64_t copy_ring_draws = 0;
        for (int pass = 0; pass < 2; ++pass) {
            if (pass) setenv("NGB_SPLIT_RING", "0", 1);
            const std::uint64_t p0 = dk.upload_ring_draws();
            for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
                if (kGaps.count(s.name)) continue;
                Image direct, split;
                ngbt_nv::Stream s2 = s;
                const bool ok = ngbt_nv::run(s, dk, &direct) && split_run(s2, &split);
                ++n;
                if (!ok || direct.w != split.w || direct.h != split.h || direct.rgba != split.rgba) {
                    ++bad;
                    const CompareResult c = ok ? compare_images(split, direct, nullptr, 0) : CompareResult{};
                    where += std::string(" ") + (pass ? "copy:" : "ring:") + s.name + "(" + (ok ? std::to_string(c.max_delta) + "/" + std::to_string(c.over_tolerance) : "none") + ")";
                }
            }
            if (pass) copy_ring_draws = dk.upload_ring_draws() - p0;
            unsetenv("NGB_SPLIT_RING");
        }
        const std::uint64_t ring_draws = dk.upload_ring_draws() - r0 - copy_ring_draws;
        check(bad == 0 && ring_draws > 0 && copy_ring_draws == 0, "upload ring: split frames identical to direct, attributes bound in place",
              std::to_string(n) + " runs, ring draws " + std::to_string(ring_draws) + ", with NGB_SPLIT_RING=0 " +
                  std::to_string(copy_ring_draws) + where);
    }
    {   // The probe's console-only checks (gap 8) on the stand-in: the image checks must pass here (the logic); the
        // stand-in's timestamps are not Maxwell ticks and it has one queue, so ts_unit runs without a clock (it reports
        // itself skipped and makes no queue); the console probe passes libnx's.
        const ngb::sw::ProbeChecks pc = ngb::sw::run_probe_checks(dk, stdout, ngb::sw::ProbeClock{});
        check(pc.winding && pc.depth_tex && pc.no_vb && !pc.ts_unit && !dk.fatal(),
              "dkprobe checks: winding, depth_tex, no_vb pass on the stand-in (ts_unit console only)");
    }
    eviction_tests(dk);
    {   // The memory ledger hook: the command and data blocks while open, nothing once closed.
        const ngb::pgraph::GpuMemoryBlocks mb = dk.memory_blocks();
        check(mb.valid && mb.cmd > 0 && mb.data > 0 && mb.cmd + mb.data == dk.ring_bytes(), "memory_blocks: command and data blocks",
              "cmd " + std::to_string(mb.cmd) + " data " + std::to_string(mb.data));
    }
    const dks::Stats st = dks::stats();
    check(!dk.fatal() && st.errors == 0, "no stand-in errors from the renderer", st.last_error);
    check(st.hazards == 0, "no draw samples a target written since the last image barrier", std::to_string(st.hazards));
    check(st.descriptor_hazards == 0, "no draw reads a descriptor changed without a descriptor barrier", std::to_string(st.descriptor_hazards));
    std::printf("  stand-in: submits %llu draws %llu clears %llu copies %llu pipelines %llu images %llu cmd bytes peak %llu, uninitialised descriptors bound %llu, %d gap(s)\n",
                static_cast<unsigned long long>(st.submits), static_cast<unsigned long long>(st.draws),
                static_cast<unsigned long long>(st.clears), static_cast<unsigned long long>(st.copies),
                static_cast<unsigned long long>(st.pipelines), static_cast<unsigned long long>(st.images),
                static_cast<unsigned long long>(st.cmd_bytes_peak), static_cast<unsigned long long>(st.uninit_descriptors), gaps);
    dk.close();
    {   // Per-pass GPU time (NGB_PGRAPH_GPU_PASSES=1, read at open): every draw lands in a segment, passes are sized by
        // their target, and the console table has the run as class "all". The stand-in's timestamps are host time.
        setenv("NGB_PGRAPH_GPU_PASSES", "1", 1);
        ngb::sw::DkNvRenderer dp;
        const bool opened = dp.open();
        unsetenv("NGB_PGRAPH_GPU_PASSES");
        bool ok = opened && dp.gpu_pass_profiling();
        std::uint64_t flips = 0;
        for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
            if (!ok || kGaps.count(s.name)) continue;
            Image img;
            ok = ngbt_nv::run(s, dp, &img);
            ++flips;
            dp.gpu_pass_table().end_flip();
        }
        dp.gpu_pass_table().close_scene(ngb::pgraph::GpuPassTable::kAll);
        std::uint64_t seg_draws = 0, passes = 0, readbacks = 0;
        for (const auto& kv : dp.gpu_pass_stats().rows()) {
            seg_draws += kv.second.draws;
            const auto kind = static_cast<ngb::pgraph::GpuSeg>(std::get<0>(kv.first));
            if (kind == ngb::pgraph::GpuSeg::Pass) passes += kv.second.n * (std::get<1>(kv.first) > 0 ? 1 : 0);
            if (kind == ngb::pgraph::GpuSeg::Readback) readbacks += kv.second.n;
        }
        const std::string tb = dp.gpu_pass_table().table("v=2");
        ok = ok && seg_draws == dp.work().draws && passes > 0 && readbacks == flips && dp.gpu_pass_table().flips(4) == flips &&
             tb.find("cls=all") != std::string::npos && tb.find("pass=pass:") != std::string::npos;
        check(ok, "per-pass GPU time: every draw in a segment, passes sized, one readback per frame, GPU_PASSES table",
              "draws " + std::to_string(seg_draws) + "/" + std::to_string(dp.work().draws) + " passes " + std::to_string(passes) +
                  " readbacks " + std::to_string(readbacks) + "/" + std::to_string(flips));
        ngb::sw::DkNvRenderer off;
        check(off.open() && !off.gpu_pass_profiling(), "per-pass GPU time off by default");
        dp.close();
        off.close();
    }
    check(!dk.memory_blocks().valid, "memory_blocks: nothing once closed");
    detector_tests();
    overlay_tests();
    blit_tests();
    std::printf("dk_shim: %s\n", g_failed ? "FAIL" : "ok");
    return g_failed ? 1 : 0;
}
