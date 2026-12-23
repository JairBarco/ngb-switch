// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-vk-replay: replays a frame capture (src/gfx/nv_capture.hpp) on the Vulkan renderer, the GPU twin of
// `ngb-scene-tool replay`. One PNG per flip (<out>/flip_NN.png, the surface as the renderer drew it, before any
// compositor scaling). The quality knobs are the harness's (NGB_PGRAPH_SCALE, _ANISO, _MSAA, _LOD, _PCF), so a
// capture taken by the harness (NGB_PGRAPH_CAPTURE_FLIP) replays under the same settings and can be compared with the
// <capture>.ref.pam it wrote (--ref; tools/tests/capture_roundtrip.sh). Captures hold game data: keep them and the PNGs local.
//   ngb-vk-replay --capture F.ngbcap --out DIR [--passes N] [--shadows legacy|lit|map] [--ref F.pam [--tolerance N]]
//   --ref: the first flip must match the reference image within the tolerance (per channel, default 1).
#include "../../src/gfx/image.hpp"
#include "../../src/gfx/nv_capture.hpp"
#include "../../src/pgraph/vk_loader.hpp"
#include "../../src/pgraph/vk_renderer.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <vector>

using namespace ngb::gfx;

namespace {
const char* arg(int argc, char** argv, const char* name, const char* def = nullptr) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return argv[i + 1];
    return def;
}
}  // namespace

int main(int argc, char** argv) {
    const char* f = arg(argc, argv, "--capture");
    const char* out = arg(argc, argv, "--out");
    if (!f || !out) {
        std::fprintf(stderr, "usage: ngb-vk-replay --capture F.ngbcap --out DIR [--passes N] [--shadows legacy|lit|map]\n");
        return 2;
    }
    std::vector<std::uint8_t> bytes;
    NvCapture c;
    std::string err;
    if (!read_file_bytes(f, &bytes) || !nv_capture_read(bytes.data(), bytes.size(), &c, &err)) {
        std::fprintf(stderr, "vk-replay: cannot read %s %s\n", f, err.c_str());
        return 1;
    }
    bytes.clear();
    bytes.shrink_to_fit();
    PFN_vkGetInstanceProcAddr gipa = ngb::pgraph::load_vulkan_loader();
    ngb::pgraph::VkNvRenderer vk;
    if (!gipa || !vk.open(gipa)) {
        std::fprintf(stderr, "vk-replay: no Vulkan device (%s)\n", gipa ? vk.error().c_str() : "no loader");
        return 1;
    }
    NvQuality q;   // the harness's defaults and knobs (src/pgraph/host_frames.cpp)
    if (const char* v = std::getenv("NGB_PGRAPH_LOD")) q.lod_bias = static_cast<float>(std::atof(v));
    if (const char* v = std::getenv("NGB_PGRAPH_SCALE")) q.scale = std::atof(v);
    if (const char* v = std::getenv("NGB_PGRAPH_ANISO")) q.anisotropy = std::atoi(v);
    if (const char* v = std::getenv("NGB_PGRAPH_MSAA")) q.msaa = std::atoi(v);
    if (const char* v = std::getenv("NGB_PGRAPH_PCF")) q.shadow_pcf = v[0] != '0';
    vk.set_quality(q);
    const int passes = std::max(1, std::atoi(arg(argc, argv, "--passes", "1")));
    const std::string sh = arg(argc, argv, "--shadows", "auto");
    const Kelvin::ShadowPolicy policy = sh == "legacy" ? Kelvin::ShadowPolicy::Legacy
                                        : sh == "lit"  ? Kelvin::ShadowPolicy::Lit
                                        : sh == "map"  ? Kelvin::ShadowPolicy::Map
                                                       : Kelvin::shadow_policy_from_env();
    mkdir(out, 0755);
    int n = 0;
    bool ok = true;
    Image first;
    KelvinStats st;
    const std::uint64_t flips = nv_capture_replay(c, vk, passes, policy, [&](const NvSurface& s) {
        Image img;
        char name[32];
        std::snprintf(name, sizeof name, "/flip_%02d.png", n++);
        ok = vk.read(s, &img) && write_file_bytes(std::string(out) + name, encode_png(img)) && ok;
        if (n == 1) first = img;
    }, &st);
    vk.wait_pipelines();
    std::printf("vk-replay: %s preamble=%zu methods=%zu flips=%llu draws=%llu meta=\"%s\"\n", ok ? "ok" : "FAIL",
                c.preamble.size(), c.methods.size(), static_cast<unsigned long long>(flips),
                static_cast<unsigned long long>(st.draws), c.meta.c_str());
    if (const char* ref = arg(argc, argv, "--ref")) {
        std::vector<std::uint8_t> rb;
        Image want;
        const int tol = std::atoi(arg(argc, argv, "--tolerance", "1"));
        if (!read_file_bytes(ref, &rb) || !decode_pam(rb, &want)) {
            std::fprintf(stderr, "vk-replay: cannot read the reference %s\n", ref);
            return 1;
        }
        const CompareResult r = compare_images(first, want, nullptr, tol);
        std::printf("vk-replay: reference %s max_delta=%d over_tolerance=%zu of %zu pixels (tolerance %d)\n",
                    r.pass(tol) ? "match" : "DIFFERENT", r.max_delta, r.over_tolerance, r.compared, tol);
        ok = ok && r.pass(tol);
    }
    return ok && flips ? 0 : 1;
}
