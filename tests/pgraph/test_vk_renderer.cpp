// SPDX-License-Identifier: GPL-3.0-or-later
// The synthetic Kelvin streams of tests/gfx/nv_streams.hpp rendered by VkNvRenderer (MoltenVK on macOS, lavapipe in
// CI) and compared with the CPU-reference goldens tests/gfx/golden/nv_*.pam (ADR 0025). Prints SKIP and passes when
// no Vulkan loader or device exists. Synthetic data only.
#include "../gfx/nv_streams.hpp"
#include "../gfx/test_util.hpp"

#include "../../src/gfx/image.hpp"
#include "../../src/gfx/nv_capture.hpp"
#include "../../src/pgraph/vk_loader.hpp"
#include "../../src/pgraph/render_split.hpp"
#include "../../src/pgraph/vk_renderer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

using namespace ngb::gfx;

static bool read_scene_golden(const std::string& name, ngb::gfx::Image* g) {
    std::vector<std::uint8_t> b;
    return read_file_bytes("../gfx/golden/" + name + ".pam", &b) && decode_pam(b, g);
}

int main() {
    setenv("NGB_PGRAPH_BUMPMAP", "1", 1);   // read once by Kelvin: bump-env stages on (only they read it)
    unsetenv("NGB_PGRAPH_SHADOWS");   // the Shadows setting (NvQuality::shadow_maps) decides, as on the console
    PFN_vkGetInstanceProcAddr gipa = ngb::pgraph::load_vulkan_loader();
    ngb::pgraph::VkNvRenderer vk;
    if (!gipa || !vk.open(gipa)) {
        std::printf("vk_renderer: SKIP (%s)\n", gipa ? vk.error().c_str() : "no Vulkan loader");
        return 0;
    }
    std::printf("vk_renderer: device %s\n", vk.device_name().c_str());
    int failed = 0;
    {   // Render to texture: both textured quads of nv_rtt sample the target image (no guest bytes).
        ngbt_nv::Stream s = ngbt_nv::scene_rtt();
        Image img;
        const std::uint64_t before = vk.rt_samples();
        const bool ok = ngbt_nv::run(s, vk, &img) && vk.rt_samples() - before == 3;
        std::printf("  rtt samples the target: %s (%llu)\n", ok ? "ok" : "FAIL",
                    static_cast<unsigned long long>(vk.rt_samples() - before));
        if (!ok) ++failed;
    }
    {   // Frame capture (src/gfx/nv_capture.hpp): a synthetic capture taken at the frame's start replays on Vulkan to the
        // image the stream draws directly (the harness round trip does the same with a game frame, locally only).
        bool ok = true;
        for (auto make : {ngbt_nv::scene_textured_quad, ngbt_nv::scene_vp_ops, ngbt_nv::scene_ff_gpu_light}) {
            ngbt_nv::Stream s = make();
            Image want, got;
            ok = ok && ngbt_nv::run(s, vk, &want);
            NvCapture c;
            {
                ngbt_nv::Stream pre = make();
                NvCpuRenderer cpu;
                Kelvin k(cpu, &pre.ram);
                k.capture_state(&c.preamble);   // nothing executed yet: the reset state
            }
            for (const auto& mp : s.m) c.methods.push_back({0x97, mp.first, mp.second});
            c.ramin.assign(0x100000, 0);
            for (const auto& mp : s.m)
                if (mp.first >= 0x0180 && mp.first <= 0x01A8 && (mp.second & 3) == 0 && mp.second + 12 <= c.ramin.size()) {
                    const std::uint32_t lim = static_cast<std::uint32_t>(s.ram.bytes.size() - 1);
                    std::memcpy(&c.ramin[mp.second + 4], &lim, 4);
                }
            c.ram = s.ram.bytes;
            const std::uint64_t flips = nv_capture_replay(c, vk, 1, Kelvin::ShadowPolicy::Legacy,
                                                               [&](const NvSurface& surf) { vk.read(surf, &got); });
            ok = ok && flips == 1 && got.w == want.w && got.rgba == want.rgba;
        }
        std::printf("  frame capture replays to the same image: %s\n", ok ? "ok" : "FAIL");
        if (!ok) ++failed;
    }
    {   // Bump-env (NGB_PGRAPH_BUMPMAP=1, set in main): the bump twin of the uber shader reads the checker one texel to
        // the right of the project2d draw, as the CPU reference does (tests/gfx/test_kelvin.cpp bumpenv_g8b8_offset).
        bool ok = true;
        for (int bump = 0; bump < 2; ++bump) {
            ngbt_nv::Stream s = ngbt_nv::scene_bumpenv(bump != 0);
            Image img;
            ok = ok && ngbt_nv::run(s, vk, &img) && img.w > 21 && img.px(21, 15)[0] == (bump ? 0x30 : 0xE0) &&
                 img.px(9, 15)[1] == (bump ? 0xFF : 0x40);
            // The combiner reads the du/dv stage itself over a flat map (the rc11 red lake): black, not red.
            ngbt_nv::Stream d = ngbt_nv::scene_bumpenv(bump != 0, true);
            Image di;
            ok = ok && ngbt_nv::run(d, vk, &di) && di.w > 21 && di.px(21, 15)[0] == 0 && di.px(21, 15)[1] == 0 &&
                 di.px(21, 15)[2] == 0;
        }
        {   // BUMPENVMAP_LUMINANCE over the G8B8 map: the bumped texel's red 0x30 times 0.75 (the CPU reference's 0x24).
            ngbt_nv::Stream l = ngbt_nv::scene_bumpenv(true, false, true);
            Image li;
            ok = ok && ngbt_nv::run(l, vk, &li) && li.w > 21 && std::abs(int(li.px(21, 15)[0]) - 0x24) <= 1;
        }
        std::printf("  bump-env stage offsets its lookup: %s\n", ok ? "ok" : "FAIL");
        if (!ok) ++failed;
    }
    {   // Map shadows: both stages of nv_shadow_map compare with the zeta image (no guest bytes, no lit fallback).
        ngbt_nv::Stream s = ngbt_nv::scene_shadow_map();
        Image img;
        const std::uint64_t before = vk.shadow_samples();
        const bool ok = ngbt_nv::run(s, vk, &img) && vk.shadow_samples() - before == 2;
        std::printf("  shadow map samples the zeta image: %s (%llu)\n", ok ? "ok" : "FAIL",
                    static_cast<unsigned long long>(vk.shadow_samples() - before));
        if (!ok) ++failed;
    }
    {   // Shadows setting live (Kelvin Auto): off -> the 0.25 block reads lit, on -> shadowed, off again -> lit.
        ngbt_nv::Stream s = ngbt_nv::scene_shadow_map();
        Kelvin k(vk, &s.ram);
        k.set_shadow_policy(Kelvin::ShadowPolicy::Auto);
        Image img;
        k.set_present([&](const NvSurface& surf) { vk.read(surf, &img); });
        bool ok = true;
        for (int pass = 0; pass < 3; ++pass) {
            NvQuality q = vk.quality();
            q.shadow_maps = pass == 1;
            vk.set_quality(q);
            for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
            ok = ok && img.w > 16 && img.px(16, 10)[0] == (pass == 1 ? 0 : 255) && img.px(48, 10)[0] == 255;
        }
        NvQuality q = vk.quality();
        q.shadow_maps = true;
        vk.set_quality(q);
        std::printf("  shadows setting applies live: %s\n", ok ? "ok" : "FAIL");
        if (!ok) ++failed;
    }
    {   // Movie frames (rc11): a linear A8R8G8B8 8x4 buffer rewritten every frame leaves the texture cache after three
        // rewrites and is uploaded as BGRA into the stream's ring; every frame (cached or movie) shows its own texels.
        ngbt_nv::Stream s;
        ngbt_nv::surface_setup(s, 0x0);
        ngbt_nv::clear(s, 0xFF101010u, 0, 0, ngbt_nv::kW - 1, ngbt_nv::kH - 1, 0xF0);
        ngbt_nv::ff_identity(s);
        s.op(0x0184, 0x2000);
        s.op(0x1B00, 0x8000);
        s.op(0x1B04, 1u | 2u << 4 | 0x12u << 8 | 1u << 16);   // LU_IMAGE_A8R8G8B8, one level
        s.op(0x1B08, 0x00030303);
        s.op(0x1B0C, 1u << 30);
        s.op(0x1B10, 32u << 16);         // pitch
        s.op(0x1B14, 0x01010000);        // nearest
        s.op(0x1B1C, 8u << 16 | 4u);     // 8 x 4
        s.op(0x1E70, 1);
        ngbt_nv::combiner_final(s, 0x08, 0x18u << 8);
        s.op(0x019C, 0x3000);
        ngbt_nv::attr_formats(s, 4, false, 4, 32);
        ngbt_nv::tex_quad(s, 8, 8, 40, 24, 8, 4, 0x1000);   // 4 px per texel, unnormalised coordinates
        s.op(0x012C, 0);
        Kelvin k(vk, &s.ram);
        Image img;
        k.set_present([&](const NvSurface& surf) { vk.read(surf, &img); });
        auto texel = [](int x, int y, int f) {   // B, G, R, A in memory
            return std::array<std::uint8_t, 4>{static_cast<std::uint8_t>(x * 30 + f * 7), static_cast<std::uint8_t>(y * 60 + f * 11),
                                               static_cast<std::uint8_t>(f * 40 + 5), 0xFF};
        };
        const std::uint64_t up0 = vk.work().movie_uploads;
        bool ok = vk.texture_movie();
        for (int f = 0; f < 8 && ok; ++f) {
            for (int y = 0; y < 4; ++y)
                for (int x = 0; x < 8; ++x) {
                    const auto b = texel(x, y, f);
                    std::memcpy(&s.ram.bytes[0x8000 + static_cast<std::size_t>(y) * 32 + static_cast<std::size_t>(x) * 4], b.data(), 4);
                }
            for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
            for (int y = 0; ok && y < 4; ++y)
                for (int x = 0; ok && x < 8; ++x) {
                    const auto b = texel(x, y, f);
                    const std::uint8_t* p = img.w > 40 ? img.px(8 + 4 * x + 2, 8 + 4 * y + 2) : nullptr;
                    ok = p && p[0] == b[2] && p[1] == b[1] && p[2] == b[0];
                }
        }
        const std::uint64_t ups = vk.work().movie_uploads - up0;
        ok = ok && k.stats().movie_streams == 1 && k.stats().movie_frames == 5 && ups == 5;
        std::printf("  movie frames bypass the texture cache: %s (uploads %llu)\n", ok ? "ok" : "FAIL",
                    static_cast<unsigned long long>(ups));
        if (!ok) ++failed;
    }
    {   // Movie upscaling (settings v14): with movie_fsr on, each new movie frame is upscaled once with FSR1 to the
        // render target's size and the draw samples that image; off is the frame as uploaded, pixel for pixel.
        ngbt_nv::Stream s;
        ngbt_nv::surface_setup(s, 0x0);
        ngbt_nv::clear(s, 0xFF101010u, 0, 0, ngbt_nv::kW - 1, ngbt_nv::kH - 1, 0xF0);
        ngbt_nv::ff_identity(s);
        s.op(0x0184, 0x2000);
        s.op(0x1B00, 0xC000);
        s.op(0x1B04, 1u | 2u << 4 | 0x12u << 8 | 1u << 16);   // LU_IMAGE_A8R8G8B8, one level
        s.op(0x1B08, 0x00030303);
        s.op(0x1B0C, 1u << 30);
        s.op(0x1B10, 32u << 16);
        s.op(0x1B14, 0x02020000);        // linear, as a movie quad
        s.op(0x1B1C, 8u << 16 | 4u);
        s.op(0x1E70, 1);
        ngbt_nv::combiner_final(s, 0x08, 0x18u << 8);
        s.op(0x019C, 0x3000);
        ngbt_nv::attr_formats(s, 4, false, 4, 32);
        ngbt_nv::tex_quad(s, 8, 8, 40, 24, 8, 4, 0x1000);
        ngbt_nv::tex_quad(s, 8, 8, 40, 24, 8, 4, 0x1000);   // the same frame drawn twice: the second finds it upscaled
        s.op(0x012C, 0);
        Kelvin k(vk, &s.ram);
        Image img;
        k.set_present([&](const NvSurface& surf) { vk.read(surf, &img); });
        auto run = [&](bool fsr, int frames, std::vector<Image>* out) {
            NvQuality q = vk.quality();
            q.movie_fsr = fsr;
            vk.set_quality(q);
            for (int f = 0; f < frames; ++f) {
                for (int y = 0; y < 4; ++y)
                    for (int x = 0; x < 8; ++x) {
                        const std::uint8_t b[4] = {static_cast<std::uint8_t>(x * 30 + f * 7), static_cast<std::uint8_t>(y * 60 + f * 11),
                                                   static_cast<std::uint8_t>(f * 40 + 5), 0xFF};
                        std::memcpy(&s.ram.bytes[0xC000 + static_cast<std::size_t>(y) * 32 + static_cast<std::size_t>(x) * 4], b, 4);
                    }
                for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
                out->push_back(img);
            }
        };
        vk.set_movie_fsr_min(1, 1);
        std::vector<Image> off, on, off2;
        run(false, 6, &off);   // frames 0-2 are cached textures, 3-5 movie frames (the stream starts at the 3rd rewrite)
        const std::uint64_t f0 = vk.work().movie_fsr, h0 = vk.work().movie_fsr_hits;
        run(true, 6, &on);
        const std::uint64_t ups = vk.work().movie_fsr - f0, hits = vk.work().movie_fsr_hits - h0;
        run(false, 6, &off2);
        bool ok = on.size() == 6 && off.size() == 6 && off2.size() == 6 && ups == 6 && hits == 6;
        int maxd = 0, changed = 0;
        for (std::size_t f = 0; ok && f < 6; ++f) {
            ok = off2[f].rgba == off[f].rgba ? ok : false;   // never touched once off again (the same frames' texels)
            for (int y = 8; ok && y < 24; ++y)
                for (int x = 8; x < 40; ++x) {
                    const std::uint8_t* a = off[f].px(x, y);
                    const std::uint8_t* b = on[f].px(x, y);
                    for (int c = 0; c < 3; ++c) {
                        const int d = std::abs(int(a[c]) - int(b[c]));
                        maxd = std::max(maxd, d);
                        changed += d != 0;
                    }
                }
        }
        // Outside the quad nothing changes; inside, FSR stays close to the bilinear picture (gradients, 8 px texels).
        for (std::size_t f = 0; ok && f < 6; ++f)
            for (int y = 0; ok && y < ngbt_nv::kH; ++y)
                for (int x = 0; ok && x < ngbt_nv::kW; ++x)
                    if (x < 6 || x > 41 || y < 6 || y > 25)
                        ok = std::memcmp(off[f].px(x, y), on[f].px(x, y), 4) == 0;
        ok = ok && changed > 0 && maxd <= 64;
        vk.set_movie_fsr_min(320, 240);
        std::printf("  movie upscaling: FSR1 once per movie frame, off unchanged: %s (fsr %llu hits %llu max|d| %d changed %d "
                    "movie uploads %llu streams %llu%s%s)\n",
                    ok ? "ok" : "FAIL", static_cast<unsigned long long>(ups), static_cast<unsigned long long>(hits), maxd, changed,
                    static_cast<unsigned long long>(vk.work().movie_uploads), static_cast<unsigned long long>(k.stats().movie_streams),
                    vk.movie_fsr_error().empty() ? "" : " ", vk.movie_fsr_error().c_str());
        if (!ok) ++failed;
    }
    {   // Texture filtering (v15): the title's own per-texture max anisotropy (SET_TEXTURE_CONTROL0 LOG_MAX_ANISO) is decoded
        // and gets an anisotropic sampler even with the preset off; a screen-aligned quad looks the same either way.
        auto scene = [](std::uint32_t log_aniso) {
            ngbt_nv::Stream s;
            ngbt_nv::surface_setup(s, 0x0);
            ngbt_nv::clear(s, 0xFF101010u, 0, 0, ngbt_nv::kW - 1, ngbt_nv::kH - 1, 0xF0);
            ngbt_nv::ff_identity(s);
            s.op(0x0184, 0x2000);
            s.op(0x1B00, 0x8000);
            s.op(0x1B04, 1u | 2u << 4 | 0x12u << 8 | 1u << 16);
            s.op(0x1B08, 0x00030303);
            s.op(0x1B0C, 1u << 30 | log_aniso << 4);
            s.op(0x1B10, 32u << 16);
            s.op(0x1B14, 0x02020000);   // linear
            s.op(0x1B1C, 8u << 16 | 4u);
            s.op(0x1E70, 1);
            ngbt_nv::combiner_final(s, 0x08, 0x18u << 8);
            s.op(0x019C, 0x3000);
            ngbt_nv::attr_formats(s, 4, false, 4, 32);
            ngbt_nv::tex_quad(s, 8, 8, 40, 24, 8, 4, 0x1000);
            s.op(0x012C, 0);
            for (int i = 0; i < 128; ++i) s.ram.bytes[0x8000 + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(i * 37);
            return s;
        };
        Image a, b;
        NvQuality q = vk.quality();
        const int keep = q.anisotropy;
        q.anisotropy = 1;
        vk.set_quality(q);
        ngbt_nv::Stream s0 = scene(0), s2 = scene(2);
        Kelvin k0(vk, &s0.ram), k2(vk, &s2.ram);
        k0.set_present([&](const NvSurface& surf) { vk.read(surf, &a); });
        k2.set_present([&](const NvSurface& surf) { vk.read(surf, &b); });
        for (const auto& mp : s0.m) k0.method(0x97, mp.first, mp.second);
        const std::size_t before = vk.sampler_count();
        for (const auto& mp : s2.m) k2.method(0x97, mp.first, mp.second);
        const bool more = vk.sampler_count() > before || !vk.shared().anisotropy;   // a 4x sampler (where the device has AF)
        // Close, not bit-exact: implementations may take a different footprint with anisotropy on (lavapipe does).
        int maxd = a.rgba.size() == b.rgba.size() && !a.rgba.empty() ? 0 : 999;
        for (std::size_t i = 0; maxd < 999 && i < a.rgba.size(); ++i) maxd = std::max(maxd, std::abs(int(a.rgba[i]) - int(b.rgba[i])));
        const bool decoded = k2.stats().tex_title_aniso[2] > 0 && k0.stats().tex_title_aniso[2] == 0;
        const bool ok = decoded && more && maxd <= 24;
        q.anisotropy = keep;
        vk.set_quality(q);
        std::printf("  title per-texture anisotropy honoured: %s (decoded %d, new sampler %d, max|d| %d)\n", ok ? "ok" : "FAIL",
                    decoded ? 1 : 0, more ? 1 : 0, maxd);
        if (!ok) ++failed;
    }
    {   // rc11: a scale change parks the old-size targets (no drain) and a return to that scale takes them back cleared:
        // the image is the same as at the first visit, and the second visit creates nothing.
        ngbt_nv::Stream s = ngbt_nv::scene_shadow_map();   // colour target + zeta buffer
        Image a, b, c;
        NvQuality q = vk.quality();
        const double s0 = q.scale;
        bool ok = ngbt_nv::run(s, vk, &a);
        q.scale = 2.0;
        vk.set_quality(q);
        const auto w1 = vk.work();
        ok = ok && ngbt_nv::run(s, vk, &b);
        q.scale = s0;
        vk.set_quality(q);
        const auto w2 = vk.work();
        ok = ok && ngbt_nv::run(s, vk, &c);
        const auto w3 = vk.work();
        const CompareResult cr = compare_images(a, c, nullptr, 0);
        ok = ok && b.w == 2 * a.w && !cr.size_mismatch && cr.over_tolerance == 0;
        ok = ok && w2.targets_parked > w1.targets_parked && w3.targets_reused > w2.targets_reused &&
             w3.targets_created == w2.targets_created && w2.idle_waits >= w1.idle_waits;
        std::printf("  scale change parks and reuses targets: %s (parked %llu, reused %llu)\n", ok ? "ok" : "FAIL",
                    static_cast<unsigned long long>(w3.targets_parked), static_cast<unsigned long long>(w3.targets_reused));
        if (!ok) ++failed;
    }
    for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
        Image img, gold;
        std::vector<std::uint8_t> bytes;
        if (!ngbt_nv::run(s, vk, &img) || !read_file_bytes("../gfx/golden/" + s.name + ".pam", &bytes) ||
            !decode_pam(bytes, &gold)) {
            std::printf("  %s: FAIL (no image or golden)\n", s.name.c_str());
            ++failed;
            continue;
        }
        // Tolerance 2/255 per channel; a few pixels on triangle edges may differ in coverage between rasterisers.
        const CompareResult cr = compare_images(img, gold, nullptr, 2);
        const bool ok = !cr.size_mismatch && cr.over_tolerance <= 8;
        std::printf("  %s: %s (max delta %d, pixels over tolerance %zu)\n", s.name.c_str(), ok ? "ok" : "FAIL", cr.max_delta,
                    cr.over_tolerance);
        if (!ok) {
            ++failed;
            write_file_bytes("vk-" + s.name + "-diff.png", encode_png(diff_image(img, gold, nullptr, 2)));
            write_file_bytes("vk-" + s.name + ".png", encode_png(img));
        }
    }
    // ADR 0028: every stream on both vertex paths. The loop above drew fixed-function streams with the FF vertex
    // shader (specialised per draw); here the CPU transform and the unspecialised (uber) FF shader draw them again,
    // and the FF scenes must have reached the GPU path.
    for (int mode = 0; mode < 3; ++mode) {
        static const char* kMode[3] = {"gpu-ff specialised", "cpu transform", "gpu-ff uber"};
        vk.set_gpu_ff(mode != 1);
        vk.set_ff_specialise(mode != 2);
        for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
            Image img, gold;
            std::vector<std::uint8_t> bytes;
            const std::uint64_t ff0 = vk.work().ff_draws;
            ngb::gfx::KelvinStats ks;
            bool ok = ngbt_nv::run(s, vk, &img, &ks) && read_file_bytes("../gfx/golden/" + s.name + ".pam", &bytes) &&
                      decode_pam(bytes, &gold);
            const CompareResult cr = ok ? compare_images(img, gold, nullptr, 2) : CompareResult{};
            ok = ok && !cr.size_mismatch && cr.over_tolerance <= 8;
            const std::uint64_t ff = vk.work().ff_draws - ff0;
            // FF draws from arrays reach the shader when it is on, never when it is off.
            if (mode != 1 && ks.draws_ff_gpu != ff) ok = false;
            if (mode == 1 && ff != 0) ok = false;
            if (mode != 1 && s.name.rfind("nv_ff_", 0) == 0 && ff == 0) ok = false;
            if (!ok || s.name.rfind("nv_ff_", 0) == 0)
                std::printf("  %s %s: %s (max delta %d, over %zu, ff draws %llu)\n", kMode[mode], s.name.c_str(),
                            ok ? "ok" : "FAIL", cr.max_delta, cr.over_tolerance, (unsigned long long)ff);
            if (!ok) ++failed;
        }
    }
    vk.set_gpu_ff(true);
    vk.set_ff_specialise(true);
    // ADR 0028 amendment 4 (GFX-12): every stream with vertex programs on the GPU. Transform-program draws from arrays
    // reach the VP shader (never with it off), the images match the CPU goldens, and every pixel is within 1 of the same
    // stream drawn by this renderer from the CPU interpreter's vertices (the per-op gate: nv_vp_ops has one tile per
    // MAC/ILU operation, ARL, paired writes, masks, R12, FINAL, constant writes, skinning, lighting, fog and outputs).
    for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
        Image cpu, gpu, gold;
        std::vector<std::uint8_t> bytes;
        ngb::gfx::KelvinStats kc, kg;
        vk.set_gpu_vp(false);
        const std::uint64_t c0 = vk.work().vp_draws;
        bool ok = ngbt_nv::run(s, vk, &cpu, &kc);
        const std::uint64_t cpu_vp = vk.work().vp_draws - c0;
        vk.set_gpu_vp(true);
        const std::uint64_t g0 = vk.work().vp_draws;
        ok = ok && ngbt_nv::run(s, vk, &gpu, &kg) && read_file_bytes("../gfx/golden/" + s.name + ".pam", &bytes) &&
             decode_pam(bytes, &gold);
        const std::uint64_t gpu_vp = vk.work().vp_draws - g0;
        const CompareResult cg = ok ? compare_images(gpu, gold, nullptr, 2) : CompareResult{};
        const CompareResult cc = ok ? compare_images(gpu, cpu, nullptr, 1) : CompareResult{};
        ok = ok && !cg.size_mismatch && cg.over_tolerance <= 8 && !cc.size_mismatch && cc.over_tolerance == 0 &&
             cc.max_delta <= 1;
        const bool path_ok = cpu_vp == 0 && kc.draws_vp_gpu == 0 && kg.draws_vp_gpu == gpu_vp &&
                             kg.draws_vp == kc.draws_vp && (s.name != "nv_vp_ops" || gpu_vp == kg.draws_vp) &&
                             (kg.draws_vp == 0 || gpu_vp > 0 || s.name == "nv_two_sided");
        if (!ok || !path_ok || kg.draws_vp)
            std::printf("  gpu-vp %s: %s (vs golden max delta %d over %zu; vs cpu transform max delta %d over %zu; "
                        "vp draws %llu, on the GPU %llu)\n", s.name.c_str(), ok && path_ok ? "ok" : "FAIL", cg.max_delta,
                        cg.over_tolerance, cc.max_delta, cc.over_tolerance, (unsigned long long)kg.draws_vp,
                        (unsigned long long)gpu_vp);
        if (!ok || !path_ok) {
            ++failed;
            write_file_bytes("vk-gpu-vp-" + s.name + ".png", encode_png(gpu));
            write_file_bytes("vk-gpu-vp-" + s.name + "-diff.png", encode_png(diff_image(gpu, cpu, nullptr, 1)));
        }
    }
    vk.set_gpu_vp(ngb::pgraph::VkNvRenderer::kDefaultGpuVp);
    // rc8: the renderer's own index writes (NvIndexGen into the ring, plain draws for sequential lists) against
    // Kelvin's built list copied in: every stream, both GPU vertex paths, pixel for pixel.
    for (int vp_on = 0; vp_on < 2; ++vp_on) {
        vk.set_gpu_vp(vp_on != 0);
        for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
            Image built, gen;
            ngb::gfx::KelvinStats kb, kgn;
            vk.set_index_gen(false);
            bool ok = ngbt_nv::run(s, vk, &built, &kb);
            vk.set_index_gen(true);
            ok = ok && ngbt_nv::run(s, vk, &gen, &kgn);
            const CompareResult c = ok ? compare_images(gen, built, nullptr, 0) : CompareResult{};
            ok = ok && !c.size_mismatch && c.over_tolerance == 0 && c.max_delta == 0 && kb.triangles == kgn.triangles;
            if (!ok) {
                std::printf("  index-gen %s %s: FAIL (max delta %d over %zu)\n", vp_on ? "vp" : "ff", s.name.c_str(),
                            c.max_delta, c.over_tolerance);
                ++failed;
            }
        }
    }
    vk.set_gpu_vp(ngb::pgraph::VkNvRenderer::kDefaultGpuVp);
    // rc9: through the render split with the upload ring (attributes and lists written once by the parse thread, drawn
    // in place) against direct drawing: every stream, both GPU vertex paths, pixel for pixel.
    for (int vp_on = 0; vp_on < 2; ++vp_on) {
        vk.set_gpu_vp(vp_on != 0);
        for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
            Image direct, ring;
            ngb::gfx::KelvinStats kd, kr;
            bool ok = ngbt_nv::run(s, vk, &direct, &kd);
            ngb::pgraph::RenderSplit::Counters sc;
            {
                ngb::pgraph::RenderSplit split(vk);
                split.start();
                ok = ok && split.index_gen() && ngbt_nv::run(s, split, &ring, &kr);
                split.stop();
                sc = split.counters();
            }
            const CompareResult c = ok ? compare_images(ring, direct, nullptr, 0) : CompareResult{};
            ok = ok && !c.size_mismatch && c.over_tolerance == 0 && c.max_delta == 0 && kd.triangles == kr.triangles &&
                 (kr.draws_ff_gpu + kr.draws_vp_gpu == 0 || sc.ring_bytes > 0);
            if (!ok) {
                std::printf("  upload ring %s %s: FAIL (max delta %d over %zu, ring %llu bytes)\n", vp_on ? "vp" : "ff",
                            s.name.c_str(), c.max_delta, c.over_tolerance, (unsigned long long)sc.ring_bytes);
                ++failed;
            }
        }
    }
    vk.set_gpu_vp(ngb::pgraph::VkNvRenderer::kDefaultGpuVp);
    // ADR 0028 option 4: the specialised combiner pipelines against the uber combiner and the CPU reference. The
    // combiner grid (48 random configurations) and every stream, with specialised pipelines built on first use (Sync)
    // and with the uber combiner only (Off).
    {
        Image gold;
        std::vector<std::uint8_t> bytes;
        const bool have = read_file_bytes("../gfx/golden/nv_combiner_grid.pam", &bytes) && decode_pam(bytes, &gold);
        for (auto mode : {ngb::pgraph::SpecPipelines::Sync, ngb::pgraph::SpecPipelines::Off}) {
            vk.set_spec_pipelines(mode);
            const char* name = mode == ngb::pgraph::SpecPipelines::Sync ? "specialised" : "uber";
            const auto p0 = vk.pipeline_stats();
            Image img;
            const NvSurface gs = ngbt_nv::combiner_grid(vk);
            bool ok = have && vk.read(gs, &img);
            CompareResult cr = ok ? compare_images(img, gold, nullptr, 2) : CompareResult{};
            ok = ok && !cr.size_mismatch && cr.over_tolerance <= 8;
            const auto p1 = vk.pipeline_stats();
            const bool path_ok = mode == ngb::pgraph::SpecPipelines::Sync
                                     ? p1.spec_draws - p0.spec_draws >= 48 && p1.uber_draws == p0.uber_draws
                                     : p1.spec_draws == p0.spec_draws && p1.uber_draws - p0.uber_draws >= 48;
            std::printf("  combiner grid %s: %s (max delta %d, over %zu, %llu specialised pipelines, draws %llu/%llu)\n",
                        name, ok && path_ok ? "ok" : "FAIL", cr.max_delta, cr.over_tolerance,
                        (unsigned long long)(p1.spec_built - p0.spec_built),
                        (unsigned long long)(p1.spec_draws - p0.spec_draws),
                        (unsigned long long)(p1.uber_draws - p0.uber_draws));
            if (!ok || !path_ok) {
                ++failed;
                write_file_bytes(std::string("vk-combiner-grid-") + name + ".png", encode_png(img));
            }
            for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
                Image si, sg;
                std::vector<std::uint8_t> sb;
                bool sok = ngbt_nv::run(s, vk, &si) && read_file_bytes("../gfx/golden/" + s.name + ".pam", &sb) &&
                           decode_pam(sb, &sg);
                const CompareResult sc = sok ? compare_images(si, sg, nullptr, 2) : CompareResult{};
                sok = sok && !sc.size_mismatch && sc.over_tolerance <= 8;
                if (!sok) {
                    std::printf("  %s %s: FAIL (max delta %d, over %zu)\n", name, s.name.c_str(), sc.max_delta,
                                sc.over_tolerance);
                    ++failed;
                }
            }
        }
        // Async: the first frame draws with the uber pipeline while the worker compiles; once it is done the same
        // stream draws only with specialised pipelines, and the image is the same.
        ngb::pgraph::VkNvRenderer av;
        bool ok = av.open(gipa);
        av.set_spec_pipelines(ngb::pgraph::SpecPipelines::Async);
        Image a1, a2;
        ngbt_nv::Stream s1 = ngbt_nv::scene_ff_gpu_light(), s2 = ngbt_nv::scene_ff_gpu_light();
        ok = ok && ngbt_nv::run(s1, av, &a1);
        const auto q0 = av.pipeline_stats();
        av.wait_pipelines();
        ok = ok && ngbt_nv::run(s2, av, &a2);
        const auto q1 = av.pipeline_stats();
        ok = ok && q0.uber_draws > 0 && q1.spec_draws - q0.spec_draws > 0 && q1.uber_draws == q0.uber_draws &&
             q1.spec_requested == q0.spec_requested && compare_images(a1, a2, nullptr, 2).over_tolerance == 0;
        std::printf("  async specialised pipelines: %s (first frame uber draws %llu, then specialised %llu)\n",
                    ok ? "ok" : "FAIL", (unsigned long long)q0.uber_draws,
                    (unsigned long long)(q1.spec_draws - q0.spec_draws));
        if (!ok) ++failed;
        // Disk cache (synthetic, in memory): a second renderer loads the blob and the recipes and prewarms every
        // specialised pipeline before its first draw.
        ngb::gfx::MemFileSystem fs;
        std::uint64_t built = 0;
        double cold_ms = 0;
        {
            ngb::pgraph::VkNvRenderer c1;
            ok = c1.open(gipa) && c1.open_pipeline_cache(fs, "cache/pipelines");
            c1.set_spec_pipelines(ngb::pgraph::SpecPipelines::Sync);
            for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
                Image i;
                ok = ok && ngbt_nv::run(s, c1, &i);
            }
            built = c1.pipeline_stats().spec_built;
            cold_ms = c1.pipeline_stats().spec_compile_ms;
        }   // close() saves pipelines.bin and recipes.bin
        ngb::pgraph::VkNvRenderer c2;
        ok = ok && built > 0 && c2.open(gipa) && c2.open_pipeline_cache(fs, "cache/pipelines");
        c2.wait_pipelines();
        const auto w0 = c2.pipeline_stats();
        for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
            Image i;
            ok = ok && ngbt_nv::run(s, c2, &i);
        }
        const auto w1 = c2.pipeline_stats();
        ok = ok && w0.recipes_loaded == built && w0.prewarmed == built &&
             w1.spec_requested == w0.spec_requested && w1.uber_draws == 0 && w1.ondemand_compiles == 0 &&
             w1.fallback_frames == 0;
        // The blob's contents (lavapipe keeps none) and cache hits (creation feedback) are driver-dependent: printed,
        // not required.
        std::printf("  pipeline cache on disk: %s (recipes %llu, prewarmed %llu, blob %llu bytes, cache hits %llu%s, "
                    "compile %.1f ms cold, %.1f ms warm)\n",
                    ok ? "ok" : "FAIL", (unsigned long long)w0.recipes_loaded, (unsigned long long)w0.prewarmed,
                    (unsigned long long)w0.cache_loaded_bytes, (unsigned long long)w0.cache_hits,
                    w0.feedback ? "" : ", no creation feedback", cold_ms, w0.spec_compile_ms);
        if (!ok) ++failed;
        {   // Bump twin (rc11): with async uber twins a bump draw whose twin is still compiling goes through the
            // ordinary pipelines (not skipped, no wait for the twin); the twin is recorded as a recipe, so the next
            // launch's prewarm builds it and the first bump draw is already offset.
            ngb::gfx::MemFileSystem bfs;
            bool bok = true;
            auto bumped = [](const Image& i) { return i.w > 21 && i.px(21, 15)[0] == 0x30 && i.px(9, 15)[1] == 0xFF; };
            std::uint64_t fb = 0;
            {
                ngb::pgraph::VkNvRenderer b1;
                bok = b1.open(gipa) && b1.open_pipeline_cache(bfs, "cache/pipelines");
                b1.set_spec_pipelines(ngb::pgraph::SpecPipelines::Async);
                b1.set_async_uber(true);
                Image i1, i2;
                ngbt_nv::Stream s1 = ngbt_nv::scene_bumpenv(true), s2 = ngbt_nv::scene_bumpenv(true);
                bok = bok && ngbt_nv::run(s1, b1, &i1);
                fb = b1.pipeline_stats().bump_fallback_draws;
                // Not ready: the checker undistorted (the project2d image); ready already: bumped.
                bok = bok && (fb > 0 ? (i1.w > 21 && i1.px(21, 15)[0] == 0xE0) : bumped(i1));
                b1.wait_pipelines();
                bok = bok && ngbt_nv::run(s2, b1, &i2) && bumped(i2) && b1.pipeline_stats().bump_fallback_draws == fb &&
                      b1.pipeline_stats().skipped_draws == 0;
            }
            ngb::pgraph::VkNvRenderer b2;
            bok = bok && b2.open(gipa);
            b2.set_spec_pipelines(ngb::pgraph::SpecPipelines::Async);
            b2.set_async_uber(true);
            bok = bok && b2.open_pipeline_cache(bfs, "cache/pipelines");
            b2.wait_pipelines();
            Image i3;
            ngbt_nv::Stream s3 = ngbt_nv::scene_bumpenv(true);
            bok = bok && ngbt_nv::run(s3, b2, &i3) && bumped(i3);
            const auto bs = b2.pipeline_stats();
            bok = bok && bs.bump_prewarmed == 1 && bs.bump_fallback_draws == 0 && bs.skipped_draws == 0;
            std::printf("  bump twin: fallback while compiling, prewarmed on the next launch: %s (fallback draws %llu, "
                        "prewarmed %llu)\n", bok ? "ok" : "FAIL", (unsigned long long)fb, (unsigned long long)bs.bump_prewarmed);
            if (!bok) ++failed;
        }
        {   // rc11 demand promotion: on a cold driver cache with a known recipe list every twin is queued at load
            // (early twins). A draw that does not wait (DrawWait::Skip) and whose twin is late in that queue moves it to
            // the front: it is built after at most the builds in flight, not after the whole queue.
            const double delay = 25.0;
            ngb::pgraph::VkNvRenderer d2;
            bool dok = d2.open(gipa);
            d2.set_spec_pipelines(ngb::pgraph::SpecPipelines::Async);
            d2.set_async_uber(true);
            d2.set_draw_wait(ngb::pgraph::VkNvRenderer::DrawWait::Skip);
            d2.set_test_compile_delay_ms(delay);
            dok = dok && d2.open_pipeline_cache(fs, "cache/pipelines");   // the scenes' recipes saved above
            const std::uint64_t early = d2.pipeline_stats().twins_early;
            std::vector<ngbt_nv::Stream> all = ngbt_nv::all_scenes();
            Image i1;
            dok = dok && early >= 12 && ngbt_nv::run(all.back(), d2, &i1);   // its recipes were recorded last
            const auto t0 = std::chrono::steady_clock::now();
            auto s0 = d2.pipeline_stats();
            while (dok && s0.demand_twins < s0.uber_promoted &&
                   std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                Image i;
                ngbt_nv::Stream again = ngbt_nv::all_scenes().back();
                dok = ngbt_nv::run(again, d2, &i);
                s0 = d2.pipeline_stats();
            }
            const double fifo_ms = static_cast<double>(early) * delay;
            dok = dok && s0.uber_promoted > 0 && s0.demand_twins >= s0.uber_promoted && s0.demand_max_ms < 0.5 * fifo_ms &&
                  s0.draw_wait_timeouts == 0;
            d2.set_test_compile_delay_ms(0.0);
            d2.wait_pipelines();
            std::printf("  demand promotion (cold cache, %llu early twins, %.0f ms builds): %s (promoted %llu, demand max "
                        "%.1f ms, whole queue %.0f ms)\n", (unsigned long long)early, delay, dok ? "ok" : "FAIL",
                        (unsigned long long)s0.uber_promoted, s0.demand_max_ms, fifo_ms);
            if (!dok) ++failed;
        }
        std::printf("  prewarm A/B (synthetic scenes): cold run %llu on-demand compiles, warm run %llu (uber draws 0, prewarm %.1f ms)\n",
                    (unsigned long long)built, (unsigned long long)w1.ondemand_compiles, w0.prewarm_ms);
        // Prewarm schedule (Q-02): synthetic recipe files built from the recipes the scenes saved. Most-used first, a bounded
        // batch per frame, bad records and bad files skipped, on-demand compiles of a prewarmed pipeline gone.
        {
            std::vector<std::vector<std::uint8_t>> good;   // request bytes of the saved recipes
            std::size_t req_bytes = 0;
            {   // rc10: recipes.bin sits beside the epoch directories (driver- and build-independent)
                ngb::gfx::BlobCache st(fs, "cache/pipelines/recipes.bin", ngb::gfx::CacheKind::Recipes, 1u << 28);
                ok = ok && st.load().status == ngb::gfx::LoadReport::Status::Ok;
                std::uint32_t uses_seen = 0;
                for (const auto& k : st.keys_lru_first()) {
                    const auto* r = st.peek(k);
                    std::vector<std::uint8_t> req;
                    std::uint32_t u = 0;
                    req_bytes = r->size() - 4;
                    if (ngb::gfx::split_recipe_uses(*r, req_bytes, &req, &u)) { good.push_back(req); uses_seen += u; }
                }
                ok = ok && uses_seen > 0;   // the cold run counted draws per recipe
            }
            std::vector<std::pair<ngb::gfx::Key128, std::vector<std::uint8_t>>> recs;
            for (std::size_t i = 0; i < good.size(); ++i) {
                auto rec = ngb::gfx::recipe_with_uses(good[i], static_cast<std::uint32_t>(i * 3 % 7));
                recs.emplace_back(ngb::gfx::key128(good[i].data(), good[i].size()), rec);
            }
            const std::size_t nbad = 3;
            std::vector<std::uint8_t> shortrec(req_bytes / 2, 7), junk(req_bytes, 0xFF), longrec(req_bytes + 9, 1);
            recs.emplace_back(ngb::gfx::key128("bad1", 4), shortrec);
            recs.emplace_back(ngb::gfx::key128("bad2", 4), junk);
            recs.emplace_back(ngb::gfx::key128("bad3", 4), longrec);
            fs.write_file("ship/recipes.bin", ngb::gfx::encode_cache_file(ngb::gfx::CacheKind::Recipes, recs));
            ngb::gfx::PrewarmLimits lim;
            lim.max_per_frame = 2;
            lim.max_inflight = 3;
            lim.budget_ms = 1e9;
            ngb::pgraph::VkNvRenderer p;
            bool pok = !good.empty() && p.open(gipa);
            p.set_prewarm_limits(lim);
            pok = pok && p.add_prewarm_recipes(fs, "ship/recipes.bin") == good.size();
            std::uint64_t frames = 0, prev = p.pipeline_stats().prewarm_released, max_step = 0;
            while (pok && p.prewarm_pending() > 0 && frames < 10000) {
                p.prewarm_tick();
                const auto st = p.pipeline_stats();
                max_step = std::max(max_step, st.prewarm_released - prev);
                prev = st.prewarm_released;
                ++frames;
                std::this_thread::sleep_for(std::chrono::milliseconds(3));   // a frame: the worker compiles meanwhile
            }
            p.wait_pipelines();
            const auto ps = p.pipeline_stats();
            pok = pok && ps.prewarmed == good.size() && ps.recipes_skipped == nbad && max_step <= lim.max_per_frame &&
                  ps.prewarm_max_batch <= lim.max_per_frame && frames > 1 && ps.ondemand_compiles == 0;
            // A draw after the prewarm: no on-demand compile for what the list covered.
            std::uint64_t od = 0;
            for (ngbt_nv::Stream& sc : ngbt_nv::all_scenes()) {
                Image i;
                pok = pok && ngbt_nv::run(sc, p, &i);
            }
            od = p.pipeline_stats().ondemand_compiles;
            pok = pok && od == 0 && p.pipeline_stats().uber_draws == 0;
            std::printf("  prewarm from a recipe list: %s (%llu recipes in %llu frames, max %llu per frame, %llu bad skipped, "
                        "on-demand after %llu)\n", pok ? "ok" : "FAIL", (unsigned long long)ps.prewarmed,
                        (unsigned long long)frames, (unsigned long long)max_step, (unsigned long long)ps.recipes_skipped,
                        (unsigned long long)od);
            if (!pok) ++failed;
            // A corrupt recipe list is skipped as a whole and the renderer keeps working.
            std::vector<std::uint8_t> raw;
            fs.read_file("ship/recipes.bin", &raw, 1u << 30);
            for (std::size_t i = 40; i < raw.size(); i += 5) raw[i] ^= 0x5A;
            fs.write_file("ship/bad.bin", raw);
            ngb::pgraph::VkNvRenderer q;
            bool qok = q.open(gipa) && q.add_prewarm_recipes(fs, "ship/bad.bin") == 0 &&
                       q.add_prewarm_recipes(fs, "ship/missing.bin") == 0 && q.pipeline_stats().prewarmed == 0;
            q.wait_pipelines();
            std::printf("  corrupt recipe list skipped: %s\n", qok ? "ok" : "FAIL");
            if (!qok) ++failed;
        }
        {   // rc10: the recipes survive a new epoch (driver, firmware or shader update), the visible prewarm phase builds
            // them all before the first draw, records them, and the next launch on the same driver has nothing to show.
            // An open/close with no draw never rewrites the list (rc9 console: an early exit wrote an empty one).
            std::vector<std::uint8_t> before;
            bool rok = fs.read_file("cache/pipelines/recipes.bin", &before, 1u << 30) && !before.empty();
            ngb::gfx::MemFileSystem fs2;   // a console after an update: the list, no blob, no prewarmed.bin
            fs2.make_dirs("cache/pipelines");
            fs2.write_file("cache/pipelines/recipes.bin", before);
            fs2.make_dirs("cache/pipelines/" + std::string(64, 'a'));   // the previous build's epoch: pruned at open
            {
                ngb::pgraph::VkNvRenderer e0;
                e0.set_spec_pipelines(ngb::pgraph::SpecPipelines::Off);   // nothing built, nothing drawn
                rok = rok && e0.open(gipa) && e0.open_pipeline_cache(fs2, "cache/pipelines");
            }
            std::vector<std::uint8_t> after;
            rok = rok && fs2.read_file("cache/pipelines/recipes.bin", &after, 1u << 30) && after == before;
            rok = rok && fs2.list_dir("cache/pipelines").size() == 2;   // recipes.bin + this build's epoch
            ngb::pgraph::VkNvRenderer ph;
            rok = rok && ph.open(gipa);
            ph.set_async_uber(true);
            ph.set_prewarm_phase_min(1);
            rok = rok && ph.open_pipeline_cache(fs2, "cache/pipelines") && ph.pipeline_stats().recipes_loaded == built;
            const std::size_t n = rok ? ph.begin_prewarm_phase(1) : 0;
            ngb::pgraph::VkNvRenderer::PrewarmPhase pp = ph.prewarm_phase();
            const bool estimated = pp.eta_ms > 0 && pp.threads == 2 && pp.total >= n;
            for (int i = 0; i < 20000 && !(pp = ph.prewarm_phase()).finished; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            ph.end_prewarm_phase(false);
            pp = ph.prewarm_phase();
            rok = rok && n > 0 && n <= built && estimated && pp.finished && !pp.skipped && pp.done == pp.total && !pp.active;
            for (ngbt_nv::Stream& sc : ngbt_nv::all_scenes()) {
                Image i;
                rok = rok && ngbt_nv::run(sc, ph, &i);
            }
            const auto phs = ph.pipeline_stats();
            rok = rok && phs.ondemand_compiles == 0 && phs.skipped_draws == 0;
            ph.close();
            ngb::pgraph::VkNvRenderer again;
            again.set_prewarm_phase_min(1);
            rok = rok && again.open(gipa) && again.open_pipeline_cache(fs2, "cache/pipelines");
            const std::size_t n2 = rok ? again.begin_prewarm_phase(1) : 1;
            const auto pa = again.prewarm_phase();
            rok = rok && n2 == 0 && pa.recipes_resumed > 0 && pa.recipes_resumed <= built;
            again.wait_pipelines();
            std::printf("  prewarm phase: %s (%llu recipes, %llu builds, %.0f ms, 2 threads, on-demand after %llu; next launch "
                        "resumes %llu, shows nothing)\n", rok ? "ok" : "FAIL", (unsigned long long)n,
                        (unsigned long long)pp.total, pp.elapsed_ms, (unsigned long long)phs.ondemand_compiles,
                        (unsigned long long)pa.recipes_resumed);
            if (!rok) ++failed;
            // rc10.1 portability: the list was recorded at 1x (the Mac harness); a console with MSAA set before the cache
            // opens prewarms at its own sample count, so its draws find every pipeline built (rc10 console: the phase built
            // at 1x before the settings applied 2x, 342 on-demand compiles). The next launch at that count resumes, and a
            // later MSAA change queues the list again in the background.
            ngb::gfx::MemFileSystem fs3;
            fs3.make_dirs("cache/pipelines");
            fs3.write_file("cache/pipelines/recipes.bin", before);
            ngb::gfx::NvQuality ms4;
            ms4.msaa = 4;
            ngb::pgraph::VkNvRenderer mp;
            bool mok = mp.open(gipa);
            mp.set_async_uber(true);
            mp.set_prewarm_phase_min(1);
            if (mok) mp.set_quality(ms4);
            const int msn = mok ? mp.samples() : 1;
            mok = mok && mp.open_pipeline_cache(fs3, "cache/pipelines");
            const std::size_t mn = mok ? mp.begin_prewarm_phase(1) : 0;
            ngb::pgraph::VkNvRenderer::PrewarmPhase mpp = mp.prewarm_phase();
            for (int i = 0; i < 20000 && !(mpp = mp.prewarm_phase()).finished; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            mp.end_prewarm_phase(false);
            for (ngbt_nv::Stream& sc : ngbt_nv::all_scenes()) {
                Image i;
                mok = mok && ngbt_nv::run(sc, mp, &i);
            }
            const auto mps = mp.pipeline_stats();
            mok = mok && mn > 0 && mps.ondemand_compiles == 0 && mps.skipped_draws == 0 && mps.prewarm_requeues == 0;
            mp.close();
            // Next launch at the MSAA the phase built: nothing to show (prewarmed.bin names the 4x builds, the list 1x).
            ngb::pgraph::VkNvRenderer mp2;
            mp2.set_prewarm_phase_min(1);
            mp2.set_async_uber(true);
            bool m2ok = mp2.open(gipa);
            if (m2ok) mp2.set_quality(ms4);
            mp2.set_prewarm_also_samples({1, 4});   // the other preset's count goes on the background schedule
            m2ok = m2ok && mp2.open_pipeline_cache(fs3, "cache/pipelines") && mp2.begin_prewarm_phase(1) == 0;
            mok = mok && m2ok;
            mp2.wait_pipelines();
            mp2.prewarm_tick();   // the list is done at 4x: the 1x builds are queued now
            mp2.wait_pipelines();
            const auto mps2 = mp2.pipeline_stats();
            mok = mok && (msn == 1 || mps2.prewarm_other_samples >= mn);   // the card list holds the 4x records too
            // Back to 1x mid-game: every recipe goes back on the schedule; once it drains, no draw compiles.
            ngb::gfx::NvQuality one;
            one.msaa = 1;
            mp2.set_quality(one);
            const auto rq = mp2.pipeline_stats();
            for (int i = 0; i < 20000 && mp2.prewarm_pending() > 0; ++i) mp2.prewarm_tick();
            mp2.wait_pipelines();
            for (ngbt_nv::Stream& sc : ngbt_nv::all_scenes()) {
                Image i;
                mok = mok && ngbt_nv::run(sc, mp2, &i);
            }
            const auto rq1 = mp2.pipeline_stats();
            // Built ahead at 1x: the requeue after the switch finds nothing new to build.
            const bool requeued = msn == 1 || (rq.prewarm_requeues == 1 && rq1.ondemand_compiles == mps2.ondemand_compiles &&
                                               rq1.spec_requested == mps2.spec_requested);
            mok = mok && requeued;
            std::printf("  prewarm at the console's MSAA: %s (%dx, %zu recipes recorded at 1x, on-demand after %llu; 1x again: "
                        "requeued %llu, on-demand %llu; next launch shows nothing)\n", mok ? "ok" : "FAIL", msn, mn,
                        (unsigned long long)mps.ondemand_compiles, (unsigned long long)rq.prewarm_requeues,
                        (unsigned long long)(rq1.ondemand_compiles - mps2.ondemand_compiles));
            if (!mok) ++failed;
            // Stable 30 (NvQuality::keep_other_msaa_warm): recipes first drawn after the other-count prewarm was queued get
            // their twin at the other count too, so an MSAA step later in the session compiles nothing. Without the
            // flag the queue is one shot (as before) and the renderer says the other count is not current.
            for (const bool keep : {false, true}) {
                ngb::gfx::MemFileSystem fs4;
                fs4.make_dirs("cache/pipelines");
                ngb::gfx::NvQuality ms;
                ms.msaa = 4;
                ms.keep_other_msaa_warm = keep;
                ngb::pgraph::VkNvRenderer kw;
                bool kok = kw.open(gipa);
                kw.set_async_uber(true);
                if (kok) kw.set_quality(ms);
                const int ksn = kok ? kw.samples() : 1;
                kw.set_prewarm_also_samples({1, 4});
                kok = kok && kw.open_pipeline_cache(fs4, "cache/pipelines");
                std::vector<ngbt_nv::Stream> scenes = ngbt_nv::all_scenes();
                auto settle = [&kw] {
                    for (int i = 0; i < 20000; ++i) {
                        kw.wait_pipelines();
                        kw.prewarm_tick();
                        if (kw.prewarm_pending() == 0 && i > 2) break;
                    }
                    kw.wait_pipelines();
                    kw.prewarm_tick();
                };
                for (std::size_t k = 0; k < scenes.size() / 2; ++k) {
                    Image i;
                    kok = kok && ngbt_nv::run(scenes[k], kw, &i);
                }
                settle();   // the one-shot queue: the first half's recipes at 1x
                const auto k1 = kw.pipeline_stats();
                for (std::size_t k = scenes.size() / 2; k < scenes.size(); ++k) {
                    Image i;
                    kok = kok && ngbt_nv::run(scenes[k], kw, &i);
                }
                settle();
                const auto k2 = kw.pipeline_stats();
                ngb::gfx::NvQuality one = ms;
                one.msaa = 1;
                kw.set_quality(one);
                settle();
                const auto k3 = kw.pipeline_stats();
                for (ngbt_nv::Stream& sc : scenes) {
                    Image i;
                    kok = kok && ngbt_nv::run(sc, kw, &i);
                }
                const auto k4 = kw.pipeline_stats();
                // keep: current after the second half and nothing compiles on demand after the step; not keep: stale.
                const bool grew = k2.recipes_known > k1.recipes_known;
                bool want = kok;
                if (ksn > 1 && grew) {
                    want = want && (keep ? k2.prewarm_other_ready == 1 && k4.ondemand_compiles == k3.ondemand_compiles
                                         : k2.prewarm_other_ready == 0);
                }
                std::printf("  other MSAA count kept warm (%s): %s (%dx, recipes %llu -> %llu, ready %llu -> %llu, on-demand after "
                            "the step %llu)\n", keep ? "on" : "off", want ? "ok" : "FAIL", ksn,
                            (unsigned long long)k1.recipes_known, (unsigned long long)k2.recipes_known,
                            (unsigned long long)k1.prewarm_other_ready, (unsigned long long)k2.prewarm_other_ready,
                            (unsigned long long)(k4.ondemand_compiles - k3.ondemand_compiles));
                if (!want) ++failed;
                kw.close();
            }
        }
        // Damaged cache files (truncated, flipped bytes, garbage, version header changed): the renderer must open,
        // ignore them and still draw correctly.
        for (int mode = 0; mode < 3; ++mode) {
            std::vector<std::string> files;
            for (const std::string& e : fs.list_dir("cache/pipelines")) {
                if (e == "recipes.bin") {
                    files.push_back("cache/pipelines/recipes.bin");
                    continue;
                }
                for (const std::string& f : fs.list_dir("cache/pipelines/" + e)) files.push_back("cache/pipelines/" + e + "/" + f);
            }
            for (const std::string& f : files) {
                std::vector<std::uint8_t> d;
                if (!fs.read_file(f, &d, 1u << 30) || d.empty()) continue;
                if (mode == 0) d.resize(d.size() / 2 + 1);
                else if (mode == 1) for (std::size_t i = 0; i < d.size(); i += 7) d[i] ^= 0xA5;
                else for (std::size_t i = 0; i < 16 && i < d.size(); ++i) d[i] = static_cast<std::uint8_t>(0xFF - i);   // header
                fs.write_file(f, d);
            }
            ngb::pgraph::VkNvRenderer c3;
            bool dok = !files.empty() && c3.open(gipa) && c3.open_pipeline_cache(fs, "cache/pipelines");
            c3.wait_pipelines();
            Image di, dg;
            ngbt_nv::Stream ds = ngbt_nv::scene_ff_light();
            dok = dok && ngbt_nv::run(ds, c3, &di) && read_scene_golden(ds.name, &dg) && compare_images(di, dg, nullptr, 2).over_tolerance == 0;
            std::printf("  damaged pipeline cache (%s): %s (recipes loaded %llu)\n",
                        mode == 0 ? "truncated" : mode == 1 ? "flipped bytes" : "bad header", dok ? "ok" : "FAIL",
                        (unsigned long long)c3.pipeline_stats().recipes_loaded);
            if (!dok) ++failed;
        }
    }
    {   // Async uber: nothing is built on the render thread; a draw waits for its twin, then renders as the golden.
        ngb::pgraph::VkNvRenderer au;
        bool aok = au.open(gipa);
        if (aok) {
            au.set_async_uber(true);
            au.set_draw_wait(ngb::pgraph::VkNvRenderer::DrawWait::Skip);   // the skip path itself (rc7 default: Critical)
            Image i0, i1, g;
            ngbt_nv::Stream s0 = ngbt_nv::scene_ff_light();
            aok = ngbt_nv::run(s0, au, &i0);
            const auto st0 = au.pipeline_stats();
            au.wait_pipelines();
            ngbt_nv::Stream s1 = ngbt_nv::scene_ff_light();
            aok = aok && ngbt_nv::run(s1, au, &i1) && read_scene_golden(s1.name, &g) &&
                  compare_images(i1, g, nullptr, 2).over_tolerance == 0;
            aok = aok && st0.sync_compiles == 0 && au.pipeline_stats().sync_compiles == 0 && st0.skipped_draws > 0 &&
                  au.pipeline_stats().uber_built > 0;
            std::printf("  async uber (skipped %llu, sync compiles %llu, uber built %llu): %s\n",
                        (unsigned long long)st0.skipped_draws, (unsigned long long)au.pipeline_stats().sync_compiles,
                        (unsigned long long)au.pipeline_stats().uber_built, aok ? "ok" : "FAIL");
        }
        if (!aok) ++failed;
    }
    // rc7 DrawWait: with All no draw is skipped on a cold start and the FIRST frame already matches the golden; with
    // Critical only 3D draws (depth test on) may be skipped. The twins build before the specialised pipelines.
    for (auto mode : {ngb::pgraph::VkNvRenderer::DrawWait::All, ngb::pgraph::VkNvRenderer::DrawWait::Critical}) {
        ngb::pgraph::VkNvRenderer dw;
        bool wok = dw.open(gipa);
        if (wok) {
            dw.set_async_uber(true);
            dw.set_draw_wait(mode);
            const bool all = mode == ngb::pgraph::VkNvRenderer::DrawWait::All;
            for (ngbt_nv::Stream s0 : {ngbt_nv::scene_ff_light(), ngbt_nv::scene_depth_stencil()}) {
                Image i0, g;
                wok = wok && ngbt_nv::run(s0, dw, &i0);
                const auto st = dw.pipeline_stats();
                // rc9: on a slow compiler (lavapipe) the frame's 400 ms wait budget can run out; every skip is then a
                // counted timeout, and the golden check applies when none happened.
                if (all) wok = wok && st.skipped_draws == st.draw_wait_timeouts &&
                               (st.draw_wait_timeouts > 0 || (read_scene_golden(s0.name, &g) &&
                                                              compare_images(i0, g, nullptr, 2).over_tolerance == 0));
                wok = wok && st.sync_compiles == 0 && (!all || st.draw_waits > 0);
                // rc9: one frame's waits stay within the frame budget (a few ms of scheduling slack).
                wok = wok && st.draw_wait_frame_max_ms <= ngb::pgraph::VkNvRenderer::kDrawWaitFrameCapMs + 50.0;
                std::printf("  draw wait %s %s (skipped %llu, waits %llu, wait max %.1f ms): %s\n", all ? "all" : "critical",
                            s0.name.c_str(), (unsigned long long)st.skipped_draws, (unsigned long long)st.draw_waits,
                            st.draw_wait_max_ms, wok ? "ok" : "FAIL");
            }
        }
        if (!wok) ++failed;
    }
    vk.set_spec_pipelines(ngb::pgraph::SpecPipelines::Async);
    // Readback-free present (slice 2d): snapshots of the presented surface, read back only here to check them.
    for (ngbt_nv::Stream s : {ngbt_nv::scene_depth_stencil(), ngbt_nv::scene_mip_yuv()}) {
        ngb::gfx::Kelvin k(vk, &s.ram);
        Image img, gold;
        bool got = false;
        std::uint64_t seq = 0;
        k.set_present([&](const NvSurface& surf) {
            ngb::pgraph::GpuFrame f;
            got = vk.snapshot(surf, &f) && f.layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && f.w == ngbt_nv::kW &&
                  vk.read_snapshot(f, &img);
            seq = f.seq;
        });
        for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
        std::vector<std::uint8_t> bytes;
        const bool ok = got && seq > 0 && read_file_bytes("../gfx/golden/" + s.name + ".pam", &bytes) &&
                        decode_pam(bytes, &gold) && compare_images(img, gold, nullptr, 2).over_tolerance == 0;
        std::printf("  snapshot %s: %s\n", s.name.c_str(), ok ? "ok" : "FAIL");
        if (!ok) ++failed;
    }
    // F2 internal resolution: every scene at 2x, box-downscaled to 1x, against the 1x CPU goldens (edges may differ by a
    // sub-pixel of coverage, so a looser tolerance and a pixel budget). Then anisotropy 16 on the mipmapped scene.
    {
        ngb::gfx::NvQuality q;
        q.scale = 2.0;
        vk.set_quality(q);
        for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
            if (!s.scale_check) continue;
            Image img, gold;
            std::vector<std::uint8_t> bytes;
            const bool got = ngbt_nv::run(s, vk, &img);
            bool ok = got && img.w == 2 * ngbt_nv::kW && img.h == 2 * ngbt_nv::kH &&
                      read_file_bytes("../gfx/golden/" + s.name + ".pam", &bytes) && decode_pam(bytes, &gold);
            CompareResult cr;
            if (ok) {
                cr = compare_images(box_downscale(img, 2), gold, nullptr, 24);
                ok = !cr.size_mismatch && cr.over_tolerance <= static_cast<std::size_t>(ngbt_nv::kW * ngbt_nv::kH / 20);
            }
            std::printf("  2x %s: %s (%dx%d, max delta %d, pixels over 24: %zu)\n", s.name.c_str(), ok ? "ok" : "FAIL",
                        img.w, img.h, cr.max_delta, cr.over_tolerance);
            if (!ok) ++failed;
        }
        // MSAA 4x: the same scenes, resolved at the flip; interiors unchanged, edges smoothed (pixel budget).
        q.scale = 1.0;
        q.msaa = 4;
        vk.set_quality(q);
        for (ngbt_nv::Stream& s : ngbt_nv::all_scenes()) {
            if (!s.scale_check) continue;
            Image img, gold;
            std::vector<std::uint8_t> bytes;
            bool ok = ngbt_nv::run(s, vk, &img) && read_file_bytes("../gfx/golden/" + s.name + ".pam", &bytes) &&
                      decode_pam(bytes, &gold);
            CompareResult cr;
            if (ok) {
                cr = compare_images(img, gold, nullptr, 24);
                ok = !cr.size_mismatch && cr.over_tolerance <= static_cast<std::size_t>(ngbt_nv::kW * ngbt_nv::kH / 20);
            }
            std::printf("  msaa %dx %s: %s (max delta %d, pixels over 24: %zu)\n", vk.samples(), s.name.c_str(),
                        ok ? "ok" : "FAIL", cr.max_delta, cr.over_tolerance);
            if (!ok) ++failed;
        }
        q.msaa = 1;
        q.anisotropy = 16;
        vk.set_quality(q);
        ngbt_nv::Stream s = ngbt_nv::scene_mip_yuv();
        Image img, gold;
        std::vector<std::uint8_t> bytes;
        const bool ok = ngbt_nv::run(s, vk, &img) && read_file_bytes("../gfx/golden/" + s.name + ".pam", &bytes) &&
                        decode_pam(bytes, &gold) && !compare_images(img, gold, nullptr, 2).size_mismatch;
        std::printf("  anisotropy 16 (device max %.0f): %s\n", vk.max_anisotropy(), ok ? "ok" : "FAIL");
        if (!ok) ++failed;
        vk.set_quality(ngb::gfx::NvQuality());
    }
    // Every renderer-facing knob changes its pipeline state or pass (Q-05): internal resolution -> the target image size,
    // MSAA -> the sample count of the targets, anisotropy -> a different sampler on linear-mipmapped textures only, texture
    // detail -> the image (next case). Bloom, shadows and post-processing are not renderer knobs (docs/perf/QUALITY_KNOBS.md).
    {
        auto linear_mip = []() {
            ngbt_nv::Stream s = ngbt_nv::scene_mip_yuv();
            for (auto& mp : s.m)
                if (mp.first == 0x1B14 && mp.second == 0x01030000) mp.second = 0x02060000;   // linear min, linear between levels
            return s;
        };
        ngb::gfx::NvQuality q;
        vk.set_quality(q);
        Image a;
        ngbt_nv::Stream s0 = linear_mip();
        const bool r0 = ngbt_nv::run(s0, vk, &a);
        const std::uint64_t base_samplers = vk.sampler_variants();
        q.anisotropy = 8;
        vk.set_quality(q);
        Image b;
        ngbt_nv::Stream s1 = linear_mip();
        const bool r1 = ngbt_nv::run(s1, vk, &b);
        const bool aniso_ok = r0 && r1 && vk.max_anisotropy() >= 8.0f && vk.sampler_variants() > base_samplers;
        q.anisotropy = 1;
        q.scale = 2.0;
        vk.set_quality(q);
        Image c;
        ngbt_nv::Stream s2 = ngbt_nv::scene_mip_yuv();
        const bool scale_ok = ngbt_nv::run(s2, vk, &c) && c.w == 2 * a.w && c.h == 2 * a.h;
        q.scale = 1.0;
        q.msaa = 4;
        vk.set_quality(q);
        const bool msaa_ok = vk.samples() == 4 || vk.samples() == 2;   // the highest count the device offers up to 4
        q.msaa = 1;
        vk.set_quality(q);
        const bool msaa_off = vk.samples() == 1;
        std::printf("  knobs change state (aniso sampler %s, scale %s, msaa %s, off %s): %s\n", aniso_ok ? "yes" : "NO",
                    scale_ok ? "yes" : "NO", msaa_ok ? "yes" : "NO", msaa_off ? "yes" : "NO",
                    aniso_ok && scale_ok && msaa_ok && msaa_off ? "ok" : "FAIL");
        if (!(aniso_ok && scale_ok && msaa_ok && msaa_off)) ++failed;
        vk.set_quality(ngb::gfx::NvQuality());
    }
    // The title's own mip LOD bias (SET_TEXTURE_FILTER bits 0-12) reaches the sampler: -1 reads the sharper level, +1 the
    // blurrier one, as the CPU reference does (nv_lod_bias). Skipped, with a line, where the device has no LOD bias.
    {
        vk.set_quality(ngb::gfx::NvQuality());
        Image img;
        ngbt_nv::Stream s = ngbt_nv::scene_lod_bias();
        const bool ran = ngbt_nv::run(s, vk, &img);
        const bool ok = ran && img.px(5, 5)[1] == 0xE0 && img.px(17, 5)[0] == 0xE0 && img.px(29, 5)[2] == 0xE0 &&
                        img.px(9, 21)[0] == 0xE0;
        std::printf("  title lod bias (nv_lod_bias): %s\n", ok ? "ok" : "FAIL");
        if (!ok) ++failed;
    }
    // Texture-detail knob (Q-05): a positive mip LOD bias changes the sampler, so the 1:1 quad of nv_mip_yuv (level 0, red)
    // reads level 1 (green), the 2:1 quad (level 1) reads level 2 (blue); the unmipmapped YUV quad does not move; bias 0 is
    // the default image. A device or portability layer without a mip LOD bias keeps the bias at zero and the case says so.
    {
        auto run_bias = [&](float bias, Image* img) {
            ngb::gfx::NvQuality q;
            q.lod_bias = bias;
            vk.set_quality(q);
            ngbt_nv::Stream s = ngbt_nv::scene_mip_yuv();
            return ngbt_nv::run(s, vk, img);
        };
        Image base, b1, b2, b0;
        const bool ran = run_bias(0.0f, &base) && run_bias(1.0f, &b1) && run_bias(2.0f, &b2) && run_bias(0.0f, &b0);
        auto same = [](const Image& a, const Image& b, int x, int y) {
            return std::memcmp(a.px(x, y), b.px(x, y), 4) == 0;
        };
        auto same_at = [](const Image& a, int ax, int ay, const Image& b, int bx, int by) {
            return std::memcmp(a.px(ax, ay), b.px(bx, by), 4) == 0;
        };
        const bool conds[] = {
            ran && b0.rgba == base.rgba,                                  // back to zero: the same image
            !same(base, b1, 10, 10) && same_at(b1, 10, 10, base, 26, 6),         // 1:1 quad: level 0 -> level 1 (the 2:1 quad's colour)
            !same(base, b1, 26, 6) && same_at(b1, 26, 6, base, 36, 4),         // 2:1 quad: level 1 -> level 2
            same(base, b1, 10, 28) && same(base, b2, 10, 28),            // the unmipmapped quad never moves
            same_at(b2, 26, 6, base, 36, 4) && same_at(b2, 10, 10, base, 36, 4) && !same(b2, base, 10, 10)};   // bias 2 clamps at the last level
        bool ok = true;
        for (std::size_t i = 0; i < sizeof conds / sizeof conds[0]; ++i)
            if (!conds[i]) {
                ok = false;
                std::printf("    texture detail condition %zu failed\n", i);
            }
        std::printf("  texture detail (lod bias, supported %s): %s\n", vk.lod_bias_supported() ? "yes" : "no", ok ? "ok" : "FAIL");
        if (!ok) ++failed;
        // The setting is clamped: a negative request is no bias, and it is stored as the renderer will apply it.
        ngb::gfx::NvQuality q;
        q.lod_bias = -3.0f;
        vk.set_quality(q);
        const bool clamp_ok = vk.quality().lod_bias == 0.0f;
        q.lod_bias = 9.0f;
        vk.set_quality(q);
        const bool clamp_hi = vk.quality().lod_bias <= 2.0f;
        std::printf("  texture detail clamps: %s\n", clamp_ok && clamp_hi ? "ok" : "FAIL");
        if (!(clamp_ok && clamp_hi)) ++failed;
        vk.set_quality(ngb::gfx::NvQuality());
    }
    // Draw-path caches (#86): descriptor sets keyed by (view, sampler) and the deduplicated combiner UBO slot must
    // never hand a draw another draw's texture or state. Alternating textures and combiner states, a repeat that hits
    // the cache, then a target resize (destroy_image: view handles may be reused) and the same draws again; every
    // frame must match the CPU reference.
    {
        auto solid = [](std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint64_t id) {
            auto t = std::make_shared<NvTexture>();
            t->w = t->h = 4;
            for (int i = 0; i < 16; ++i) t->rgba.insert(t->rgba.end(), {r, g, b, 255});
            t->hash = id;
            return std::shared_ptr<const NvTexture>(t);
        };
        const auto ta = solid(255, 0, 0, 0xA11CEull), tb = solid(0, 0, 255, 0xB0Bull);
        auto quad = [](int sw, int sh, int x0, int y0, int x1, int y1) {
            auto v = [&](int x, int y, float u, float t) {
                NvVertex n;
                n.pos[0] = 2.0f * x / sw - 1.0f;
                n.pos[1] = 2.0f * y / sh - 1.0f;
                n.v0[0] = 0.0f;
                n.v0[1] = 1.0f;
                n.v0[2] = 0.0f;
                n.t[0][0] = u;
                n.t[0][1] = t;
                n.t[0][3] = 1.0f;
                return n;
            };
            return std::vector<NvVertex>{v(x0, y0, 0, 0), v(x1, y0, 1, 0), v(x1, y1, 1, 1),
                                         v(x0, y0, 0, 0), v(x1, y1, 1, 1), v(x0, y1, 0, 1)};
        };
        auto state = [](const std::shared_ptr<const NvTexture>& t, bool from_texture) {
            NvDrawState st;
            st.stages[0].mode = NvTexMode::Project2D;
            st.stages[0].tex = t;
            st.combiner.num_stages = 1;
            st.combiner.fin.a = st.combiner.fin.b = st.combiner.fin.c = st.combiner.fin.e = st.combiner.fin.f = Input{};
            st.combiner.fin.d = Input{from_texture ? Reg::T0 : Reg::V0, Map::UnsignedIdentity, Chan::Rgb};
            st.combiner.fin.g = Input{Reg::V0, Map::UnsignedIdentity, Chan::Alpha};
            return st;
        };
        NvCpuRenderer cpu;
        bool ok = true;
        for (int w : {32, 48}) {   // the second size recreates the target: destroy_image clears the set caches
            NvSurface s;
            s.color_offset = 0x7000;
            s.w = w;
            s.h = 16;
            for (NvRenderer* r : {static_cast<NvRenderer*>(&vk), static_cast<NvRenderer*>(&cpu)}) {
                r->clear(s, IRect{0, 0, s.w, s.h}, Vec4{0, 0, 0, 1}, 0xF);
                r->draw(s, state(ta, true), quad(s.w, s.h, 0, 0, 8, 8));
                r->draw(s, state(tb, true), quad(s.w, s.h, 8, 0, 16, 8));
                r->draw(s, state(ta, false), quad(s.w, s.h, 16, 0, 24, 8));   // same set as draw 1, other UBO state
                r->draw(s, state(ta, true), quad(s.w, s.h, 0, 8, 8, 16));     // set and state of draw 1 again
                r->draw(s, state(tb, true), quad(s.w, s.h, 8, 8, 16, 16));
            }
            Image a, b;
            const bool same = vk.read(s, &a) && cpu.read(s, &b) && compare_images(a, b, nullptr, 2).over_tolerance == 0;
            if (!same) write_file_bytes("vk-draw-cache.png", encode_png(a));
            ok = ok && same;
        }
        ok = ok && vk.descriptor_set_reuses() > 0;
        std::printf("  draw-path caches (sets, combiner state, target resize): %s\n", ok ? "ok" : "FAIL");
        if (!ok) ++failed;
        // Memory (amendment 10): a draw larger than the initial vertex ring grows it and still matches the CPU
        // reference; with a tiny budget, a target unused for two flips is evicted while the presented one stays.
        {
            NvSurface big;
            big.color_offset = 0x9000;
            big.w = 64;
            big.h = 48;
            std::vector<NvVertex> many;
            for (int k = 0; k < 8000; ++k) {   // 8000 copies of one quad: 48k vertices, about 5.6 MB
                const auto q = quad(big.w, big.h, 8, 8, 40, 30);
                many.insert(many.end(), q.begin(), q.end());
            }
            const std::uint64_t grows0 = vk.work().ring_grows;
            NvCpuRenderer ref;
            for (NvRenderer* r : {static_cast<NvRenderer*>(&vk), static_cast<NvRenderer*>(&ref)}) {
                r->clear(big, IRect{0, 0, big.w, big.h}, Vec4{0, 0, 0, 1}, 0xF);
                r->draw(big, state(ta, true), many);
            }
            Image a, b;
            bool mok = vk.read(big, &a) && ref.read(big, &b) && compare_images(a, b, nullptr, 2).over_tolerance == 0 &&
                       vk.work().ring_grows > grows0;
            vk.set_target_budget(1);
            NvSurface other = big;
            other.color_offset = 0xA000;
            vk.clear(other, IRect{0, 0, other.w, other.h}, Vec4{0, 1, 0, 1}, 0xF);
            const std::uint64_t ev0 = vk.work().targets_evicted;
            Image c;
            for (int f = 0; f < 3; ++f) mok = vk.read(other, &c) && mok;   // `big` unused for three flips
            mok = mok && vk.work().targets_evicted > ev0 && c.w == other.w;
            vk.set_target_budget(192ull << 20);
            std::printf("  memory (ring growth, target eviction): %s (grows %llu, evicted %llu, rings %.1f MiB)\n",
                        mok ? "ok" : "FAIL", static_cast<unsigned long long>(vk.work().ring_grows - grows0),
                        static_cast<unsigned long long>(vk.work().targets_evicted - ev0), vk.ring_bytes() / 1048576.0);
            if (!mok) ++failed;
        }
        // NV097_SET_BLEND_COLOR is not in the pipeline key: it is dynamic state, set when it changes between draws.
        NvSurface s;
        s.color_offset = 0x9000;
        s.w = 24;
        s.h = 8;
        bool bc_ok = true;
        for (NvRenderer* r : {static_cast<NvRenderer*>(&vk), static_cast<NvRenderer*>(&cpu)}) {
            r->clear(s, IRect{0, 0, s.w, s.h}, Vec4{0, 0, 0, 1}, 0xF);
            NvDrawState st = state(ta, false);
            st.combiner.fin.d = Input{Reg::Zero, Map::UnsignedInvert, Chan::Rgb};   // white: the result is the constant
            st.blend.enable = true;
            st.blend.sfactor = 0x8001;   // CONSTANT_COLOR
            st.blend.dfactor = 0x0000;   // ZERO
            const std::uint32_t colors[3] = {0x80FF8040u, 0x8020C0FFu, 0x80FF8040u};
            for (int i = 0; i < 3; ++i) {
                st.blend.color = colors[i];
                r->draw(s, st, quad(s.w, s.h, 8 * i, 0, 8 * i + 8, 8));
            }
        }
        Image a, b;
        bc_ok = vk.read(s, &a) && cpu.read(s, &b) && compare_images(a, b, nullptr, 2).over_tolerance == 0;
        std::printf("  blend constant colour: %s\n", bc_ok ? "ok" : "FAIL");
        if (!bc_ok) ++failed;
    }
    // MEM-7: DXT kept as BC1-3, the byte-budgeted texture cache (cap, LRU, deferred free), staging shrink.
    {
        ngb::pgraph::VkNvRenderer m;
        bool ok = m.open(gipa);
        // BC: the DXT scene samples blocks (it matched the CPU golden above) when the device has BC.
        const std::uint64_t bc0 = m.work().tex_bc;
        ngbt_nv::Stream dx = ngbt_nv::scene_dxt();
        Image di;
        ok = ok && ngbt_nv::run(dx, m, &di) && (!m.texture_bc() || m.work().tex_bc - bc0 == 3);
        std::printf("  dxt as bc (device bc %s): %s (%llu bc textures)\n", m.texture_bc() ? "yes" : "no", ok ? "ok" : "FAIL",
                    (unsigned long long)(m.work().tex_bc - bc0));
        if (!ok) ++failed;
        // The RGBA path (a device without BC, or NGB_PGRAPH_NO_BC): decode on the CPU, upload RGBA through the staging
        // ring. It must match the CPU reference too, including DXT levels with a side below 4.
        {
            ngb::pgraph::VkNvRenderer rg;
            bool rok = rg.open(gipa);
            rg.set_bc_allowed(false);
            const std::uint64_t u0 = rg.work().tex_bc;
            for (ngbt_nv::Stream s : {ngbt_nv::scene_dxt(), ngbt_nv::scene_dxt_small_mips()}) {
                ngb::gfx::NvCpuRenderer cpu;
                Image a, b;
                rok = rok && ngbt_nv::run(s, rg, &a) && ngbt_nv::run(s, cpu, &b) && compare_images(a, b, nullptr, 2).over_tolerance == 0;
                if (!rok) std::printf("    rgba path scene %s differs\n", s.name.c_str());
            }
            rok = rok && rg.work().tex_bc == u0 && !rg.texture_bc();
            std::printf("  dxt through the RGBA upload path matches the reference: %s\n", rok ? "ok" : "FAIL");
            if (!rok) ++failed;
        }
        // Budget: with a 1-byte budget every texture unused for two flips goes; the scenes still match their goldens.
        m.set_texture_budget(1);
        bool bok = true;
        for (int pass = 0; pass < 2; ++pass)
            for (ngbt_nv::Stream s : {ngbt_nv::scene_mip_yuv(), ngbt_nv::scene_dxt(), ngbt_nv::scene_textured_quad()}) {
                Image img, gold;
                std::vector<std::uint8_t> bytes;
                bok = bok && ngbt_nv::run(s, m, &img) && read_file_bytes("../gfx/golden/" + s.name + ".pam", &bytes) &&
                      decode_pam(bytes, &gold) && compare_images(img, gold, nullptr, 2).over_tolerance <= 8;
            }
        const std::uint64_t dev_before = m.device_bytes();
        NvSurface es;
        es.color_offset = 0xB000;
        es.w = es.h = 8;
        Image ei;
        for (int i = 0; i < 3; ++i) {
            m.clear(es, IRect{0, 0, 8, 8}, Vec4{0, 0, 0, 1}, 0xF);
            bok = bok && m.read(es, &ei);
        }
        bok = bok && m.work().textures_evicted > 0 && m.texture_bytes() == 0 && m.device_bytes() <= dev_before &&
              m.work().tex_peak_bytes > 0;
        std::printf("  texture budget: %s (evicted %llu, peak %llu bytes, now %llu, device %llu -> %llu bytes)\n", bok ? "ok" : "FAIL",
                    (unsigned long long)m.work().textures_evicted, (unsigned long long)m.work().tex_peak_bytes,
                    (unsigned long long)m.texture_bytes(), (unsigned long long)dev_before, (unsigned long long)m.device_bytes());
        if (!bok) ++failed;
        // Cap enforcement and LRU order (synthetic 64x64 RGBA8 textures, one colour each, magnified on a quad).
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
            return m.read(s, out);   // a read is a flip for the caches
        };
        {
            m.set_texture_budget(256ull << 20);
            Image o;
            for (int i = 0; i < 4; ++i) draw_tex(solid(0x1000 + i, 8, 1), &o);   // settle: nothing evicted at this budget
            m.set_texture_budget(1);
            for (int i = 0; i < 3; ++i) draw_tex(solid(0x1000, 8, 1), &o);        // everything else goes
            const std::uint64_t one = m.texture_bytes();   // device bytes of one 64x64 texture (driver alignment)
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
            cok = cok && draw_tex(B, &ib);           // B uploaded again, with the right texels
            const bool b_back = m.work().tex_uploads == up0 + 2 && ib.px(8, 8)[0] == 100 && ic.px(8, 8)[0] == 50;
            cok = cok && c_evicted_b && a_kept && b_back && each > 0;
            std::printf("  texture cap + lru: %s (one %llu, each %llu bytes, budget %llu, now %llu; b evicted %d, a kept %d, b back %d)\n",
                        cok ? "ok" : "FAIL", (unsigned long long)one, (unsigned long long)each,
                        (unsigned long long)m.texture_budget(), (unsigned long long)m.texture_bytes(), c_evicted_b, a_kept, b_back);
            if (!cok) ++failed;
            // A frame whose own textures exceed the budget keeps them (soft for that frame); the next frames reclaim.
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
            // Retired images are freed once their batch completed (a read waits for the GPU).
            const bool sok = both && m.texture_bytes() == 0 && m.texture_retired_bytes() == 0 && m.work().tex_peak_bytes > 0;
            std::printf("  texture cap soft within a frame, freed after: %s\n", sok ? "ok" : "FAIL");
            if (!sok) ++failed;
            // Dead first: D's decoded texture is gone (Kelvin replaced it), so D goes before A although A is older.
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
            dok = dok && d_went && a_stays;
            std::printf("  texture eviction dead first: %s (d evicted %d, a kept %d)\n", dok ? "ok" : "FAIL", d_went, a_stays);
            if (!dok) ++failed;
            // Under the budget, a dead entry goes once idle for 30 flips; a live one (A) stays.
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
            gok = gok && held && freed && m.work().tex_uploads == up2;
            std::printf("  texture dead entry freed once idle: %s (held %d, freed %d)\n", gok ? "ok" : "FAIL", held, freed);
            if (!gok) ++failed;
            m.set_texture_budget(256ull << 20);
        }
        // Staging: a 2048x2048 upload grows the staging ring; 130 idle submits later it is back to its start size.
        auto big = std::make_shared<NvTexture>();
        big->w = big->h = 2048;
        big->rgba.assign(2048 * 2048 * 4, 128);
        big->hash = 0xB16ull;
        Image bi;
        const std::uint64_t rings0 = m.ring_bytes();
        bool gok = draw_tex(big, &bi);
        const std::uint64_t rings1 = m.ring_bytes();
        for (int i = 0; i < 130 && gok; ++i) {
            m.clear(es, IRect{0, 0, 8, 8}, Vec4{0, 0, 0, 1}, 0xF);
            gok = m.read(es, &ei);
        }
        gok = gok && rings1 > rings0 && m.work().staging_shrinks > 0 && m.ring_bytes() < rings1;
        std::printf("  staging shrinks after a burst: %s (rings %llu -> %llu -> %llu bytes)\n", gok ? "ok" : "FAIL",
                    (unsigned long long)rings0, (unsigned long long)rings1, (unsigned long long)m.ring_bytes());
        if (!gok) ++failed;
        // rc11 P3 kept staging: three 4 MiB textures in one frame overflow the 4 MiB start ring (2 extra submits); with
        // NGB_PGRAPH_STAGING_KEEP every context grows to the frame's demand, so later frames upload without splitting,
        // and the pixels are the same either way.
        {
            NvSurface s3;
            s3.color_offset = 0xC000;
            s3.w = s3.h = 16;
            std::uint64_t id = 0x57A6E000ull;
            auto frame = [&](Image* out) {
                for (int k = 0; k < 3; ++k) {
                    NvDrawState st3;
                    st3.stages[0].mode = NvTexMode::Project2D;
                    st3.stages[0].tex = solid(++id, 1024, static_cast<std::uint8_t>(40 * (k + 1)));
                    st3.combiner.fin.a = st3.combiner.fin.b = st3.combiner.fin.c = st3.combiner.fin.e = st3.combiner.fin.f = Input{};
                    st3.combiner.fin.d = Input{Reg::T0, Map::UnsignedIdentity, Chan::Rgb};
                    st3.combiner.fin.g = Input{Reg::T0, Map::UnsignedIdentity, Chan::Alpha};
                    NvVertex a{}, b{}, c{};
                    a.pos[0] = a.pos[1] = -1;
                    b.pos[0] = 3;
                    b.pos[1] = -1;
                    c.pos[0] = -1;
                    c.pos[1] = 3;
                    for (NvVertex* v : {&a, &b, &c}) {
                        v->t[0][0] = v->t[0][1] = 0.5f;
                        v->t[0][3] = 1.0f;
                    }
                    m.draw(s3, st3, {a, b, c});
                }
                return m.read(s3, out);
            };
            Image off, on;
            const std::uint64_t f0 = m.work().staging_flushes;
            bool kok = frame(&off);
            const std::uint64_t f_off = m.work().staging_flushes - f0;
            m.set_staging_keep(true);
            for (int i = 0; i < 4 && kok; ++i) kok = frame(&on);
            const std::uint64_t f1 = m.work().staging_flushes;
            kok = kok && frame(&on);
            const std::uint64_t f_on = m.work().staging_flushes - f1;
            kok = kok && f_off >= 2 && f_on == 0 && off.px(8, 8)[0] == 120 && on.px(8, 8)[0] == 120;
            std::printf("  kept staging: no split after the first burst: %s (flushes off %llu, kept %llu)\n", kok ? "ok" : "FAIL",
                        (unsigned long long)f_off, (unsigned long long)f_on);
            if (!kok) ++failed;
            m.set_staging_keep(false);
        }
        // rc11 P3 upload budget: a draw's texture is always uploaded in its frame; a prefetched one over the budget waits
        // for the next flip; one whose texels Kelvin dropped meanwhile is never uploaded.
        {
            m.set_upload_budget(1024);
            Image bo;
            const std::uint64_t d0 = m.work().uploads_deferred, up0 = m.work().tex_uploads;
            auto drawn = solid(0xD1A0ull, 64, 7);   // 16 KiB, over the budget: drawn anyway
            NvSurface s4;
            s4.color_offset = 0xC000;
            s4.w = s4.h = 16;
            bool bok = draw_tex(drawn, &bo) && bo.px(8, 8)[0] == 7 && m.work().uploads_deferred == d0;
            NvDrawState st4;
            st4.stages[0].mode = NvTexMode::Project2D;
            st4.stages[0].tex = solid(0xD1A1ull, 64, 9);
            st4.combiner.fin.d = Input{Reg::T0, Map::UnsignedIdentity, Chan::Rgb};
            NvVertex a{}, b{}, c{};
            a.pos[0] = a.pos[1] = -1;
            b.pos[0] = 3;
            b.pos[1] = -1;
            c.pos[0] = -1;
            c.pos[1] = 3;
            m.draw(s4, st4, {a, b, c});   // this frame has uploaded 16 KiB
            const auto later = solid(0xD1A2ull, 64, 11);
            auto dropped = solid(0xD1A3ull, 64, 13);
            const bool q1 = !m.prefetch_texture(later), q2 = !m.prefetch_texture(dropped);
            const bool queued = q1 && q2 && m.uploads_pending() == 2 && m.work().uploads_deferred == d0 + 2;
            const std::uint64_t up1 = m.work().tex_uploads;
            dropped.reset();   // only the queue holds it now
            bok = bok && queued && m.read(s4, &bo);   // flip: `later` is uploaded, `dropped` skipped
            const bool drained = m.uploads_pending() == 0 && m.work().tex_uploads == up1 + 1;
            bok = bok && drained && m.work().tex_uploads == up0 + 3;
            std::printf("  upload budget defers only prefetches: %s (queued %d, drained %d)\n", bok ? "ok" : "FAIL", queued, drained);
            if (!bok) ++failed;
            m.set_upload_budget(0);
        }
    }
    // ADR 0041 item 4: a frame bigger than the start vertex ring, flushed once per flip by the snapshot, stops
    // splitting after the rings of both submit contexts have grown to the demand (one submit per flip).
    {
        ngb::pgraph::VkNvRenderer r;
        bool rok = r.open(gipa);
        NvSurface s;
        s.color_offset = 0x1000;
        s.w = s.h = 64;
        NvDrawState st;
        std::vector<NvVertex> tri(3 * 20000);   // about 7 MiB of vertices per frame, above the 4 MiB start ring
        for (std::size_t i = 0; i < tri.size(); ++i) {
            tri[i].pos[0] = (i % 3 == 1) ? 0.01f : 0.0f;
            tri[i].pos[1] = (i % 3 == 2) ? 0.01f : 0.0f;
            tri[i].pos[3] = 1.0f;
        }
        std::uint64_t flushes_after_warmup = 0, submits_after_warmup = 0;
        for (int f = 0; f < 8 && rok; ++f) {
            if (f == 4) {
                flushes_after_warmup = r.work().ring_flushes;
                submits_after_warmup = r.work().submits;
            }
            for (int d = 0; d < 4; ++d) r.draw(s, st, tri);
            ngb::pgraph::GpuFrame g;
            rok = r.snapshot(s, &g);
        }
        rok = rok && r.work().ring_flushes == flushes_after_warmup && r.work().submits - submits_after_warmup == 4;
        std::printf("  rings converge to one submit per flip: %s (ring flushes %llu, submits %llu)\n", rok ? "ok" : "FAIL",
                    (unsigned long long)r.work().ring_flushes, (unsigned long long)r.work().submits);
        if (!rok) ++failed;
    }
    // rc6: descriptor sets persist across flips (each context keeps its cache; NGB_PGRAPH_DESC_PERSIST=0 resets it at
    // every reuse of the context), and a destroyed texture's sets are purged so its view handle is never reused stale.
    {
        ngb::pgraph::VkNvRenderer r;
        bool pok = r.open(gipa);
        NvSurface s;
        s.color_offset = 0x2000;
        s.w = s.h = 16;
        auto tex = [](std::uint64_t id, std::uint8_t red) {
            auto t = std::make_shared<NvTexture>();
            t->w = t->h = 8;
            t->rgba.assign(8 * 8 * 4, 255);
            for (std::size_t i = 0; i < t->rgba.size(); i += 4) t->rgba[i] = red;
            t->hash = id;
            return std::shared_ptr<const NvTexture>(t);
        };
        NvDrawState st;
        st.stages[0].mode = NvTexMode::Project2D;
        st.combiner.fin.a = st.combiner.fin.b = st.combiner.fin.c = st.combiner.fin.e = st.combiner.fin.f = Input{};
        st.combiner.fin.d = Input{Reg::T0, Map::UnsignedIdentity, Chan::Rgb};
        st.combiner.fin.g = Input{Reg::T0, Map::UnsignedIdentity, Chan::Alpha};
        auto v = [](float x, float y) {
            NvVertex n;
            n.pos[0] = x;
            n.pos[1] = y;
            n.pos[3] = 1.0f;
            n.t[0][0] = (x + 1) / 2;
            n.t[0][1] = (y + 1) / 2;
            n.t[0][3] = 1.0f;
            return n;
        };
        const std::vector<NvVertex> quad = {v(-1, -1), v(1, -1), v(1, 1), v(-1, -1), v(1, 1), v(-1, 1)};
        st.stages[0].tex = tex(0x5E7, 40);
        std::uint64_t hits0 = 0;
        for (int f = 0; f < 9 && pok; ++f) {
            if (f == 3) hits0 = r.descriptor_set_reuses();   // every context has drawn once
            r.draw(s, st, quad);
            ngb::pgraph::GpuFrame g;
            pok = r.snapshot(s, &g);
        }
        const std::uint64_t reused = r.descriptor_set_reuses() - hits0;
        const char* persist = std::getenv("NGB_PGRAPH_DESC_PERSIST");
        const bool expect_all = !(persist && persist[0] == '0');
        pok = pok && (expect_all ? reused == 6 : reused == 0);
        // The texture goes (budget 1 byte evicts it at the next flips), another one is drawn: the image is the new one.
        r.set_texture_budget(1);
        Image img;
        st.stages[0].tex = tex(0x5E8, 200);
        for (int f = 0; f < 4 && pok; ++f) {
            r.draw(s, st, quad);
            pok = r.read(s, &img);
        }
        pok = pok && r.work().textures_evicted >= 1 && img.w == 16 && img.rgba[0] == 200;
        std::printf("  descriptor sets persist across flips: %s (reused %llu of 6 draws, %d contexts)\n", pok ? "ok" : "FAIL",
                    (unsigned long long)reused, r.submit_contexts());
        if (!pok) ++failed;
        // rc11 P5: a draw with the previous draw's views and samplers reuses its set and samplers without a lookup and
        // records no pipeline / set / push-constant bind; a texture change in between still draws the new texture.
        const ngb::pgraph::VkNvRenderer::WorkCounters w0 = r.work();
        auto tex_b = tex(0x5E9, 90), tex_a = tex(0x5EA, 160);
        int red[3] = {-1, -1, -1};
        st.stages[0].tex = tex_a;
        for (int k = 0; k < 3 && pok; ++k) r.draw(s, st, quad);   // the same state three times in one pass
        pok = pok && r.read(s, &img);
        red[0] = img.rgba.empty() ? -1 : img.rgba[0];
        st.stages[0].tex = tex_b;
        r.draw(s, st, quad);
        pok = pok && r.read(s, &img);
        red[1] = img.rgba.empty() ? -1 : img.rgba[0];
        st.stages[0].tex = tex_a;
        r.draw(s, st, quad);
        pok = pok && r.read(s, &img);
        red[2] = img.rgba.empty() ? -1 : img.rgba[0];
        const ngb::pgraph::VkNvRenderer::WorkCounters& w1 = r.work();
        const char* dc = std::getenv("NGB_PGRAPH_DRAW_CACHE");
        const bool cache_on = !(dc && dc[0] == '0');
        const bool fast_ok = cache_on ? (w1.desc_fast - w0.desc_fast >= 2 && w1.smp_fast - w0.smp_fast >= 8)
                                      : (w1.desc_fast == 0 && w1.smp_fast == 0);
        const bool bind_ok = w1.bind_skipped - w0.bind_skipped >= 6;   // draws 2 and 3: pipeline, set, push skipped
        const bool pix_ok = red[0] == 160 && red[1] == 90 && red[2] == 160;
        std::printf("  unchanged draw state skips lookups and binds: %s (desc_fast %llu, sampler_fast %llu, skipped %llu, "
                    "red %d/%d/%d)\n",
                    pok && fast_ok && bind_ok && pix_ok ? "ok" : "FAIL",
                    (unsigned long long)(w1.desc_fast - w0.desc_fast), (unsigned long long)(w1.smp_fast - w0.smp_fast),
                    (unsigned long long)(w1.bind_skipped - w0.bind_skipped), red[0], red[1], red[2]);
        if (!(pok && fast_ok && bind_ok && pix_ok)) ++failed;
    }
    // R-06: a lost device (injected) makes the renderer fatal and every later call a no-op.
    {
        ngb::pgraph::VkNvRenderer lost;
        Image img;
        ngbt_nv::Stream s = ngbt_nv::scene_triangle(), s2 = ngbt_nv::scene_clear();
        const bool ok = lost.open(gipa) && !lost.fatal() && (lost.inject_fault(VK_ERROR_DEVICE_LOST), true) &&
                        !ngbt_nv::run(s, lost, &img) && lost.fatal() && lost.fatal_result() == VK_ERROR_DEVICE_LOST &&
                        !ngbt_nv::run(s2, lost, &img);
        std::printf("  device loss is fatal: %s\n", ok ? "ok" : "FAIL");
        if (!ok) ++failed;
    }
    std::printf("vk_renderer: %d scenes failed (submits %llu, pipelines %llu, textures %llu)\n", failed,
                (unsigned long long)vk.submits(), (unsigned long long)vk.pipelines(), (unsigned long long)vk.textures());
    return failed ? 1 : 0;
}
