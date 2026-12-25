// SPDX-License-Identifier: GPL-3.0-or-later
// See probe_checks.hpp. Synthetic data only; nothing here reads game files.
#include "probe_checks.hpp"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstring>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

#include "../../../tests/gfx/nv_streams.hpp"   // the synthetic Kelvin scenes (no game data)
#include "../gfx_dk/dk_renderer.hpp"
#include "../gfx_dk/dk_timestamp.hpp"

namespace ngb::sw {

namespace {

void say(std::FILE* log, const char* fmt, ...) {
    if (!log) return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(log, fmt, ap);
    va_end(ap);
    std::fputc('\n', log);
    std::fflush(log);
}

struct Diff {
    bool ok = false;
    int max = -1;
    long over = -1;
};
// Per channel, RGB and alpha: pixels whose largest delta is over 2 (the stand-in's frame-diff rule: at most 8 of them).
Diff diff(const gfx::Image& a, const gfx::Image& b) {
    Diff d;
    if (a.w != b.w || a.h != b.h || a.w <= 0 || a.rgba.size() != b.rgba.size()) return d;
    d.max = 0;
    d.over = 0;
    for (std::size_t i = 0; i < a.rgba.size(); i += 4) {
        int m = 0;
        for (int c = 0; c < 4; ++c) m = std::max(m, std::abs(int(a.rgba[i + c]) - int(b.rgba[i + c])));
        d.max = std::max(d.max, m);
        if (m > 2) ++d.over;
    }
    d.ok = d.over <= 8;
    return d;
}

// One scene on deko3d and on the CPU reference (each from a fresh copy of the stream).
Diff scene_vs_cpu(DkNvRenderer& dk, const std::function<ngbt_nv::Stream()>& make) {
    gfx::NvCpuRenderer cpu;
    gfx::Image a, b;
    ngbt_nv::Stream s1 = make(), s2 = make();
    if (!ngbt_nv::run(s1, dk, &a) || !ngbt_nv::run(s2, cpu, &b)) return Diff{};
    return diff(a, b);
}

gfx::NvVertex v(float x, float y, float r, float g, float b) {
    gfx::NvVertex o;
    o.pos[0] = x;
    o.pos[1] = y;
    o.pos[2] = 0.5f;
    o.pos[3] = 1.0f;
    o.v0[0] = r;
    o.v0[1] = g;
    o.v0[2] = b;
    o.v0[3] = 1.0f;
    return o;
}

// Front-face winding, culling and the framebuffer origin. Two right triangles with the right angle at their top-left
// corner, one wound each way (in framebuffer space, y down), drawn with back faces culled: the CPU reference says
// which one is front-facing; deko3d must draw the same one, in the same place (top-left corner set, bottom-right
// corner of its box clear), and match the reference image. Then the two-sided and cull/alpha scenes.
bool check_winding(DkNvRenderer& dk, std::FILE* log) {
    gfx::NvSurface s;
    s.color_offset = 0x30000;
    s.w = s.h = 64;
    s.color_format = 8;
    gfx::NvDrawState st;
    st.combiner.fin.a = st.combiner.fin.b = st.combiner.fin.c = st.combiner.fin.e = st.combiner.fin.f = gfx::Input{};
    st.combiner.fin.d = gfx::Input{gfx::Reg::V0, gfx::Map::UnsignedIdentity, gfx::Chan::Rgb};
    st.combiner.fin.g = gfx::Input{gfx::Reg::V0, gfx::Map::UnsignedIdentity, gfx::Chan::Alpha};
    st.raster.cull = true;
    st.raster.cull_back = true;
    st.raster.cull_front = false;
    st.raster.front_ccw = true;
    // Left: top-left, bottom-left, top-right. Right: the same corners, top-left, top-right, bottom-left.
    // The legs are not at 45 degrees, so no edge runs through pixel centres (where only the fill rule's tie-break decides).
    const std::vector<gfx::NvVertex> tris = {v(-0.9f, -0.9f, 1, 0, 0), v(-0.9f, -0.12f, 1, 0, 0), v(-0.15f, -0.9f, 1, 0, 0),
                                             v(0.1f, -0.9f, 0, 1, 0), v(0.85f, -0.9f, 0, 1, 0), v(0.1f, -0.12f, 0, 1, 0)};
    auto render = [&](gfx::NvRenderer& r, gfx::Image* out) {
        r.clear(s, gfx::IRect{0, 0, s.w, s.h}, gfx::Vec4{0, 0, 0, 1}, 0xF);
        r.draw(s, st, tris);
        return r.read(s, out);
    };
    gfx::NvCpuRenderer cpu;
    gfx::Image a, b;
    const bool got = render(dk, &a) && render(cpu, &b);
    // The probe pixels: each triangle's right-angle corner (inside), and the far corner of its box (outside).
    auto lit = [](const gfx::Image& im, int x, int y) {
        const std::uint8_t* p = im.px(x, y);
        return p[0] > 128 || p[1] > 128;
    };
    const int lx = 6, rx = 38, ty = 6, by = 26;
    const bool dl = got && lit(a, lx, ty), dr = got && lit(a, rx, ty), cl = got && lit(b, lx, ty), cr = got && lit(b, rx, ty);
    const bool far_clear = got && !lit(a, lx + 20, by) && !lit(a, rx + 20, by);
    const Diff d = got ? diff(a, b) : Diff{};
    const Diff two = scene_vs_cpu(dk, ngbt_nv::scene_two_sided), cull = scene_vs_cpu(dk, ngbt_nv::scene_cull_alpha);
    const bool ok = got && dl == cl && dr == cr && (cl != cr) && far_clear && d.ok && two.ok && cull.ok;
    say(log,
        "DKPROBE check name=winding ok=%d drawn_left=%d drawn_right=%d want_left=%d want_right=%d far_clear=%d max=%d over=%ld "
        "two_sided_max=%d two_sided_over=%ld cull_alpha_max=%d cull_alpha_over=%ld",
        ok ? 1 : 0, dl, dr, cl, cr, far_clear ? 1 : 0, d.max, d.over, two.max, two.over, cull.max, cull.over);
    return ok;
}

// A zeta buffer sampled as a texture: the shadow-map scene (zeta as a compared texture, 2x2 PCF) against the CPU
// reference, with shadow maps on.
bool check_depth_tex(DkNvRenderer& dk, std::FILE* log) {
    dk.set_quality(gfx::NvQuality{});   // shadow_maps on by default
    const Diff d = scene_vs_cpu(dk, ngbt_nv::scene_shadow_map);
    say(log, "DKPROBE check name=depth_tex ok=%d shadow_maps=%d max=%d over=%ld", d.ok ? 1 : 0, dk.shadow_maps() ? 1 : 0, d.max, d.over);
    return d.ok;
}

// Draws with no vertex buffer bound: the GPU FF and VP paths read their attributes from a storage buffer and bind no
// vertex buffer. Each scene drawn that way and again with the CPU transform (vertex buffer bound) against the CPU
// reference; the raw draws must have happened.
bool check_no_vb(DkNvRenderer& dk, std::FILE* log) {
    const std::uint64_t ff0 = dk.work().ff_draws, vp0 = dk.work().vp_draws;
    const Diff light = scene_vs_cpu(dk, ngbt_nv::scene_ff_gpu_light), texgen = scene_vs_cpu(dk, ngbt_nv::scene_ff_gpu_texgen);
    dk.set_gpu_vp(true);
    const Diff vpops = scene_vs_cpu(dk, ngbt_nv::scene_vp_ops);
    const std::uint64_t ff = dk.work().ff_draws - ff0, vp = dk.work().vp_draws - vp0;
    dk.set_gpu_ff(false);
    dk.set_gpu_vp(false);
    const Diff cpu_light = scene_vs_cpu(dk, ngbt_nv::scene_ff_gpu_light), cpu_vp = scene_vs_cpu(dk, ngbt_nv::scene_vp_ops);
    dk.set_gpu_ff(true);
    dk.set_gpu_vp(pgraph::raw::kDefaultGpuVp);
    const bool ok = ff > 0 && vp > 0 && light.ok && texgen.ok && vpops.ok && cpu_light.ok && cpu_vp.ok;
    say(log,
        "DKPROBE check name=no_vb ok=%d ff_draws=%llu vp_draws=%llu ff_light_max=%d ff_light_over=%ld ff_texgen_max=%d "
        "ff_texgen_over=%ld vp_ops_max=%d vp_ops_over=%ld cpu_transform_light_over=%ld cpu_transform_vp_over=%ld",
        ok ? 1 : 0, static_cast<unsigned long long>(ff), static_cast<unsigned long long>(vp), light.max, light.over, texgen.max,
        texgen.over, vpops.max, vpops.over, cpu_light.over, cpu_vp.over);
    return ok;
}

// The timestamp unit: two timestamp reports, each in its own submit waited for, with a 200 ms CPU sleep between them.
// The CPU time between the two waits over the GPU ticks between the reports is the GPU's ns per tick (submit latency
// is a few microseconds against 200 ms). dk_timestamp.hpp assumes 625/384.
bool check_ts_unit(DkNvRenderer& dk, std::FILE* log, const ProbeClock& clock) {
    DkDevice dev = dk.device();
    if (!dev || !clock.now_ns || !clock.sleep_ns) return say(log, "DKPROBE check name=ts_unit ok=0 error=\"no device or clock\""), false;
    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, dev);
    qm.flags = DkQueueFlags_Graphics;
    DkQueue q = dkQueueCreate(&qm);
    DkMemBlockMaker mm;
    dkMemBlockMakerDefaults(&mm, dev, 2 * DK_MEMBLOCK_ALIGNMENT);
    mm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
    DkMemBlock mem = dkMemBlockCreate(&mm);
    DkCmdBufMaker cm;
    dkCmdBufMakerDefaults(&cm, dev);
    DkCmdBuf cb = q && mem ? dkCmdBufCreate(&cm) : nullptr;
    bool ok = false;
    double ns_per_tick = 0, cpu_ms = 0;
    unsigned long long ticks = 0;
    if (cb) {
        auto* rep = static_cast<std::uint8_t*>(dkMemBlockGetCpuAddr(mem));
        std::memset(rep, 0, 2 * dkts::kReportBytes);
        auto stamp = [&](int i) {
            dkCmdBufClear(cb);
            dkCmdBufAddMemory(cb, mem, DK_MEMBLOCK_ALIGNMENT, DK_MEMBLOCK_ALIGNMENT);
            dkCmdBufReportCounter(cb, DkCounter_Timestamp, dkMemBlockGetGpuAddr(mem) + static_cast<DkGpuAddr>(i) * dkts::kReportBytes);
            dkQueueSubmitCommands(q, dkCmdBufFinishList(cb));
            dkQueueWaitIdle(q);
            return clock.now_ns();
        };
        const std::uint64_t c0 = stamp(0);
        clock.sleep_ns(200'000'000);
        const std::uint64_t c1 = stamp(1);
        const std::uint64_t g0 = dkts::stamp(rep), g1 = dkts::stamp(rep + dkts::kReportBytes);
        cpu_ms = static_cast<double>(c1 - c0) / 1e6;
        ticks = g1 > g0 ? static_cast<unsigned long long>(g1 - g0) : 0;
        ns_per_tick = ticks ? cpu_ms * 1e6 / static_cast<double>(ticks) : 0;
        const double want = 625.0 / 384.0;
        ok = !dkQueueIsInErrorState(q) && ticks > 0 && std::fabs(ns_per_tick - want) / want < 0.02;
        dkCmdBufDestroy(cb);
    }
    say(log, "DKPROBE check name=ts_unit ok=%d cpu_ms=%.3f gpu_ticks=%llu ns_per_tick=%.4f want_ns_per_tick=%.4f gpu_ms_as_assumed=%.3f",
        ok ? 1 : 0, cpu_ms, ticks, ns_per_tick, 625.0 / 384.0, static_cast<double>(ticks) * 625.0 / 384.0 / 1e6);
    if (q) dkQueueDestroy(q);
    if (mem) dkMemBlockDestroy(mem);
    return ok;
}

}  // namespace

ProbeChecks run_probe_checks(DkNvRenderer& dk, std::FILE* log, const ProbeClock& clock) {
    ProbeChecks c;
    c.winding = check_winding(dk, log);
    c.depth_tex = check_depth_tex(dk, log);
    c.no_vb = check_no_vb(dk, log);
    c.ts_unit = check_ts_unit(dk, log, clock);
    say(log, "DKPROBE checks=%d/4 winding=%d depth_tex=%d no_vb=%d ts_unit=%d",
        int(c.winding) + int(c.depth_tex) + int(c.no_vb) + int(c.ts_unit), c.winding, c.depth_tex, c.no_vb, c.ts_unit);
    return c;
}

}  // namespace ngb::sw
