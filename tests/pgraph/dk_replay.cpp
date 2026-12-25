// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-dk-replay (host): replays a frame capture (src/gfx/nv_capture.hpp) on the console's deko3d backend
// (src/switch/gfx_dk, unchanged) over the host deko3d stand-in (src/pgraph/dkshim, docs/research/DEKO3D-SHIM.md), the
// deko3d twin of ngb-vk-replay. One PNG per flip (<out>/flip_NN.png, the surface as drawn). --vk replays the same
// capture on the Vulkan renderer too and diffs every flip (the per-capture PASS/FAIL of the plan's P5, on the Mac);
// --ref compares the first flip with the harness's <capture>.ref.pam. Captures hold game data: keep them local.
//   ngb-dk-replay --capture F.ngbcap --out DIR [--passes N] [--shadows legacy|lit|map] [--vk] [--tolerance N]
//                 [--max-over N] [--ref F.pam]                        (NGB_DKSHIM_PACK=<file>: a stand-in combiner pack)
// Exit 0 when every check passes and the stand-in reported no error or hazard.
#include "../../src/gfx/image.hpp"
#include "../../src/gfx/nv_capture.hpp"
#include "../../src/pgraph/dkshim/dkshim.hpp"
#include "../../src/pgraph/dkshim/pgraph_programs.hpp"
#include "../../src/pgraph/vk_loader.hpp"
#include "../../src/pgraph/vk_renderer.hpp"
#include "../../src/switch/gfx_dk/dk_renderer.hpp"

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
bool flag(int argc, char** argv, const char* name) {
    for (int i = 1; i < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return true;
    return false;
}
std::vector<Image> replay(const NvCapture& c, NvRenderer& r, int passes, Kelvin::ShadowPolicy policy, KelvinStats* st) {
    std::vector<Image> out;
    nv_capture_replay(c, r, passes, policy, [&](const NvSurface& s) {
        Image img;
        r.read(s, &img);
        out.push_back(std::move(img));
    }, st);
    return out;
}
}  // namespace

int main(int argc, char** argv) {
    const char* f = arg(argc, argv, "--capture");
    const char* out = arg(argc, argv, "--out");
    if (!f || !out) {
        std::fprintf(stderr, "usage: ngb-dk-replay --capture F.ngbcap --out DIR [--passes N] [--shadows legacy|lit|map] [--vk] "
                             "[--tolerance N] [--max-over N] [--ref F.pam]\n");
        return 2;
    }
    std::vector<std::uint8_t> bytes;
    NvCapture c;
    std::string err;
    if (!read_file_bytes(f, &bytes) || !nv_capture_read(bytes.data(), bytes.size(), &c, &err)) {
        std::fprintf(stderr, "dk-replay: cannot read %s %s\n", f, err.c_str());
        return 1;
    }
    bytes.clear();
    bytes.shrink_to_fit();
    ngb::dkshim::register_pgraph_programs();
    ngb::dkshim::reset_stats();
    ngb::sw::DkNvRenderer dk;
    if (!dk.open()) {
        std::fprintf(stderr, "dk-replay: the deko3d stand-in did not open (%s)\n", dk.error().c_str());
        return 1;
    }
    if (const char* pack = std::getenv("NGB_DKSHIM_PACK")) std::printf("dk-replay: pack %s: %zu programs\n", pack, dk.load_combiner_pack(pack));
    const int passes = std::max(1, std::atoi(arg(argc, argv, "--passes", "1")));
    const std::string sh = arg(argc, argv, "--shadows", "auto");
    const Kelvin::ShadowPolicy policy = sh == "legacy" ? Kelvin::ShadowPolicy::Legacy
                                        : sh == "lit"  ? Kelvin::ShadowPolicy::Lit
                                        : sh == "map"  ? Kelvin::ShadowPolicy::Map
                                                       : Kelvin::shadow_policy_from_env();
    const int tol = std::atoi(arg(argc, argv, "--tolerance", "2"));
    const std::size_t max_over = static_cast<std::size_t>(std::atoll(arg(argc, argv, "--max-over", "8")));
    mkdir(out, 0755);
    KelvinStats st;
    const std::vector<Image> got = replay(c, dk, passes, policy, &st);
    bool ok = !got.empty() && !dk.fatal();
    for (std::size_t i = 0; i < got.size(); ++i) {
        char name[32];
        std::snprintf(name, sizeof name, "/flip_%02zu.png", i);
        ok = !got[i].rgba.empty() && write_file_bytes(std::string(out) + name, encode_png(got[i])) && ok;
    }
    std::printf("dk-replay: %s preamble=%zu methods=%zu flips=%zu draws=%llu meta=\"%s\"\n", ok ? "ok" : "FAIL", c.preamble.size(),
                c.methods.size(), got.size(), static_cast<unsigned long long>(st.draws), c.meta.c_str());
    if (flag(argc, argv, "--vk")) {
        PFN_vkGetInstanceProcAddr gipa = ngb::pgraph::load_vulkan_loader();
        ngb::pgraph::VkNvRenderer vk;
        if (!gipa || !vk.open(gipa)) {
            std::fprintf(stderr, "dk-replay: --vk: no Vulkan device\n");
            return 1;
        }
        const std::vector<Image> want = replay(c, vk, passes, policy, nullptr);
        vk.wait_pipelines();
        for (std::size_t i = 0; i < std::max(got.size(), want.size()); ++i) {
            const bool both = i < got.size() && i < want.size();
            const CompareResult r = both ? compare_images(got[i], want[i], nullptr, tol) : CompareResult{};
            const bool pass = both && !r.size_mismatch && r.over_tolerance <= max_over;
            std::printf("dk-replay: flip %02zu vs vulkan %s max_delta=%d over_tolerance=%zu\n", i, pass ? "PASS" : "FAIL",
                        both ? r.max_delta : 255, both ? r.over_tolerance : 0);
            if (!pass && both && !r.size_mismatch) {
                char name[40];
                std::snprintf(name, sizeof name, "/flip_%02zu-vs-vk-diff.png", i);
                write_file_bytes(std::string(out) + name, encode_png(diff_image(got[i], want[i], nullptr, tol)));
            }
            ok = ok && pass;
        }
    }
    if (const char* ref = arg(argc, argv, "--ref")) {
        std::vector<std::uint8_t> rb;
        Image want;
        if (!read_file_bytes(ref, &rb) || !decode_pam(rb, &want) || got.empty()) {
            std::fprintf(stderr, "dk-replay: cannot read the reference %s\n", ref);
            return 1;
        }
        const CompareResult r = compare_images(got[0], want, nullptr, tol);
        const bool pass = !r.size_mismatch && r.over_tolerance <= max_over;
        std::printf("dk-replay: reference %s max_delta=%d over_tolerance=%zu\n", pass ? "PASS" : "FAIL", r.max_delta, r.over_tolerance);
        ok = ok && pass;
    }
    const ngb::dkshim::Stats s = ngb::dkshim::stats();
    std::printf("dkshim: errors=%llu hazards=%llu descriptor_hazards=%llu draws=%llu last_error=\"%s\"\n",
                static_cast<unsigned long long>(s.errors), static_cast<unsigned long long>(s.hazards),
                static_cast<unsigned long long>(s.descriptor_hazards), static_cast<unsigned long long>(s.draws), s.last_error.c_str());
    ok = ok && s.errors == 0 && s.hazards == 0 && s.descriptor_hazards == 0;
    std::printf("dk-replay: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
