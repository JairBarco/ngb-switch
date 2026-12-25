// SPDX-License-Identifier: GPL-3.0-or-later
// Per-draw probe for the capture replays (RC13 plan-gfx section 7, R2: the Ryu broken-look investigation). Tooling only:
// `ngb-scene-tool replay` and `ngb-vk-replay` wrap their renderer in a DrawProbe; nothing in the game or the harness
// uses it. A DrawProbe forwards every NvRenderer call to its target and records one DrawRecord per draw:
//   - clip-space statistics of the draw's vertices: min |w|, max |x/w|, |y/w|, NaN/Inf and denormal components, and two
//     flags: |w| < kSmallW (a vertex at the eye plane) and |xy/w| beyond the guard band (the flung-vertex signature);
//   - the index range, the vertex and triangle counts, the draw kind (pre-transformed, indexed, raw FF, raw VP) and the
//     vertex program's hash (raw VP draws);
//   - blend, depth and the shadow-map stages of the draw state; the target surface;
//   - a "path" string the owner fills (the Vulkan replay: uber or specialised pipeline).
// Clip-space statistics need the vertices transformed: with `raw = false` (the default) the probe declines GPU FF/VP
// (Kelvin transforms on the CPU and every draw arrives with its clip-space vertices); with `raw = true` it mirrors the
// target, raw draws pass through as they would in the game, and their statistics are empty. A probe without a target
// records only (no rendering): run it with `raw = true` over the same capture to learn each draw's kind and program
// hash, then merge by draw index (Kelvin issues the draws in the same order either way).
// Captures and anything this writes hold game data: keep them local (never commit, attach or upload).
#pragma once
#include "../../src/gfx/image.hpp"
#include "../../src/gfx/nv_capture.hpp"
#include "../../src/gfx/nv_renderer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <string>
#include <vector>

namespace ngbt_probe {

using namespace ngb::gfx;

constexpr float kSmallW = 1e-3f;

struct DrawRecord {
    std::uint64_t index = 0;   // 0-based, in Kelvin's draw order over the whole replay
    char kind = 'p';           // p pre-transformed list, i indexed, f raw FF, v raw VP
    std::uint32_t surface = 0;
    int sw = 0, sh = 0;
    std::uint32_t vertices = 0, triangles = 0, idx_min = 0, idx_max = 0;
    bool has_clip = false;     // clip-space statistics below are valid
    float min_abs_w = 0, max_ndc_x = 0, max_ndc_y = 0;
    std::uint32_t nan_inf = 0, denorm = 0;
    bool small_w = false, outside = false;
    std::uint64_t vp_hash = 0;
    bool blend = false;
    std::uint32_t sfactor = 0, dfactor = 0, equation = 0;
    bool depth_test = false, depth_write = false;
    unsigned depth_func = 0;
    int shadow_stages = 0;     // stages in Shadow mode
    std::string path;          // owner-defined (e.g. uber / spec)
    bool flagged() const { return small_w || outside || nan_inf > 0; }
};

inline std::string report_line(const DrawRecord& d) {
    char b[512];
    std::snprintf(b, sizeof b,
                  "draw=%llu kind=%c surf=0x%x %dx%d verts=%u tris=%u idx=%u..%u clip=%d min_abs_w=%.6g max_ndc_x=%.4g "
                  "max_ndc_y=%.4g nan_inf=%u denorm=%u vp=%016llx path=%s blend=%d:%x/%x/%x depth=%d:%u:%d shadow=%d flags=%s%s%s",
                  static_cast<unsigned long long>(d.index), d.kind, d.surface, d.sw, d.sh, d.vertices, d.triangles, d.idx_min,
                  d.idx_max, d.has_clip ? 1 : 0, d.min_abs_w, d.max_ndc_x, d.max_ndc_y, d.nan_inf, d.denorm,
                  static_cast<unsigned long long>(d.vp_hash), d.path.empty() ? "-" : d.path.c_str(), d.blend ? 1 : 0, d.sfactor,
                  d.dfactor, d.equation, d.depth_test ? 1 : 0, d.depth_func, d.depth_write ? 1 : 0, d.shadow_stages,
                  d.small_w ? "small_w," : "", d.outside ? "guardband," : "", d.nan_inf ? "nan," : "");
    std::string s = b;
    if (!d.flagged()) s += "-";
    return s;
}

// "N" or "A-B" (inclusive); empty: none. False on a malformed range.
inline bool parse_range(const char* s, std::uint64_t* a, std::uint64_t* b) {
    if (!s || !*s) return false;
    char* end = nullptr;
    *a = std::strtoull(s, &end, 10);
    if (end == s) return false;
    *b = *a;
    if (*end == '-') {
        const char* t = end + 1;
        *b = std::strtoull(t, &end, 10);
        if (end == t) return false;
    }
    return *end == '\0' && *b >= *a;
}

class DrawProbe final : public NvRenderer {
public:
    struct Options {
        bool raw = false;        // pass raw FF/VP draws through (mirror the target) instead of CPU-transformed vertices
        float guardband = 8.0f;  // |x/w| or |y/w| beyond this (NDC) is flagged
    };
    // After every draw has been forwarded: the record (path still empty) and the surface it drew into. The owner may
    // fill rec.path, read the surface back, dump it.
    using AfterDraw = std::function<void(DrawRecord& rec, const NvSurface& s, const std::vector<NvVertex>* verts,
                                         const std::vector<std::uint32_t>* idx)>;

    DrawProbe(NvRenderer* target, Options o) : t_(target), o_(o) {}
    void set_after_draw(AfterDraw f) { after_ = std::move(f); }
    const std::vector<DrawRecord>& records() const { return recs_; }

    bool gpu_ff() const override { return o_.raw && (!t_ || t_->gpu_ff()); }
    bool gpu_vp() const override { return o_.raw && (!t_ || t_->gpu_vp()); }
    // Kelvin hands a built list (idx), never the index description, so the index range is known here.
    bool index_gen() const override { return false; }
    void set_quality(const NvQuality& q) override {
        if (t_) t_->set_quality(q);
    }
    bool texture_bc() const override { return t_ && t_->texture_bc(); }
    bool texture_movie() const override { return t_ && t_->texture_movie(); }
    bool shadow_maps() const override { return t_ && t_->shadow_maps(); }
    bool fatal() const override { return t_ && t_->fatal(); }
    void clear(const NvSurface& s, const IRect& r, const Vec4& c, unsigned m) override {
        if (t_) t_->clear(s, r, c, m);
    }
    void clear_zs(const NvSurface& s, const IRect& r, bool d, float dv, bool st, std::uint8_t sv) override {
        if (t_) t_->clear_zs(s, r, d, dv, st, sv);
    }
    bool read(const NvSurface& s, Image* out) override { return t_ && t_->read(s, out); }

    void draw(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& tris) override {
        DrawRecord r = begin(s, st, 'p');
        r.vertices = static_cast<std::uint32_t>(tris.size());
        r.triangles = r.vertices / 3;
        r.idx_max = r.vertices ? r.vertices - 1 : 0;
        clip_stats(tris, nullptr, &r);
        if (t_) t_->draw(s, st, tris);
        finish(r, s, &tris, nullptr);
    }
    void draw_indexed(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& verts,
                      const std::vector<std::uint32_t>& idx) override {
        DrawRecord r = begin(s, st, 'i');
        r.vertices = static_cast<std::uint32_t>(verts.size());
        r.triangles = static_cast<std::uint32_t>(idx.size() / 3);
        index_range(idx, &r);
        clip_stats(verts, &idx, &r);
        if (t_) t_->draw_indexed(s, st, verts, idx);
        finish(r, s, &verts, &idx);
    }
    void draw_ff(const NvSurface& s, const NvDrawState& st, const NvFfDraw& d) override {
        DrawRecord r = begin(s, st, 'f');
        r.vertices = d.vertices;
        if (d.idx) {
            r.triangles = static_cast<std::uint32_t>(d.idx->size() / 3);
            index_range(*d.idx, &r);
        }
        if (t_) t_->draw_ff(s, st, d);
        finish(r, s, nullptr, d.idx);
    }
    void draw_vp(const NvSurface& s, const NvDrawState& st, const NvVpDraw& d) override {
        DrawRecord r = begin(s, st, 'v');
        r.vertices = d.vertices;
        r.vp_hash = d.program_hash;
        if (d.idx) {
            r.triangles = static_cast<std::uint32_t>(d.idx->size() / 3);
            index_range(*d.idx, &r);
        }
        if (t_) t_->draw_vp(s, st, d);
        finish(r, s, nullptr, d.idx);
    }

    // Clip-space statistics of the vertices `idx` names (all of them when null).
    static void clip_stats(const std::vector<NvVertex>& v, const std::vector<std::uint32_t>* idx, DrawRecord* r) {
        r->has_clip = true;
        r->min_abs_w = std::numeric_limits<float>::infinity();
        auto one = [&](const NvVertex& x) {
            for (float c : x.pos) {
                if (!std::isfinite(c)) ++r->nan_inf;
                else if (c != 0.0f && std::fpclassify(c) == FP_SUBNORMAL) ++r->denorm;
            }
            const float w = x.pos[3];
            if (!std::isfinite(w)) return;
            r->min_abs_w = std::min(r->min_abs_w, std::fabs(w));
            if (w != 0.0f) {
                r->max_ndc_x = std::max(r->max_ndc_x, std::fabs(x.pos[0] / w));
                r->max_ndc_y = std::max(r->max_ndc_y, std::fabs(x.pos[1] / w));
            }
        };
        if (idx) {
            for (std::uint32_t i : *idx)
                if (i < v.size()) one(v[i]);
        } else {
            for (const NvVertex& x : v) one(x);
        }
        if (!std::isfinite(r->min_abs_w)) r->min_abs_w = 0;
    }

private:
    DrawRecord begin(const NvSurface& s, const NvDrawState& st, char kind) {
        DrawRecord r;
        r.index = next_++;
        r.kind = kind;
        r.surface = s.color_offset;
        r.sw = s.w;
        r.sh = s.h;
        r.blend = st.blend.enable;
        r.sfactor = st.blend.sfactor;
        r.dfactor = st.blend.dfactor;
        r.equation = st.blend.equation;
        r.depth_test = st.zs.depth_test;
        r.depth_write = st.zs.depth_write;
        r.depth_func = st.zs.depth_func;
        for (const NvTexStage& ts : st.stages) r.shadow_stages += ts.mode == NvTexMode::Shadow ? 1 : 0;
        return r;
    }
    void finish(DrawRecord& r, const NvSurface& s, const std::vector<NvVertex>* v, const std::vector<std::uint32_t>* idx) {
        if (r.has_clip) {
            r.small_w = r.min_abs_w < kSmallW;
            r.outside = r.max_ndc_x > o_.guardband || r.max_ndc_y > o_.guardband;
        }
        if (after_) after_(r, s, v, idx);
        recs_.push_back(r);
    }
    static void index_range(const std::vector<std::uint32_t>& idx, DrawRecord* r) {
        if (idx.empty()) return;
        const auto mm = std::minmax_element(idx.begin(), idx.end());
        r->idx_min = *mm.first;
        r->idx_max = *mm.second;
    }

    NvRenderer* t_;
    Options o_;
    AfterDraw after_;
    std::vector<DrawRecord> recs_;
    std::uint64_t next_ = 0;
};

// Merges a record-only raw pass (kinds, program hashes) into a stats pass, by draw index; a count mismatch leaves the
// stats pass as it is and returns false.
inline bool merge_raw(std::vector<DrawRecord>* stats, const std::vector<DrawRecord>& raw) {
    if (stats->size() != raw.size()) return false;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i].kind == 'f' || raw[i].kind == 'v') (*stats)[i].kind = raw[i].kind;
        (*stats)[i].vp_hash = raw[i].vp_hash;
    }
    return true;
}

// One vertex per line: index, clip x y z w, NDC x y (blank when w is 0 or not finite).
inline std::string verts_csv(const std::vector<NvVertex>& v, const std::vector<std::uint32_t>* idx) {
    std::string out = "i,x,y,z,w,ndc_x,ndc_y\n";
    char b[160];
    auto one = [&](std::uint32_t i) {
        if (i >= v.size()) return;
        const float* p = v[i].pos;
        if (p[3] != 0.0f && std::isfinite(p[3]))
            std::snprintf(b, sizeof b, "%u,%.9g,%.9g,%.9g,%.9g,%.6g,%.6g\n", i, p[0], p[1], p[2], p[3], p[0] / p[3], p[1] / p[3]);
        else
            std::snprintf(b, sizeof b, "%u,%.9g,%.9g,%.9g,%.9g,,\n", i, p[0], p[1], p[2], p[3]);
        out += b;
    };
    if (idx) {
        std::vector<std::uint32_t> u(idx->begin(), idx->end());
        std::sort(u.begin(), u.end());
        u.erase(std::unique(u.begin(), u.end()), u.end());
        for (std::uint32_t i : u) one(i);
    } else {
        for (std::uint32_t i = 0; i < v.size(); ++i) one(i);
    }
    return out;
}

// A probed replay, as both replay tools run it. The stats pass draws on `target` through a DrawProbe (CPU-transformed
// unless opt.raw), dumps draws in [dump_a, dump_b] (`dump` true) as <out>/draw_NNNNNN.png (the surface right after the
// draw; reading mid-frame is a flip for a GPU renderer's caches, so a dump run is not an identity run) and, with
// vertices, .verts.csv; `path` names the renderer path of each draw. Then a record-only raw pass over the same capture
// supplies kinds and program hashes. Writes <out>/draws.txt; returns the records (merged when the counts agree).
struct ProbedRun {
    std::vector<DrawRecord> recs;
    std::uint64_t flips = 0, flagged = 0;
    bool merged = false, ok = true;
};
inline ProbedRun run_probed(const NvCapture& c, NvRenderer& target, int passes, Kelvin::ShadowPolicy policy,
                            DrawProbe::Options opt, bool dump, std::uint64_t dump_a, std::uint64_t dump_b, const std::string& out,
                            const std::function<std::string()>& path, const std::function<void(const NvSurface&)>& present) {
    ProbedRun pr;
    DrawProbe probe(&target, opt);
    probe.set_after_draw([&](DrawRecord& rec, const NvSurface& s, const std::vector<NvVertex>* v, const std::vector<std::uint32_t>* idx) {
        if (path) rec.path = path();
        if (!dump || rec.index < dump_a || rec.index > dump_b) return;
        char name[48];
        std::snprintf(name, sizeof name, "/draw_%06llu", static_cast<unsigned long long>(rec.index));
        Image img;
        if (target.read(s, &img)) pr.ok = write_file_bytes(out + name + ".png", encode_png(img)) && pr.ok;
        if (v) {
            const std::string csv = verts_csv(*v, idx);
            pr.ok = write_file_bytes(out + name + ".verts.csv", std::vector<std::uint8_t>(csv.begin(), csv.end())) && pr.ok;
        }
    });
    pr.flips = nv_capture_replay(c, probe, passes, policy, present);
    pr.recs = probe.records();
    DrawProbe ids(nullptr, DrawProbe::Options{true, opt.guardband});
    nv_capture_replay(c, ids, passes, policy, [](const NvSurface&) {});
    pr.merged = merge_raw(&pr.recs, ids.records());
    std::string rep = "# per-draw report (tests/gfx/draw_probe.hpp): transform=";
    rep += opt.raw ? "raw (no clip statistics for raw draws)" : "cpu";
    char h[160];
    std::snprintf(h, sizeof h, " guardband=%g small_w=%g raw_merge=%s\n", opt.guardband, kSmallW,
                  pr.merged ? "ok" : "count-mismatch (kinds/vp hashes not merged)");
    rep += h;
    for (const DrawRecord& d : pr.recs) {
        rep += report_line(d) + "\n";
        pr.flagged += d.flagged() ? 1 : 0;
    }
    pr.ok = write_file_bytes(out + "/draws.txt", std::vector<std::uint8_t>(rep.begin(), rep.end())) && pr.ok;
    return pr;
}

}  // namespace ngbt_probe
