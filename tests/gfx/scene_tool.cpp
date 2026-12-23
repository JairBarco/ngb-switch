// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-scene-tool: CPU-reference side of the synthetic scene harness.
//   check --scenes DIR --golden DIR [--out DIR]   render each scene, compare with its golden (PAM), write PNGs of
//                                                  the render and the diff on failure; exit 1 on any failure
//   bless --scenes DIR --golden DIR               (re)write goldens from the CPU reference
//   glsl  --scene FILE                            print the generated fragment shader of a scene
//   replay --capture FILE.ngbcap --out DIR [--passes N] [--shadows legacy|lit|map] [--trace N]
//                                                  replay a frame capture (src/gfx/nv_capture.hpp) on the CPU
//                                                  reference: one PNG per flip (flip_NN.png) and a summary line.
//                                                  Captures hold game data: keep them and their PNGs local.
// Goldens are images we generate from scenes we author (RENDERER.md §16); never images of the game.
#include "../../src/gfx/combiner_glsl.hpp"
#include "../../src/gfx/image.hpp"
#include "../../src/gfx/nv_capture.hpp"
#include "../../src/gfx/nv_renderer.hpp"
#include "../../src/gfx/scene.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <vector>

using namespace ngb::gfx;

namespace {

std::vector<std::string> list_scenes(const std::string& dir) {
    std::vector<std::string> out;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n.size() > 6 && n.compare(n.size() - 6, 6, ".scene") == 0) out.push_back(dir + "/" + n);
        }
        closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

const char* arg(int argc, char** argv, const char* name, const char* def = nullptr) {
    for (int i = 2; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], name) == 0) return argv[i + 1];
    return def;
}

int usage() {
    std::fprintf(stderr, "usage: ngb-scene-tool check|bless --scenes DIR --golden DIR [--out DIR]\n"
                         "       ngb-scene-tool glsl --scene FILE\n"
                         "       ngb-scene-tool replay --capture FILE.ngbcap --out DIR [--passes N] [--shadows legacy|lit|map]\n");
    return 2;
}

int replay(int argc, char** argv) {
    const char* f = arg(argc, argv, "--capture");
    const char* out = arg(argc, argv, "--out");
    if (!f || !out) return usage();
    std::vector<std::uint8_t> bytes;
    if (!read_file_bytes(f, &bytes)) {
        std::fprintf(stderr, "replay: cannot read %s (a .ngbcap.zst needs `zstd -d` first)\n", f);
        return 1;
    }
    NvCapture c;
    std::string err;
    if (!nv_capture_read(bytes.data(), bytes.size(), &c, &err)) {
        std::fprintf(stderr, "replay: %s\n", err.c_str());
        return 1;
    }
    const int passes = std::max(1, std::atoi(arg(argc, argv, "--passes", "1")));
    const std::string sh = arg(argc, argv, "--shadows", "map");
    const Kelvin::ShadowPolicy policy = sh == "legacy" ? Kelvin::ShadowPolicy::Legacy
                                        : sh == "lit"  ? Kelvin::ShadowPolicy::Lit
                                                       : Kelvin::ShadowPolicy::Map;
    mkdir(out, 0755);
    NvCpuRenderer r;
    int n = 0;
    bool ok = true;
    KelvinStats st;
    const std::uint64_t flips = nv_capture_replay(c, r, passes, policy, [&](const NvSurface& s) {
        Image img;
        char name[32];
        std::snprintf(name, sizeof name, "/flip_%02d.png", n++);
        ok = r.read(s, &img) && write_file_bytes(std::string(out) + name, encode_png(img)) && ok;
    }, &st);
    std::printf("replay: %s preamble=%zu methods=%zu ram_mib=%.1f flips=%llu draws=%llu unsupported=%llu meta=\"%s\"\n",
                ok ? "ok" : "FAIL", c.preamble.size(), c.methods.size(), c.ram.size() / 1048576.0,
                static_cast<unsigned long long>(flips), static_cast<unsigned long long>(st.draws),
                static_cast<unsigned long long>(st.unsupported_features), c.meta.c_str());
    return ok && flips ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    const std::string cmd = argv[1];
    if (cmd == "replay") return replay(argc, argv);
    if (cmd == "glsl") {
        const char* f = arg(argc, argv, "--scene");
        if (!f) return usage();
        Scene s;
        std::string err;
        if (!load_scene_file(f, &s, &err)) {
            std::fprintf(stderr, "%s\n", err.c_str());
            return 1;
        }
        std::fputs(generate_combiner_glsl(s.combiner).c_str(), stdout);
        return 0;
    }
    const char* scenes = arg(argc, argv, "--scenes");
    const char* golden = arg(argc, argv, "--golden");
    const char* out = arg(argc, argv, "--out");
    if (!scenes || !golden || (cmd != "check" && cmd != "bless")) return usage();
    if (out) mkdir(out, 0755);
    int failures = 0, count = 0;
    for (const std::string& path : list_scenes(scenes)) {
        Scene s;
        std::string err;
        ++count;
        if (!load_scene_file(path, &s, &err)) {
            std::printf("FAIL %s: %s\n", path.c_str(), err.c_str());
            ++failures;
            continue;
        }
        RenderOutput r = render_reference(s, 1);
        const std::string gpath = std::string(golden) + "/" + s.name + ".pam";
        if (cmd == "bless") {
            if (!write_file_bytes(gpath, encode_pam(r.image))) {
                std::printf("FAIL %s: cannot write %s\n", s.name.c_str(), gpath.c_str());
                ++failures;
            } else {
                std::printf("blessed %s (%dx%d)\n", s.name.c_str(), s.w, s.h);
            }
            continue;
        }
        std::vector<std::uint8_t> bytes;
        Image g;
        if (!read_file_bytes(gpath, &bytes) || !decode_pam(bytes, &g)) {
            std::printf("FAIL %s: missing or unreadable golden %s (run bless in a PR that says why)\n", s.name.c_str(), gpath.c_str());
            ++failures;
            continue;
        }
        // CPU vs golden: same code, so only float differences across compilers are tolerated (1/255).
        CompareResult c = compare_images(r.image, g, nullptr, 1);
        bool ok = c.pass(1);
        std::printf("%s %-22s golden max %d mean %.3f", ok ? "ok  " : "FAIL", s.name.c_str(), c.max_delta, c.mean_delta);
        // Scale rule: 2x render box-downscaled to 1x must match the 1x render away from edges.
        if (s.scale_check) {
            RenderOutput r2 = render_reference(s, 2);
            Image down = box_downscale(r2.image, 2);
            std::vector<std::uint8_t> m = box_downscale_mask(r2.edge_mask, r2.image.w, r2.image.h, 2);
            for (std::size_t i = 0; i < m.size(); ++i) m[i] = m[i] || r.edge_mask[i];
            CompareResult cs = compare_images(r.image, down, &m, s.tolerance);
            bool sok = cs.over_tolerance <= s.max_outliers;
            std::printf(" | 2x->1x max %d outliers %zu", cs.max_delta, cs.over_tolerance);
            ok = ok && sok;
        }
        std::printf("\n");
        if (out) {
            write_file_bytes(std::string(out) + "/" + s.name + ".cpu.png", encode_png(r.image));
            if (!ok) write_file_bytes(std::string(out) + "/" + s.name + ".diff.png", encode_png(diff_image(r.image, g, nullptr, 1)));
        }
        if (!ok) ++failures;
    }
    std::printf("scenes: %d checked, %d failed\n", count, failures);
    return failures ? 1 : 0;
}
