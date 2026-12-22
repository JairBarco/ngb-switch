// SPDX-License-Identifier: GPL-3.0-or-later
#include "nv_renderer.hpp"

#include <algorithm>
#include <cmath>

namespace ngb::gfx {

namespace {

inline double clamp01(double v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
inline double quant(double v) { return std::floor(clamp01(v) * 255.0 + 0.5) / 255.0; }

double wrap_coord(NvWrap w, double c, int n, bool* border) {
    // c in texels; returns a texel-space coordinate inside [0, n) (border: flagged when outside).
    switch (w) {
    case NvWrap::Wrap: c = std::fmod(c, n); if (c < 0) c += n; break;
    case NvWrap::Mirror: {
        double p = std::fmod(c, 2.0 * n);
        if (p < 0) p += 2.0 * n;
        c = p < n ? p : 2.0 * n - p;
        break;
    }
    case NvWrap::Clamp: c = std::min(std::max(c, 0.0), n - 1e-6); break;
    case NvWrap::Border: if (c < 0 || c >= n) *border = true; break;
    }
    return c;
}

Vec4 texel(const NvTexStage& st, int lv, int x, int y) {
    const NvTexture& t = *st.tex;
    const int tw = t.level_w(lv), th = t.level_h(lv);
    bool bx = false, by = false;
    double cx = wrap_coord(st.wrap_u, x + 0.5, tw, &bx), cy = wrap_coord(st.wrap_v, y + 0.5, th, &by);
    if (bx || by) return st.border;
    const int ix = std::min(tw - 1, std::max(0, static_cast<int>(std::floor(cx))));
    const int iy = std::min(th - 1, std::max(0, static_cast<int>(std::floor(cy))));
    const std::uint8_t* p = &t.level(lv)[(static_cast<std::size_t>(iy) * tw + ix) * 4];
    if (t.snorm) {   // as Vulkan's SNORM: max(-1, c / 127)
        auto sn = [](std::uint8_t b) { return std::max(-1.0, static_cast<std::int8_t>(b) / 127.0); };
        return Vec4{sn(p[0]), sn(p[1]), sn(p[2]), sn(p[3])};
    }
    return Vec4{p[0] / 255.0, p[1] / 255.0, p[2] / 255.0, p[3] / 255.0};
}

double factor(std::uint32_t f, const Vec4& s, const Vec4& d, const Vec4& k, int ch) {
    auto c = [&](const Vec4& v) { return ch == 0 ? v.r : ch == 1 ? v.g : ch == 2 ? v.b : v.a; };
    switch (f) {
    case 0x0000: return 0;
    case 0x0001: return 1;
    case 0x0300: return c(s);
    case 0x0301: return 1 - c(s);
    case 0x0302: return s.a;
    case 0x0303: return 1 - s.a;
    case 0x0304: return d.a;
    case 0x0305: return 1 - d.a;
    case 0x0306: return c(d);
    case 0x0307: return 1 - c(d);
    case 0x0308: return ch == 3 ? 1 : std::min(s.a, 1 - d.a);
    case 0x8001: return c(k);
    case 0x8002: return 1 - c(k);
    case 0x8003: return k.a;
    case 0x8004: return 1 - k.a;
    default: return 1;
    }
}

}  // namespace

bool nv_format_has_alpha(unsigned f) { return f == 0x08 || f == 0x06 || f == 0x07; }

double nv_bump_signed(double c) {
    const double b = std::floor(clamp01(c) * 255.0 + 0.5);
    return std::max(-1.0, (b >= 128.0 ? b - 256.0 : b) / 127.0);
}

void nv_bump_offset(const NvTexStage::NvBump& b, const Vec4& src, double* ds, double* dt) {
    const double du = b.src_signed ? src.b : nv_bump_signed(src.b), dv = b.src_signed ? src.g : nv_bump_signed(src.g);
    *ds = b.mat[0] * du + b.mat[2] * dv;
    *dt = b.mat[1] * du + b.mat[3] * dv;
}

double nv_bump_luminance(const NvTexStage::NvBump& b, const Vec4& src) { return clamp01(src.r * b.scale + b.offset); }

Vec4 nv_sample(const NvTexStage& st, double s, double t, double q, double lod) {
    if (st.mode == NvTexMode::None) return Vec4{0, 0, 0, 1};
    if (st.mode == NvTexMode::PassThru) return Vec4{clamp01(s), clamp01(t), 0, 1};  // (U) r,g = s,t
    if (st.mode == NvTexMode::BumpEnv || st.mode == NvTexMode::BumpEnvLum) q = 0;   // offset coordinates, not projected
    if (!st.tex || st.tex->w <= 0 || st.tex->h <= 0 || st.tex->rgba.empty()) return Vec4{0, 0, 0, 1};
    if (q != 0) { s /= q; t /= q; }
    const NvTexture& tx = *st.tex;
    auto mix = [](const Vec4& p, const Vec4& q2, double f) {
        return Vec4{p.r + (q2.r - p.r) * f, p.g + (q2.g - p.g) * f, p.b + (q2.b - p.b) * f, p.a + (q2.a - p.a) * f};
    };
    // Vulkan's selection: lod <= 0 magnifies (level 0, mag filter); above, the min filter on level round(lod)
    // (nearest) or between floor and floor + 1 (linear), clamped to the chain.
    auto at_level = [&](int lv, bool linear) {
        const double su = st.unnormalized ? s / tx.w : s, sv = st.unnormalized ? t / tx.h : t;
        double u = su * tx.level_w(lv), v = sv * tx.level_h(lv);
        if (!linear) return texel(st, lv, static_cast<int>(std::floor(u)), static_cast<int>(std::floor(v)));
        u -= 0.5;
        v -= 0.5;
        const int x0 = static_cast<int>(std::floor(u)), y0 = static_cast<int>(std::floor(v));
        const double fx = u - x0, fy = v - y0;
        const Vec4 a = texel(st, lv, x0, y0), b = texel(st, lv, x0 + 1, y0), c = texel(st, lv, x0, y0 + 1),
                   d = texel(st, lv, x0 + 1, y0 + 1);
        return mix(mix(a, b, fx), mix(c, d, fx), fy);
    };
    const int top = st.mip ? tx.levels() - 1 : 0;
    if (lod <= 0 || !std::isfinite(lod)) return at_level(0, st.mag_linear);
    if (st.mip == 0 || top == 0) return at_level(0, st.min_linear);
    const double l = std::min(lod, static_cast<double>(top));
    if (st.mip == 1) return at_level(std::min(top, static_cast<int>(std::floor(l + 0.5))), st.min_linear);
    const int l0 = static_cast<int>(std::floor(l)), l1 = std::min(top, l0 + 1);
    return mix(at_level(l0, st.min_linear), at_level(l1, st.min_linear), l - l0);
}

double nv_shadow_compare(unsigned func, double texel, double ref) {
    return nv_compare(func & 7, texel, ref) ? 1.0 : 0.0;
}

double nv_shadow_lookup(const float* z, int w, int h, double u, double v, double ref, unsigned func, bool linear) {
    if (!z || w <= 0 || h <= 0) return 1.0;
    auto at = [&](int x, int y) {
        x = std::min(w - 1, std::max(0, x));
        y = std::min(h - 1, std::max(0, y));
        return nv_shadow_compare(func, z[static_cast<std::size_t>(y) * w + x], ref);
    };
    const double cx = clamp01(u) * w, cy = clamp01(v) * h;
    if (!linear) return at(static_cast<int>(std::floor(cx)), static_cast<int>(std::floor(cy)));
    const double fx0 = cx - 0.5, fy0 = cy - 0.5;
    const int x0 = static_cast<int>(std::floor(fx0)), y0 = static_cast<int>(std::floor(fy0));
    const double fx = fx0 - x0, fy = fy0 - y0;
    const double top = at(x0, y0) + (at(x0 + 1, y0) - at(x0, y0)) * fx;
    const double bot = at(x0, y0 + 1) + (at(x0 + 1, y0 + 1) - at(x0, y0 + 1)) * fx;
    return top + (bot - top) * fy;
}

NvCpuRenderer::Target& NvCpuRenderer::target(const NvSurface& s) {
    Target& t = targets_[s.color_offset];
    if (t.w != s.w || t.h != s.h) {
        t.w = s.w;
        t.h = s.h;
        t.px.assign(static_cast<std::size_t>(std::max(0, s.w)) * std::max(0, s.h) * 4, 0.0f);
        for (std::size_t i = 3; i < t.px.size(); i += 4) t.px[i] = 1.0f;
    }
    return t;
}

void NvCpuRenderer::clear(const NvSurface& s, const IRect& r, const Vec4& c, unsigned mask) {
    Target& t = target(s);
    const int x0 = std::max(0, r.x0), y0 = std::max(0, r.y0), x1 = std::min(t.w, r.x1), y1 = std::min(t.h, r.y1);
    const double v[4] = {quant(c.r), quant(c.g), quant(c.b), quant(c.a)};
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x)
            for (int k = 0; k < 4; ++k)
                if (mask & (1u << k)) t.px[(static_cast<std::size_t>(y) * t.w + x) * 4 + k] = static_cast<float>(v[k]);
}

bool nv_compare(unsigned f, double a, double b) {
    switch (f & 7) {
    case kCmpNever: return false;
    case kCmpLess: return a < b;
    case kCmpEqual: return a == b;
    case kCmpLequal: return a <= b;
    case kCmpGreater: return a > b;
    case kCmpNotEqual: return a != b;
    case kCmpGequal: return a >= b;
    default: return true;
    }
}

std::uint8_t nv_stencil_op(unsigned op, std::uint8_t cur, std::uint8_t ref) {
    switch (op & 7) {
    case kStZero: return 0;
    case kStReplace: return ref;
    case kStIncrSat: return cur == 255 ? 255 : static_cast<std::uint8_t>(cur + 1);
    case kStDecrSat: return cur == 0 ? 0 : static_cast<std::uint8_t>(cur - 1);
    case kStInvert: return static_cast<std::uint8_t>(~cur);
    case kStIncrWrap: return static_cast<std::uint8_t>(cur + 1);
    case kStDecrWrap: return static_cast<std::uint8_t>(cur - 1);
    default: return cur;
    }
}

namespace {
NvVertex lerp_vertex(const NvVertex& a, const NvVertex& b, float t) {
    NvVertex r;
    const float* pa = reinterpret_cast<const float*>(&a);
    const float* pb = reinterpret_cast<const float*>(&b);
    float* pr = reinterpret_cast<float*>(&r);
    for (int i = 0; i < kNvVertexFloats; ++i) pr[i] = pa[i] + (pb[i] - pa[i]) * t;
    return r;
}
}  // namespace

int nv_clip_near(const NvVertex* in, NvVertex* out) {
    // Sutherland-Hodgman against w >= kNvNearW, z >= 0 and z <= w (the planes a Vulkan rasteriser clips with that
    // can change coverage; x and y fall into the guard band). Three planes on a triangle give at most 6 vertices.
    NvVertex a[8], b[8];
    int n = 3;
    for (int i = 0; i < 3; ++i) a[i] = in[i];
    auto dist = [](const NvVertex& v, int plane) {
        return plane == 0 ? v.pos[3] - kNvNearW : plane == 1 ? v.pos[2] : v.pos[3] - v.pos[2];
    };
    NvVertex* src = a;
    NvVertex* dst = b;
    for (int plane = 0; plane < 3 && n > 0; ++plane) {
        int m = 0;
        for (int i = 0; i < n; ++i) {
            const NvVertex& p = src[i];
            const NvVertex& q = src[(i + 1) % n];
            const float dp = dist(p, plane), dq = dist(q, plane);
            if (dp >= 0) dst[m++] = p;
            if ((dp >= 0) != (dq >= 0)) dst[m++] = lerp_vertex(p, q, dp / (dp - dq));
        }
        n = m;
        std::swap(src, dst);
    }
    for (int i = 0; i < n; ++i) out[i] = src[i];
    return n;
}

NvCpuRenderer::Zeta* NvCpuRenderer::zeta(const NvSurface& s) {
    if (!s.has_zeta()) return nullptr;
    Zeta& z = zetas_[s.zeta_offset];
    if (z.w != s.w || z.h != s.h) {
        z.w = s.w;
        z.h = s.h;
        const std::size_t n = static_cast<std::size_t>(std::max(0, s.w)) * std::max(0, s.h);
        z.z.assign(n, 1.0f);
        z.s.assign(n, 0);
    }
    return &z;
}

bool NvCpuRenderer::read_zs(const NvSurface& s, int x, int y, float* depth, std::uint8_t* stencil) const {
    auto it = zetas_.find(s.zeta_offset);
    if (!s.has_zeta() || it == zetas_.end() || x < 0 || y < 0 || x >= it->second.w || y >= it->second.h) return false;
    const std::size_t i = static_cast<std::size_t>(y) * it->second.w + x;
    if (depth) *depth = it->second.z[i];
    if (stencil) *stencil = it->second.s[i];
    return true;
}

void NvCpuRenderer::clear_zs(const NvSurface& s, const IRect& r, bool depth, float d, bool stencil, std::uint8_t sv) {
    target(s);
    Zeta* z = zeta(s);
    if (!z) return;
    const int x0 = std::max(0, r.x0), y0 = std::max(0, r.y0), x1 = std::min(z->w, r.x1), y1 = std::min(z->h, r.y1);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * z->w + x;
            if (depth) z->z[i] = d;
            if (stencil && s.has_stencil()) z->s[i] = sv;
        }
}

// Render to texture on the reference renderer: the stage's texture is the target's pixels as RGBA8 (quantised as
// read() does), tex_w x tex_h from the surface's top-left corner (texels outside the surface read black).
std::shared_ptr<const NvTexture> NvCpuRenderer::rt_texture(const NvRtSource& rt) const {
    auto it = targets_.find(rt.color_offset);
    if (it == targets_.end() || !rt.valid()) return nullptr;
    const Target& t = it->second;
    auto tex = std::make_shared<NvTexture>();
    tex->w = rt.tex_w;
    tex->h = rt.tex_h;
    tex->rgba.assign(static_cast<std::size_t>(rt.tex_w) * rt.tex_h * 4, 0);
    for (int y = 0; y < rt.tex_h; ++y)
        for (int x = 0; x < rt.tex_w; ++x) {
            std::uint8_t* d = &tex->rgba[(static_cast<std::size_t>(y) * rt.tex_w + x) * 4];
            if (x >= t.w || y >= t.h) {
                d[3] = 255;
                continue;
            }
            const float* p = &t.px[(static_cast<std::size_t>(y) * t.w + x) * 4];
            for (int c = 0; c < 4; ++c) d[c] = static_cast<std::uint8_t>(std::floor(clamp01(p[c]) * 255.0 + 0.5));
            if (rt.opaque) d[3] = 255;
        }
    return tex;
}

// Shadow-map stage on the reference renderer: (s, t, r) / q, (s, t) over the texture (texels for a linear one), the
// texture over the zeta buffer's top-left tex_w x tex_h, r / zdiv against the stored depth. Without a zeta buffer the
// stage reads lit (1, 1, 1, 1), as the Vulkan renderer does.
Vec4 NvCpuRenderer::shadow_sample(const NvTexStage& ts, const Zeta* z, const Vec4& tc) {
    if (!z || z->w <= 0 || z->h <= 0 || !ts.zs.valid()) return Vec4{1, 1, 1, 1};
    const double q = tc.a != 0 ? tc.a : 1.0;
    double u = tc.r / q, v = tc.g / q;
    const double ref = tc.b / q / static_cast<double>(ts.zs.zdiv);
    if (ts.unnormalized) {
        u /= ts.zs.tex_w;
        v /= ts.zs.tex_h;
    }
    u = clamp01(u) * ts.zs.tex_w / ts.zs.surf_w;
    v = clamp01(v) * ts.zs.tex_h / ts.zs.surf_h;
    const double c = nv_shadow_lookup(z->z.data(), z->w, z->h, u, v, ref, ts.zs.func, ts.mag_linear);
    return Vec4{c, c, c, c};
}

void NvCpuRenderer::draw(const NvSurface& s, const NvDrawState& st_in, const std::vector<NvVertex>& tris) {
    target(s);
    zeta(s);
    const NvDrawState* stp = &st_in;
    NvDrawState rt_state;
    for (std::size_t i = 0; i < st_in.stages.size(); ++i)
        if (st_in.stages[i].rt.valid()) {
            if (stp == &st_in) {
                rt_state = st_in;
                stp = &rt_state;
            }
            rt_state.stages[i].tex = rt_texture(st_in.stages[i].rt);
        }
    const NvDrawState& st = *stp;
    for (std::size_t i = 0; i < st.stages.size(); ++i) {
        const NvShadowSource& zs = st.stages[i].zs;
        auto zi = zetas_.find(zs.zeta_offset);
        shadow_z_[i] = st.stages[i].mode == NvTexMode::Shadow && zs.valid() && zi != zetas_.end() &&
                               !(s.has_zeta() && s.zeta_offset == zs.zeta_offset)
                           ? &zi->second
                           : nullptr;
    }
    for (std::size_t i = 0; i + 2 < tris.size(); i += 3) {
        const NvVertex* v = &tris[i];
        bool inside = true;
        for (int k = 0; k < 3; ++k)
            inside = inside && v[k].pos[3] >= kNvNearW && v[k].pos[2] >= 0 && v[k].pos[2] <= v[k].pos[3];
        if (inside) {
            raster_tri(s, st, &v[0], &v[1], &v[2]);
            continue;
        }
        NvVertex poly[6];
        const int n = nv_clip_near(v, poly);
        for (int k = 1; k + 1 < n; ++k) raster_tri(s, st, &poly[0], &poly[k], &poly[k + 1]);
    }
}

void NvCpuRenderer::raster_tri(const NvSurface& s, const NvDrawState& st, const NvVertex* v0, const NvVertex* v1,
                               const NvVertex* v2) {
    Target& t = target(s);
    Zeta* zb = zeta(s);
    const int W = t.w, H = t.h;
    IRect sc = st.scissor;
    if (sc.w() <= 0 || sc.h() <= 0) sc = IRect{0, 0, W, H};
    sc.x0 = std::max(sc.x0, 0); sc.y0 = std::max(sc.y0, 0); sc.x1 = std::min(sc.x1, W); sc.y1 = std::min(sc.y1, H);
    const Vec4 kc{((st.blend.color >> 16) & 255) / 255.0, ((st.blend.color >> 8) & 255) / 255.0,
                  (st.blend.color & 255) / 255.0, ((st.blend.color >> 24) & 255) / 255.0};
    const bool wmask[4] = {(st.color_mask & 0x00010000u) != 0, (st.color_mask & 0x00000100u) != 0,
                           (st.color_mask & 0x00000001u) != 0, (st.color_mask & 0x01000000u) != 0};
    const bool depth_test = zb && st.zs.depth_test;
    const bool stencil_test = zb && s.has_stencil() && st.zs.stencil_test;
    const double zscale = s.zeta_format == 1 ? 65535.0 : 16777215.0;
    {
        const NvVertex* v[3] = {v0, v1, v2};
        if (v[0]->pos[3] <= 0 || v[1]->pos[3] <= 0 || v[2]->pos[3] <= 0) return;
        double sx[3], sy[3], iw[3], zn[3];
        for (int k = 0; k < 3; ++k) {
            iw[k] = 1.0 / v[k]->pos[3];
            sx[k] = (v[k]->pos[0] * iw[k] + 1.0) * 0.5 * W;
            sy[k] = (v[k]->pos[1] * iw[k] + 1.0) * 0.5 * H;
            zn[k] = clamp01(v[k]->pos[2] * iw[k]);
        }
        double area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sy[1] - sy[0]) * (sx[2] - sx[0]);
        if (area == 0 || !std::isfinite(area)) return;
        // Polygon offset (map shadows only): factor * max |dz/dx|, |dz/dy| of the triangle's plane + units steps.
        double zbias = 0;
        if (st.raster.poly_offset) {
            const double dzdx = ((zn[1] - zn[0]) * (sy[2] - sy[0]) - (zn[2] - zn[0]) * (sy[1] - sy[0])) / area;
            const double dzdy = ((sx[1] - sx[0]) * (zn[2] - zn[0]) - (sx[2] - sx[0]) * (zn[1] - zn[0])) / area;
            zbias = st.raster.offset_factor * std::max(std::fabs(dzdx), std::fabs(dzdy)) + st.raster.offset_units / zscale;
        }
        // Vulkan's signed area is -area / 2: counter-clockwise (positive there) means area < 0 here.
        if (st.raster.cull) {
            const bool front = st.raster.front_ccw ? area < 0 : area > 0;
            if ((front && st.raster.cull_front) || (!front && st.raster.cull_back)) return;
        }
        int o[3] = {0, 1, 2};
        if (area < 0) { std::swap(o[1], o[2]); area = -area; }
        const double minx = std::min({sx[0], sx[1], sx[2]}), maxx = std::max({sx[0], sx[1], sx[2]});
        const double miny = std::min({sy[0], sy[1], sy[2]}), maxy = std::max({sy[0], sy[1], sy[2]});
        const int x0 = std::max(sc.x0, static_cast<int>(std::max(-1.0, std::floor(minx)))),
                  x1 = std::min(sc.x1 - 1, static_cast<int>(std::min(double(W), std::ceil(maxx))));
        const int y0 = std::max(sc.y0, static_cast<int>(std::max(-1.0, std::floor(miny)))),
                  y1 = std::min(sc.y1 - 1, static_cast<int>(std::min(double(H), std::ceil(maxy))));
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const double px = x + 0.5, py = y + 0.5;
                double w[3];
                bool inside = true;
                for (int e = 0; e < 3; ++e) {
                    const int a = o[(e + 1) % 3], b = o[(e + 2) % 3];
                    w[e] = (sx[b] - sx[a]) * (py - sy[a]) - (sy[b] - sy[a]) * (px - sx[a]);
                    const double dx = sx[b] - sx[a], dy = sy[b] - sy[a];
                    const bool top_left = (dy < 0) || (dy == 0 && dx > 0);
                    if (w[e] < 0 || (w[e] == 0 && !top_left)) inside = false;
                }
                if (!inside) continue;
                // Perspective-correct barycentrics for attributes; screen-linear ones for depth (as Vulkan does).
                double l[3], sum = 0, zf = 0;
                for (int e = 0; e < 3; ++e) {
                    zf += w[e] / area * zn[o[e]];
                    l[e] = w[e] / area * iw[o[e]];
                    sum += l[e];
                }
                for (double& le : l) le /= sum;
                auto at = [&](auto field, int c) {
                    double r = 0;
                    for (int e = 0; e < 3; ++e) r += l[e] * field(*v[o[e]])[c];
                    return r;
                };
                auto vec = [&](auto field) { return Vec4{at(field, 0), at(field, 1), at(field, 2), at(field, 3)}; };
                CombinerInputs in;
                in.v0 = vec([](const NvVertex& q) { return q.v0; });
                in.v1 = vec([](const NvVertex& q) { return q.v1; });
                // Texture LOD from the texel footprint of a one-pixel step in x and y (perspective-correct
                // coordinates evaluated at the neighbouring pixel centres; a GPU uses 2x2 quads, so the LOD can
                // differ slightly: goldens keep sampling away from level transitions).
                auto tc_at = [&](double qx, double qy, int k) {
                    double ww[3], ll[3], sm = 0;
                    for (int e = 0; e < 3; ++e) {
                        const int a = o[(e + 1) % 3], b = o[(e + 2) % 3];
                        ww[e] = (sx[b] - sx[a]) * (qy - sy[a]) - (sy[b] - sy[a]) * (qx - sx[a]);
                        ll[e] = ww[e] / area * iw[o[e]];
                        sm += ll[e];
                    }
                    Vec4 r;
                    double* rr[4] = {&r.r, &r.g, &r.b, &r.a};
                    for (int c = 0; c < 4; ++c) {
                        double acc = 0;
                        for (int e = 0; e < 3; ++e) acc += ll[e] / sm * v[o[e]]->t[k][c];
                        *rr[c] = acc;
                    }
                    return r;
                };
                for (int k = 0; k < 4; ++k) {
                    const NvTexStage& ts = st.stages[static_cast<std::size_t>(k)];
                    const Vec4 tc = vec([k](const NvVertex& q) { return q.t[k]; });
                    double lod = 0;
                    const bool bump = (ts.mode == NvTexMode::BumpEnv || ts.mode == NvTexMode::BumpEnvLum) && k > 0;
                    if (ts.tex && (ts.mode == NvTexMode::Project2D || bump)) {
                        const Vec4 tx1 = tc_at(px + 1, py, k), ty1 = tc_at(px, py + 1, k);
                        auto uv = [&](const Vec4& c) {
                            const double qq = c.a != 0 ? c.a : 1.0;
                            const double su = c.r / qq, sv = c.g / qq;
                            return std::pair<double, double>{ts.unnormalized ? su : su * ts.tex->w,
                                                             ts.unnormalized ? sv : sv * ts.tex->h};
                        };
                        const auto p0 = uv(tc), px1 = uv(tx1), py1 = uv(ty1);
                        const double dx = std::hypot(px1.first - p0.first, px1.second - p0.second);
                        const double dy = std::hypot(py1.first - p0.first, py1.second - p0.second);
                        const double m = std::max(dx, dy);
                        lod = (m > 0 ? std::log2(m) : -1.0) + static_cast<double>(ts.lod_bias);
                    }
                    if (ts.mode == NvTexMode::Shadow) {
                        in.t[k] = shadow_sample(ts, shadow_z_[static_cast<std::size_t>(k)], tc);
                        continue;
                    }
                    if (bump) {
                        // du, dv = b, g of the source stage's result; the offset in the stage's coordinate units.
                        const Vec4& src = in.t[static_cast<std::size_t>(std::min(ts.bump.input, k - 1))];
                        double os = 0, ot = 0;
                        nv_bump_offset(ts.bump, src, &os, &ot);
                        Vec4 c = nv_sample(ts, tc.r + os, tc.g + ot, 0, lod);
                        if (ts.mode == NvTexMode::BumpEnvLum) {
                            const double f = nv_bump_luminance(ts.bump, src);
                            c = Vec4{c.r * f, c.g * f, c.b * f, c.a};
                        }
                        in.t[k] = c;
                        continue;
                    }
                    in.t[k] = nv_sample(ts, tc.r, tc.g, tc.a, lod);
                }
                double fog = 0;
                for (int e = 0; e < 3; ++e) fog += l[e] * v[o[e]]->fog;
                in.fog_factor = fog;
                in.fog_color = st.fog_color;
                Vec4 c = evaluate(st.combiner, in);
                if (st.alpha.enable &&
                    !nv_compare(st.alpha.func, std::floor(clamp01(c.a) * 255.0 + 0.5), static_cast<double>(st.alpha.ref)))
                    continue;
                const std::size_t pi = static_cast<std::size_t>(y) * W + x;
                if (stencil_test || depth_test) {
                    std::uint8_t& sv = zb->s[pi];
                    const NvDepthStencil& z = st.zs;
                    auto apply = [&](unsigned op) {
                        if (!stencil_test) return;
                        const std::uint8_t nv = nv_stencil_op(op, sv, z.stencil_ref);
                        sv = static_cast<std::uint8_t>((sv & ~z.stencil_write_mask) | (nv & z.stencil_write_mask));
                    };
                    if (stencil_test && !nv_compare(z.stencil_func, z.stencil_ref & z.stencil_read_mask, sv & z.stencil_read_mask)) {
                        apply(z.op_fail);
                        continue;
                    }
                    const double zq = std::floor(clamp01(zf + zbias) * zscale + 0.5) / zscale;
                    if (depth_test && !nv_compare(z.depth_func, zq, zb->z[pi])) {
                        apply(z.op_zfail);
                        continue;
                    }
                    apply(z.op_zpass);
                    if (depth_test && z.depth_write) zb->z[pi] = static_cast<float>(zq);
                }
                float* d = &t.px[pi * 4];
                const Vec4 dst{d[0], d[1], d[2], d[3]};
                double outc[4] = {c.r, c.g, c.b, c.a};
                if (st.blend.enable) {
                    const double sc4[4] = {c.r, c.g, c.b, c.a}, dc4[4] = {dst.r, dst.g, dst.b, dst.a};
                    for (int k = 0; k < 4; ++k) {
                        const double fs = factor(st.blend.sfactor, c, dst, kc, k), fd = factor(st.blend.dfactor, c, dst, kc, k);
                        switch (st.blend.equation) {
                        case 0x800A: outc[k] = sc4[k] * fs - dc4[k] * fd; break;
                        case 0x800B: outc[k] = dc4[k] * fd - sc4[k] * fs; break;
                        case 0x8007: outc[k] = std::min(sc4[k], dc4[k]); break;
                        case 0x8008: outc[k] = std::max(sc4[k], dc4[k]); break;
                        default: outc[k] = sc4[k] * fs + dc4[k] * fd; break;
                        }
                    }
                }
                for (int k = 0; k < 4; ++k)
                    if (wmask[k]) d[k] = static_cast<float>(quant(outc[k]));
            }
    }
}

bool NvCpuRenderer::read(const NvSurface& s, Image* out) {
    auto it = targets_.find(s.color_offset);
    if (it == targets_.end()) return false;
    const Target& t = it->second;
    *out = Image(t.w, t.h);
    const bool alpha = nv_format_has_alpha(s.color_format);
    for (std::size_t i = 0; i < t.px.size(); ++i)
        out->rgba[i] = (!alpha && (i & 3) == 3) ? 255 : static_cast<std::uint8_t>(std::floor(clamp01(t.px[i]) * 255.0 + 0.5));
    return true;
}

}  // namespace ngb::gfx
