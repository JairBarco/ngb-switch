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
#include "../../src/pgraph/dkshim/deko3d.h"
#include "../../src/pgraph/dkshim/dkshim.hpp"
#include "../../src/pgraph/dkshim/pgraph_programs.hpp"
#include "../../src/pgraph/vk_loader.hpp"
#include "../../src/pgraph/vk_renderer.hpp"
#include "../../src/switch/gfx_dk/dk_renderer.hpp"

// Zero-copy present (DkNvRenderer::snapshot_frame, D-render's stack): tested when the renderer has its present slots.
#if __has_include("../../src/switch/gfx_dk/dk_present_slots.hpp")
#define NGB_TEST_DK_PRESENT 1
#endif

// Generated (scripts/gen-dkshim-dksh.py): the source key the renderer checks a pack against.
#include "pgraph_spec_key.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

using namespace ngb::gfx;
namespace dks = ngb::dkshim;

namespace {

// Scenes whose deko3d path is a known gap of the first slice (docs/research/DEKO3D.md 3.2): reported, not failed.
// Shadow-map stages are read lit on deko3d (no compare sampler yet).
const std::set<std::string> kGaps = {"nv_shadow_map"};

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

}  // namespace

int main() {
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
    check(!dk.memory_blocks().valid, "memory_blocks: nothing once closed");
    detector_tests();
    std::printf("dk_shim: %s\n", g_failed ? "FAIL" : "ok");
    return g_failed ? 1 : 0;
}
