// SPDX-License-Identifier: GPL-3.0-or-later
// Guard-band clip (src/gfx/guard_clip.hpp, NGB_PGRAPH_GUARD_CLIP): what it clips, keeps and drops; that a clipped
// triangle draws the same pixels on screen (the CPU reference, which never needed the clip); the env switch; and that
// Kelvin takes the CPU transform with it on. Synthetic data only, except the optional local-capture check below: with
// NGB_GUARD_CLIP_CAPTURE=<path to a local .ngbcap>, every draw of that capture the clip changes is checked (clipped
// vertices in the band, the same pixels as the unclipped draw on the CPU reference). The capture holds game data: it
// stays on the developer's machine, is read at run time and never copied into the repo or a test; CI skips this part.
#include "../../src/gfx/guard_clip.hpp"
#include "../../src/gfx/image.hpp"
#include "../../src/gfx/nv_capture.hpp"
#include "../../src/gfx/kelvin.hpp"
#include "nv_streams.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

using namespace ngb::gfx;

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}
NvVertex v(float x, float y, float w, float r = 1) {
    NvVertex o;
    o.pos[0] = x;
    o.pos[1] = y;
    o.pos[2] = 0.5f * w;
    o.pos[3] = w;
    o.v0[0] = r;
    o.v0[1] = 1 - r;
    o.v0[2] = 0;
    o.v0[3] = 1;
    return o;
}
double signed_area(const NvVertex& a, const NvVertex& b, const NvVertex& c) {
    const double ax = a.pos[0] / a.pos[3], ay = a.pos[1] / a.pos[3], bx = b.pos[0] / b.pos[3], by = b.pos[1] / b.pos[3],
                 cx = c.pos[0] / c.pos[3], cy = c.pos[1] / c.pos[3];
    return (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
}
// The pixels of one triangle list on the CPU reference (colour from v0).
Image render(const std::vector<NvVertex>& verts, const std::vector<std::uint32_t>& idx) {
    NvCpuRenderer r;
    NvSurface s;
    s.color_offset = 0x1000;
    s.w = 64;
    s.h = 48;
    s.color_format = 8;
    NvDrawState st;
    st.combiner.fin.a = st.combiner.fin.b = st.combiner.fin.c = st.combiner.fin.e = st.combiner.fin.f = Input{};
    st.combiner.fin.d = Input{Reg::V0, Map::UnsignedIdentity, Chan::Rgb};
    st.combiner.fin.g = Input{Reg::V0, Map::UnsignedIdentity, Chan::Alpha};
    r.clear(s, IRect{0, 0, s.w, s.h}, Vec4{0, 0, 0, 1}, 0xF);
    r.draw_indexed(s, st, verts, idx);
    Image img;
    r.read(s, &img);
    return img;
}
struct Rec final : NvRenderer {   // which path Kelvin took
    int ff = 0, cpu = 0;
    bool gpu_ff() const override { return true; }
    void draw_ff(const NvSurface&, const NvDrawState&, const NvFfDraw&) override { ++ff; }
    void clear(const NvSurface&, const IRect&, const Vec4&, unsigned) override {}
    void clear_zs(const NvSurface&, const IRect&, bool, float, bool, std::uint8_t) override {}
    void draw(const NvSurface&, const NvDrawState&, const std::vector<NvVertex>&) override { ++cpu; }
    void draw_indexed(const NvSurface&, const NvDrawState&, const std::vector<NvVertex>&, const std::vector<std::uint32_t>&) override {
        ++cpu;
    }
    bool read(const NvSurface&, Image*) override { return false; }
};

// Local-capture check: the draws of a capture whose triangles the clip changes, kept with their state.
struct Collect final : NvRenderer {
    struct Draw {
        std::uint64_t index;
        NvSurface s;
        NvDrawState st;
        std::vector<NvVertex> v;
        std::vector<std::uint32_t> idx;
    };
    std::vector<Draw> draws;
    std::uint64_t n = 0;
    std::size_t cap = 64;
    void keep(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& v, std::vector<std::uint32_t> idx) {
        const std::uint64_t i = n++;
        if (draws.size() >= cap) return;
        std::vector<NvVertex> cv = v;
        std::vector<std::uint32_t> ci = idx;
        if (guard_clip(cv, ci, 8.0f) == 0) return;
        draws.push_back(Draw{i, s, st, v, std::move(idx)});
    }
    void clear(const NvSurface&, const IRect&, const Vec4&, unsigned) override {}
    void clear_zs(const NvSurface&, const IRect&, bool, float, bool, std::uint8_t) override {}
    void draw(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& t) override {
        std::vector<std::uint32_t> idx(t.size());
        for (std::uint32_t i = 0; i < idx.size(); ++i) idx[i] = i;
        keep(s, st, t, std::move(idx));
    }
    void draw_indexed(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& v,
                      const std::vector<std::uint32_t>& idx) override {
        keep(s, st, v, idx);
    }
    bool read(const NvSurface&, Image*) override { return false; }
};
Image render_state(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& v, const std::vector<std::uint32_t>& idx) {
    NvCpuRenderer r;
    r.clear(s, IRect{0, 0, s.w, s.h}, Vec4{0, 0, 0, 1}, 0xF);
    r.clear_zs(s, IRect{0, 0, s.w, s.h}, true, 1.0f, true, 0);
    r.draw_indexed(s, st, v, idx);
    Image img;
    r.read(s, &img);
    return img;
}
void capture_check(const char* path) {
    std::vector<std::uint8_t> bytes;
    NvCapture c;
    std::string err;
    if (!read_file_bytes(path, &bytes) || !nv_capture_read(bytes.data(), bytes.size(), &c, &err)) {
        check(false, "local capture readable");
        return;
    }
    unsetenv("NGB_PGRAPH_GUARD_CLIP");   // Kelvin hands the unclipped draws; the clip runs here
    Collect col;
    nv_capture_replay(c, col, 1, Kelvin::ShadowPolicy::Map, [](const NvSurface&) {});
    std::size_t tris_in = 0, tris_out = 0, same = 0, bounds_ok = 0, px_over = 0;
    for (const Collect::Draw& d : col.draws) {
        std::vector<NvVertex> cv = d.v;
        std::vector<std::uint32_t> ci = d.idx;
        guard_clip(cv, ci, 8.0f);
        tris_in += d.idx.size() / 3;
        tris_out += ci.size() / 3;
        // Every emitted triangle not wholly behind the eye: in front of the near plane and inside the band.
        bool ok = true;
        for (std::size_t t = 0; t + 2 < ci.size(); t += 3) {
            const NvVertex* tri[3] = {&cv[ci[t]], &cv[ci[t + 1]], &cv[ci[t + 2]]};
            if (tri[0]->pos[3] < kNvNearW && tri[1]->pos[3] < kNvNearW && tri[2]->pos[3] < kNvNearW) continue;
            for (const NvVertex* p : tri)
                ok = ok && p->pos[3] >= kNvNearW * 0.999f && std::fabs(p->pos[0]) <= 8.0f * p->pos[3] * 1.0001f + 1e-6f &&
                     std::fabs(p->pos[1]) <= 8.0f * p->pos[3] * 1.0001f + 1e-6f;
        }
        bounds_ok += ok ? 1 : 0;
        const CompareResult r = compare_images(render_state(d.s, d.st, cv, ci), render_state(d.s, d.st, d.v, d.idx), nullptr, 1);
        same += !r.size_mismatch && r.over_tolerance == 0 ? 1 : 0;
        px_over += r.over_tolerance;
        if (r.over_tolerance)
            std::fprintf(stderr, "  capture draw %llu: %zu pixels over tolerance (max %d)\n", static_cast<unsigned long long>(d.index),
                         r.over_tolerance, r.max_delta);
    }
    std::printf("guard_clip capture: %zu clipped draws, triangles %zu -> %zu, in band %zu, same pixels %zu (pixels over %zu)\n",
                col.draws.size(), tris_in, tris_out, bounds_ok, same, px_over);
    check(!col.draws.empty(), "capture: some draws need the clip");
    check(bounds_ok == col.draws.size(), "capture: every clipped vertex inside the band and in front of the near plane");
    check(same == col.draws.size(), "capture: every clipped draw covers the same pixels on the CPU reference");
}
}  // namespace

int main() {
    {   // On screen: nothing changes.
        std::vector<NvVertex> vs = {v(-0.5f, -0.5f, 1), v(0.5f, -0.5f, 1), v(0, 0.5f, 1)};
        std::vector<std::uint32_t> idx = {0, 1, 2};
        check(guard_clip(vs, idx, 8.0f) == 0 && vs.size() == 3 && idx == std::vector<std::uint32_t>({0, 1, 2}), "on screen: untouched");
    }
    {   // A flung vertex at tiny w (the fight-12720 signature, |x/w| = 1600): clipped to |xy| <= G w, same pixels.
        std::vector<NvVertex> vs = {v(-0.8f, -0.6f, 1, 1), v(16.0f, -0.4f, 0.01f, 0), v(-0.2f, 0.9f, 1, 0.5f)};
        std::vector<std::uint32_t> idx = {0, 1, 2};
        const Image want = render(vs, idx);
        std::vector<NvVertex> cv = vs;
        std::vector<std::uint32_t> ci = idx;
        check(guard_clip(cv, ci, 8.0f) == 1 && ci.size() >= 3 && ci.size() % 3 == 0, "flung vertex: one triangle clipped");
        bool inside = true, winding = true;
        const double s0 = signed_area(vs[0], vs[1], vs[2]);
        for (std::size_t t = 0; t + 2 < ci.size(); t += 3) {
            for (int k = 0; k < 3; ++k) {
                const NvVertex& p = cv[ci[t + k]];
                inside = inside && std::fabs(p.pos[0]) <= 8.0f * p.pos[3] * 1.0001f && std::fabs(p.pos[1]) <= 8.0f * p.pos[3] * 1.0001f;
            }
            const double s = signed_area(cv[ci[t]], cv[ci[t + 1]], cv[ci[t + 2]]);
            winding = winding && (s == 0 || (s > 0) == (s0 > 0));
        }
        check(inside, "clipped vertices lie inside the guard band");
        check(winding, "winding kept");
        const Image got = render(cv, ci);
        const CompareResult c = compare_images(got, want, nullptr, 1);
        check(!c.size_mismatch && c.over_tolerance == 0, "on-screen pixels unchanged by the clip (CPU reference)");
    }
    {   // Wholly beyond the guard band (right of x = 8 w): dropped; crossing the eye plane with no far vertex, and wholly
        // behind it: left alone.
        std::vector<NvVertex> vs = {v(9, 0, 1), v(12, 1, 1), v(10, -1, 1), v(0, 0, -1), v(0.5f, 0, 1), v(0, 0.5f, 1),
                                    v(0, 0, -1), v(1, 0, -2), v(0, 1, -1)};
        std::vector<std::uint32_t> idx = {0, 1, 2, 3, 4, 5, 6, 7, 8};
        // The crossing one (3, 4, 5) is near-clipped now; the behind-the-eye one (6, 7, 8) stays as it was, last.
        check(guard_clip(vs, idx, 8.0f) == 2 && idx.size() >= 6 && idx[idx.size() - 3] == 6 && idx[idx.size() - 2] == 7 &&
                  idx.back() == 8,
              "off-screen dropped; eye-plane crossing near-clipped; behind-the-eye kept");
    }
    {   // Lex/UI review: front vertices inside the band, a behind-the-eye vertex with a huge |x|. The renderer's near clip
        // would make a vertex at w ~ near with |x/w| huge; the clip near-clips first, so nothing emitted is beyond the band.
        std::vector<NvVertex> vs = {v(-0.3f, -0.4f, 1, 1), v(0.5f, -0.2f, 1, 0), v(5000, 0.3f, -0.01f, 0.5f)};
        std::vector<std::uint32_t> idx = {0, 1, 2};
        const Image want = render(vs, idx);
        std::vector<NvVertex> cv = vs;
        std::vector<std::uint32_t> ci = idx;
        check(guard_clip(cv, ci, 8.0f) == 1 && !ci.empty(), "behind-the-eye flung vertex: crossing triangle clipped");
        bool ok = true;
        for (std::uint32_t i : ci) {
            const NvVertex& p = cv[i];
            ok = ok && p.pos[3] >= kNvNearW * 0.999f && std::fabs(p.pos[0]) <= 8.0f * p.pos[3] * 1.0001f + 1e-6f &&
                 std::fabs(p.pos[1]) <= 8.0f * p.pos[3] * 1.0001f + 1e-6f;
        }
        check(ok, "no emitted vertex beyond the band or behind the near plane");
        const CompareResult c = compare_images(render(cv, ci), want, nullptr, 1);
        check(!c.size_mismatch && c.over_tolerance == 0, "behind-the-eye flung vertex: same on-screen pixels (CPU reference)");
    }
    {   // Crossing the eye plane with a flung front vertex: clipped to w >= kNvNearW and the band, same on-screen pixels.
        std::vector<NvVertex> vs = {v(-0.3f, -0.4f, -1, 1), v(0.6f, -0.5f, 1, 0), v(20, 0.9f, 0.01f, 0.5f)};
        std::vector<std::uint32_t> idx = {0, 1, 2};
        const Image want = render(vs, idx);
        std::vector<NvVertex> cv = vs;
        std::vector<std::uint32_t> ci = idx;
        check(guard_clip(cv, ci, 8.0f) == 1 && !ci.empty(), "eye-plane crossing with a far vertex: clipped");
        bool ok = true;
        for (std::uint32_t i : ci) {
            const NvVertex& p = cv[i];
            ok = ok && p.pos[3] >= kNvNearW * 0.999f && std::fabs(p.pos[0]) <= 8.0f * p.pos[3] * 1.0001f + 1e-6f &&
                 std::fabs(p.pos[1]) <= 8.0f * p.pos[3] * 1.0001f + 1e-6f;
        }
        check(ok, "clipped vertices in front of the near plane and inside the band");
        const CompareResult c = compare_images(render(cv, ci), want, nullptr, 1);
        check(!c.size_mismatch && c.over_tolerance == 0, "crossing: on-screen pixels unchanged (CPU reference)");
    }
    {
        std::vector<NvVertex> vs = {v(0, 0, 1), v(50, 0, 0.01f), v(0, 1, 1)};
        std::vector<std::uint32_t> idx = {0, 1, 2};
        check(guard_clip(vs, idx, 0.5f) == 0 && idx.size() == 3, "G < 1: off");
    }

    unsetenv("NGB_PGRAPH_GUARD_CLIP");
    check(guard_clip_from_env() == 0.0f, "unset: off");
    for (const char* bad : {"", "0", "0.5", "-8", "x", "8x", "inf", "nan"}) {
        setenv("NGB_PGRAPH_GUARD_CLIP", bad, 1);
        check(guard_clip_from_env() == 0.0f, "invalid values: off");
    }
    setenv("NGB_PGRAPH_GUARD_CLIP", "8", 1);
    check(guard_clip_from_env() == 8.0f, "8");

    // Kelvin: with the switch on, FF draws take the CPU transform (the clip needs clip-space vertices); off, the GPU.
    for (const bool on : {false, true}) {
        if (on) setenv("NGB_PGRAPH_GUARD_CLIP", "8", 1);
        else unsetenv("NGB_PGRAPH_GUARD_CLIP");
        Rec r;
        ngbt_nv::Stream s = ngbt_nv::scene_ff_gpu_light();
        {
            Kelvin k(r, &s.ram);
            for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
        }
        check(on ? (r.ff == 0 && r.cpu > 0) : (r.ff > 0), on ? "switch on: CPU transform" : "switch off: GPU FF as before");
    }
    unsetenv("NGB_PGRAPH_GUARD_CLIP");

    if (const char* cap = std::getenv("NGB_GUARD_CLIP_CAPTURE")) capture_check(cap);
    else std::printf("guard_clip: local-capture check SKIP (NGB_GUARD_CLIP_CAPTURE unset)\n");

    if (failures) return 1;
    std::printf("guard_clip: OK\n");
    return 0;
}
