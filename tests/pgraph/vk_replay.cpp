// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-vk-replay: replays a frame capture (src/gfx/nv_capture.hpp) on the Vulkan renderer, the GPU twin of
// `ngb-scene-tool replay`. One PNG per flip (<out>/flip_NN.png, the surface as the renderer drew it, before any
// compositor scaling). The quality knobs are the harness's (NGB_PGRAPH_SCALE, _ANISO, _MSAA, _LOD, _PCF), so a
// capture taken by the harness (NGB_PGRAPH_CAPTURE_FLIP) replays under the same settings and can be compared with the
// <capture>.ref.pam it wrote (--ref; tools/tests/capture_roundtrip.sh). Captures hold game data: keep them and the PNGs local.
//   ngb-vk-replay --capture F.ngbcap --out DIR [--passes N] [--shadows legacy|lit|map] [--ref F.pam [--tolerance N]]
//   --ref: the first flip must match the reference image within the tolerance (per channel, default 1).
//   Per-draw probe (RC13 plan-gfx section 7, R2; tests/gfx/draw_probe.hpp):
//   [--report] [--dump-draw N|A-B] [--guardband G]: <out>/draws.txt, one line per draw (clip-space w / NDC extents,
//     NaN/denormals, index range, VP hash, uber/spec path, blend, depth, shadow stages; flags), and for --dump-draw the
//     surface after each of those draws (draw_NNNNNN.png) with its clip-space vertices (draw_NNNNNN.verts.csv). Draws are
//     CPU-transformed so their clip-space vertices are known (the GPU VP path matches it within 1 LSB, plan-gfx s7).
//   [--diff-draws A-B]: the CPU reference and Vulkan side by side, the surface read after every draw in A-B; <out>/diff.txt
//     lists the draws whose surface differs (over --tolerance), marking where a surface first starts to differ
//     ("new") and where it gets worse ("grew"). Reading after each draw is slow (a GPU wait per draw): keep ranges short.
#include "../../src/gfx/image.hpp"
#include "../../src/gfx/nv_capture.hpp"
#include "../../src/pgraph/vk_loader.hpp"
#include "../../src/pgraph/vk_renderer.hpp"
#include "../gfx/draw_probe.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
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
        std::fprintf(stderr, "usage: ngb-vk-replay --capture F.ngbcap --out DIR [--passes N] [--shadows legacy|lit|map]\n"
                             "       [--report] [--dump-draw N|A-B] [--guardband G] | [--diff-draws A-B [--tolerance N]]\n");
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
    auto present = [&](const NvSurface& s) {
        Image img;
        char name[32];
        std::snprintf(name, sizeof name, "/flip_%02d.png", n++);
        ok = vk.read(s, &img) && write_file_bytes(std::string(out) + name, encode_png(img)) && ok;
        if (n == 1) first = img;
    };
    float guard = 8.0f;
    if (!ngbt_probe::parse_guardband(arg(argc, argv, "--guardband", "8"), &guard)) {
        std::fprintf(stderr, "vk-replay: --guardband wants a positive number (NDC)\n");
        return 2;
    }
    if (const char* dr = arg(argc, argv, "--diff-draws")) {   // CPU reference vs Vulkan, draw by draw
        std::uint64_t a = 0, b = 0;
        if (!ngbt_probe::parse_range(dr, &a, &b)) {
            std::fprintf(stderr, "vk-replay: --diff-draws wants N or A-B\n");
            return 2;
        }
        const int tol = std::atoi(arg(argc, argv, "--tolerance", "1"));
        ngbt_probe::DrawProbe::Options po;
        po.guardband = guard;
        std::map<std::uint64_t, Image> cpu_img;   // the CPU reference's surface after each draw in the range
        NvCpuRenderer cpu;
        ngbt_probe::DrawProbe cp(&cpu, po);
        cp.set_after_draw([&](ngbt_probe::DrawRecord& rec, const NvSurface& s, const std::vector<NvVertex>*, const std::vector<std::uint32_t>*) {
            if (rec.index >= a && rec.index <= b) cpu.read(s, &cpu_img[rec.index]);
        });
        nv_capture_replay(c, cp, passes, policy, [](const NvSurface&) {});
        std::string rep = "# CPU reference vs Vulkan per draw (tolerance " + std::to_string(tol) + "): draw surface max_delta over new/grew + probe line\n";
        std::map<std::uint32_t, std::size_t> last_over;   // per surface: pixels over the tolerance after the previous draw
        std::uint64_t differing = 0, first_new = ~0ull;
        ngbt_probe::DrawProbe vp(&vk, po);
        vp.set_after_draw([&](ngbt_probe::DrawRecord& rec, const NvSurface& s, const std::vector<NvVertex>*, const std::vector<std::uint32_t>*) {
            if (rec.index < a || rec.index > b) return;
            auto it = cpu_img.find(rec.index);
            Image img;
            if (it == cpu_img.end() || !vk.read(s, &img)) return;
            const CompareResult r = compare_images(img, it->second, nullptr, tol);
            std::size_t& prev = last_over[s.color_offset];
            if (r.size_mismatch || r.over_tolerance) {
                ++differing;
                const char* tag = r.size_mismatch ? "size" : prev == 0 ? "new" : r.over_tolerance > prev ? "grew" : "same";
                if (prev == 0 && first_new == ~0ull) first_new = rec.index;
                char h[96];
                std::snprintf(h, sizeof h, "draw=%llu surf=0x%x max_delta=%d over=%zu %s | ", static_cast<unsigned long long>(rec.index),
                              s.color_offset, r.max_delta, r.over_tolerance, tag);
                rep += h + ngbt_probe::report_line(rec) + "\n";
            }
            prev = r.size_mismatch ? 1 : r.over_tolerance;
        });
        const std::uint64_t vflips = nv_capture_replay(c, vp, passes, policy, [](const NvSurface&) {});
        vk.wait_pipelines();
        const bool same_count = cp.records().size() == vp.records().size();
        rep += "# draws cpu=" + std::to_string(cp.records().size()) + " vulkan=" + std::to_string(vp.records().size()) +
               (same_count ? "" : " (COUNT MISMATCH: indices do not line up)") + "\n";
        ok = write_file_bytes(std::string(out) + "/diff.txt", std::vector<std::uint8_t>(rep.begin(), rep.end()));
        std::printf("vk-replay: diff %s/diff.txt range=%llu-%llu differing=%llu first_new=%s draws=%zu/%zu flips=%llu%s\n", out,
                    static_cast<unsigned long long>(a), static_cast<unsigned long long>(b), static_cast<unsigned long long>(differing),
                    first_new == ~0ull ? "none" : std::to_string(first_new).c_str(), cp.records().size(), vp.records().size(),
                    static_cast<unsigned long long>(vflips), ok ? "" : " (write FAIL)");
        return ok && same_count && vflips ? 0 : 1;
    }
    std::uint64_t da = 0, db = 0;
    const char* dd = arg(argc, argv, "--dump-draw");
    if (dd && !ngbt_probe::parse_range(dd, &da, &db)) {
        std::fprintf(stderr, "vk-replay: --dump-draw wants N or A-B\n");
        return 2;
    }
    bool report = dd != nullptr;
    for (int i = 1; i < argc; ++i) report = report || std::strcmp(argv[i], "--report") == 0;
    if (report) {
        ngbt_probe::DrawProbe::Options po;
        po.guardband = guard;
        ngb::pgraph::GpuPipelineStats last = vk.pipeline_stats();
        auto path = [&] {   // which pipeline the draw took (counters move by one per draw)
            const ngb::pgraph::GpuPipelineStats now = vk.pipeline_stats();
            const char* p = now.skipped_draws > last.skipped_draws ? "skipped"
                            : now.spec_draws > last.spec_draws     ? "spec"
                            : now.uber_draws > last.uber_draws     ? "uber"
                                                                   : "-";
            last = now;
            return std::string(p);
        };
        const ngbt_probe::ProbedRun pr = ngbt_probe::run_probed(c, vk, passes, policy, po, dd != nullptr, da, db, out, path, present);
        vk.wait_pipelines();
        std::printf("vk-replay: report %s/draws.txt draws=%zu flagged=%llu raw_merge=%s flips=%llu%s\n", out, pr.recs.size(),
                    static_cast<unsigned long long>(pr.flagged), pr.merged ? "ok" : "mismatch",
                    static_cast<unsigned long long>(pr.flips), pr.ok && ok ? "" : " (write FAIL)");
        return pr.ok && ok && pr.flips ? 0 : 1;
    }
    const std::uint64_t flips = nv_capture_replay(c, vk, passes, policy, present, &st);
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
