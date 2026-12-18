// SPDX-License-Identifier: GPL-3.0-or-later
// Draw-path micro-benchmark for VkNvRenderer (local only, not run in CI): synthetic frames shaped like the Chapter 1
// averages measured on the local harness (about 190 draws per frame, about 250 triangles per draw, a few textures and
// blend states), each ended by a snapshot() as a flip does. Prints ms per frame and per draw. Synthetic data only.
//   make -C src/pgraph bench
#include "../../src/gfx/nv_renderer.hpp"
#include "../../src/pgraph/vk_loader.hpp"
#include "../../src/pgraph/vk_renderer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

using namespace ngb::gfx;

int main(int argc, char** argv) {
    const int frames = argc > 1 ? std::atoi(argv[1]) : 300;
    const int draws = argc > 2 ? std::atoi(argv[2]) : 190;
    const int tris = argc > 3 ? std::atoi(argv[3]) : 250;
    PFN_vkGetInstanceProcAddr gipa = ngb::pgraph::load_vulkan_loader();
    ngb::pgraph::VkNvRenderer vk;
    if (!gipa || !vk.open(gipa)) {
        std::printf("bench_vk_draws: SKIP (no Vulkan)\n");
        return 0;
    }
    // Optional F2 quality: scale, MSAA samples, anisotropy.
    NvQuality q;
    if (argc > 4) q.scale = std::atof(argv[4]);
    if (argc > 5) q.msaa = std::atoi(argv[5]);
    if (argc > 6) q.anisotropy = std::atoi(argv[6]);
    // 7th argument: 1 = draw each mesh as an indexed strip (draw_indexed, as Kelvin does since amendment 9), 0 = the
    // same strip expanded to a triangle list (draw).
    const bool indexed = argc > 7 && std::atoi(argv[7]) != 0;
    vk.set_quality(q);
    NvSurface s;
    s.color_offset = 0x1000;
    s.w = 640;
    s.h = 480;
    s.zeta_format = 2;
    s.zeta_offset = 0x200000;
    std::vector<std::shared_ptr<NvTexture>> texs;
    for (int t = 0; t < 4; ++t) {
        auto tex = std::make_shared<NvTexture>();
        tex->w = tex->h = 64;
        tex->rgba.resize(64 * 64 * 4);
        for (std::size_t i = 0; i < tex->rgba.size(); ++i) tex->rgba[i] = static_cast<std::uint8_t>(i * (t + 3));
        tex->hash = 0x1234 + static_cast<std::uint64_t>(t);
        texs.push_back(tex);
    }
    std::vector<NvVertex> v(static_cast<std::size_t>(tris) * 3);
    std::uint32_t rng = 1;
    auto rnd = [&] {
        rng = rng * 1664525u + 1013904223u;
        return static_cast<float>(rng >> 8) / 16777216.0f;
    };
    // Small triangles (a few pixels across, like scene geometry), so the benchmark measures the draw path, not fill.
    float cx = 0, cy = 0;
    for (std::size_t i = 0; i < v.size(); ++i) {
        NvVertex& x = v[i];
        if (i % 3 == 0) {
            cx = rnd() * 1.8f - 0.9f;
            cy = rnd() * 1.8f - 0.9f;
        }
        x.pos[0] = cx + (rnd() - 0.5f) * 0.04f;
        x.pos[1] = cy + (rnd() - 0.5f) * 0.04f;
        x.pos[2] = rnd();
        x.pos[3] = 1;
        for (int c = 0; c < 4; ++c) x.v0[c] = rnd();
    }
    // Strip topology over the same vertices: tris + 2 strip vertices, expanded or indexed.
    std::vector<NvVertex> strip(v.begin(), v.begin() + std::min<std::size_t>(v.size(), static_cast<std::size_t>(tris) + 2));
    std::vector<std::uint32_t> idx;
    std::vector<NvVertex> list;
    for (std::size_t i = 0; i + 2 < strip.size(); ++i) {
        const std::uint32_t a = static_cast<std::uint32_t>(i), b = a + 1, c = a + 2;
        const std::uint32_t t[3] = {(i & 1) ? b : a, (i & 1) ? a : b, c};
        for (std::uint32_t k : t) {
            idx.push_back(k);
            list.push_back(strip[k]);
        }
    }
    NvDrawState st[8];
    for (int i = 0; i < 8; ++i) {
        st[i].stages[0].mode = NvTexMode::Project2D;
        st[i].stages[0].tex = texs[static_cast<std::size_t>(i % 4)];
        st[i].stages[0].min_linear = st[i].stages[0].mag_linear = true;
        st[i].stages[0].mip = 2;
        st[i].blend.enable = (i / 4) != 0;
        st[i].blend.sfactor = 0x0302;
        st[i].blend.dfactor = 0x0303;
        st[i].zs.depth_test = true;
        st[i].zs.depth_write = i < 4;
        st[i].zs.depth_func = 1;
        st[i].combiner.num_stages = 1;
    }
    double best = 1e30, total = 0;
    std::vector<double> times;
    for (int f = 0; f < frames; ++f) {
        const auto t0 = std::chrono::steady_clock::now();
        vk.clear(s, IRect{0, 0, s.w, s.h}, Vec4{0.1, 0.1, 0.1, 1}, 0xF);
        vk.clear_zs(s, IRect{0, 0, s.w, s.h}, true, 1.0f, true, 0);
        for (int d = 0; d < draws; ++d) {   // state changes every few draws
            if (indexed) vk.draw_indexed(s, st[(d / 3) % 8], strip, idx);
            else vk.draw(s, st[(d / 3) % 8], list);
        }
        ngb::pgraph::GpuFrame g;
        if (!vk.snapshot(s, &g)) {
            std::printf("bench_vk_draws: snapshot failed: %s\n", vk.error().c_str());
            return 1;
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (f >= 10) {   // warm-up frames excluded
            total += ms;
            times.push_back(ms);
            if (ms < best) best = ms;
        }
    }
    const int n = frames > 10 ? frames - 10 : 1;
    std::sort(times.begin(), times.end());
    const double median = times.empty() ? 0 : times[times.size() / 2];
    std::printf("bench_vk_draws: %s scale %.2f msaa %d aniso %d: ", indexed ? "indexed" : "list", vk.quality().scale,
                vk.samples(), vk.quality().anisotropy);
    std::printf("%s, %d frames x %d draws x %d triangles: median %.3f ms/frame (best %.3f, mean %.3f), "
                "median %.2f us/draw, submits %llu\n",
                vk.device_name().c_str(), n, draws, tris, median, best, total / n, 1000.0 * median / draws,
                static_cast<unsigned long long>(vk.submits()));
    {   // ADR 0041 render-thread phases, per frame over every frame (warm-up included)
        const auto& w = vk.work();
        const double f = frames > 0 ? frames : 1;
        std::printf("bench_vk_draws: phases per frame: draw %.3f ms (tex %.3f, pipe %.3f, desc %.3f), fence %.3f ms, "
                    "snapshot %.3f ms, submits %.2f, ring_flushes %.2f, ring_grows %llu, vertex_kb %.0f\n",
                    w.ns_draw / 1e6 / f, w.ns_tex / 1e6 / f, w.ns_pipe / 1e6 / f, w.ns_desc / 1e6 / f, w.ns_fence / 1e6 / f,
                    w.ns_snap / 1e6 / f, w.submits / f, w.ring_flushes / f, (unsigned long long)w.ring_grows, w.vertex_bytes / 1024.0 / f);
    }
    return 0;
}
