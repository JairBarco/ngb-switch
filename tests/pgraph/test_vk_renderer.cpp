// SPDX-License-Identifier: GPL-3.0-or-later
// The synthetic Kelvin streams of tests/gfx/nv_streams.hpp rendered by VkNvRenderer (MoltenVK on macOS, lavapipe in
// CI) and compared with the CPU-reference goldens tests/gfx/golden/nv_*.pam (ADR 0025). Prints SKIP and passes when
// no Vulkan loader or device exists. Synthetic data only.
#include "../gfx/nv_streams.hpp"
#include "../gfx/test_util.hpp"

#include "../../src/gfx/image.hpp"
#include "../../src/pgraph/vk_loader.hpp"
#include "../../src/pgraph/vk_renderer.hpp"

#include <cstdio>

using namespace ngb::gfx;

int main() {
    PFN_vkGetInstanceProcAddr gipa = ngb::pgraph::load_vulkan_loader();
    ngb::pgraph::VkNvRenderer vk;
    if (!gipa || !vk.open(gipa)) {
        std::printf("vk_renderer: SKIP (%s)\n", gipa ? vk.error().c_str() : "no Vulkan loader");
        return 0;
    }
    std::printf("vk_renderer: device %s\n", vk.device_name().c_str());
    int failed = 0;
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
