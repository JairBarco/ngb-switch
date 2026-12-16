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

Vec4 texel(const NvTexStage& st, int x, int y) {
    const NvTexture& t = *st.tex;
    bool bx = false, by = false;
    double cx = wrap_coord(st.wrap_u, x + 0.5, t.w, &bx), cy = wrap_coord(st.wrap_v, y + 0.5, t.h, &by);
    if (bx || by) return st.border;
    const int ix = std::min(t.w - 1, std::max(0, static_cast<int>(std::floor(cx))));
    const int iy = std::min(t.h - 1, std::max(0, static_cast<int>(std::floor(cy))));
    const std::uint8_t* p = &t.rgba[(static_cast<std::size_t>(iy) * t.w + ix) * 4];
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

Vec4 nv_sample(const NvTexStage& st, double s, double t, double q) {
    if (st.mode == NvTexMode::None) return Vec4{0, 0, 0, 1};
    if (st.mode == NvTexMode::PassThru) return Vec4{clamp01(s), clamp01(t), 0, 1};  // (U) r,g = s,t
    if (!st.tex || st.tex->w <= 0 || st.tex->h <= 0) return Vec4{0, 0, 0, 1};
    if (q != 0) { s /= q; t /= q; }
    const NvTexture& tx = *st.tex;
    double u = st.unnormalized ? s : s * tx.w;
    double v = st.unnormalized ? t : t * tx.h;
    // Magnification vs minification is not tracked per pixel here: use the magnification filter.
    if (!st.mag_linear) return texel(st, static_cast<int>(std::floor(u)), static_cast<int>(std::floor(v)));
    u -= 0.5;
    v -= 0.5;
    const int x0 = static_cast<int>(std::floor(u)), y0 = static_cast<int>(std::floor(v));
    const double fx = u - x0, fy = v - y0;
    const Vec4 a = texel(st, x0, y0), b = texel(st, x0 + 1, y0), c = texel(st, x0, y0 + 1), d = texel(st, x0 + 1, y0 + 1);
    auto mix = [](const Vec4& p, const Vec4& q2, double f) {
        return Vec4{p.r + (q2.r - p.r) * f, p.g + (q2.g - p.g) * f, p.b + (q2.b - p.b) * f, p.a + (q2.a - p.a) * f};
    };
    return mix(mix(a, b, fx), mix(c, d, fx), fy);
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

void NvCpuRenderer::draw(const NvSurface& s, const NvDrawState& st, const std::vector<NvVertex>& tris) {
    Target& t = target(s);
    const int W = t.w, H = t.h;
    IRect sc = st.scissor;
    if (sc.w() <= 0 || sc.h() <= 0) sc = IRect{0, 0, W, H};
    sc.x0 = std::max(sc.x0, 0); sc.y0 = std::max(sc.y0, 0); sc.x1 = std::min(sc.x1, W); sc.y1 = std::min(sc.y1, H);
    const Vec4 kc{((st.blend.color >> 16) & 255) / 255.0, ((st.blend.color >> 8) & 255) / 255.0,
                  (st.blend.color & 255) / 255.0, ((st.blend.color >> 24) & 255) / 255.0};
    const bool wmask[4] = {(st.color_mask & 0x00010000u) != 0, (st.color_mask & 0x00000100u) != 0,
                           (st.color_mask & 0x00000001u) != 0, (st.color_mask & 0x01000000u) != 0};
    for (std::size_t i = 0; i + 2 < tris.size(); i += 3) {
        const NvVertex* v[3] = {&tris[i], &tris[i + 1], &tris[i + 2]};
        if (v[0]->pos[3] <= 0 || v[1]->pos[3] <= 0 || v[2]->pos[3] <= 0) continue;  // no near clipping yet
        double sx[3], sy[3], iw[3];
        for (int k = 0; k < 3; ++k) {
            iw[k] = 1.0 / v[k]->pos[3];
            sx[k] = (v[k]->pos[0] * iw[k] + 1.0) * 0.5 * W;
            sy[k] = (v[k]->pos[1] * iw[k] + 1.0) * 0.5 * H;
        }
        double area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sy[1] - sy[0]) * (sx[2] - sx[0]);
        if (area == 0 || !std::isfinite(area)) continue;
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
                // Perspective-correct barycentrics.
                double l[3], sum = 0;
                for (int e = 0; e < 3; ++e) { l[e] = w[e] / area * iw[o[e]]; sum += l[e]; }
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
                for (int k = 0; k < 4; ++k) {
                    const Vec4 tc = vec([k](const NvVertex& q) { return q.t[k]; });
                    in.t[k] = nv_sample(st.stages[static_cast<std::size_t>(k)], tc.r, tc.g, tc.a);
                }
                double fog = 0;
                for (int e = 0; e < 3; ++e) fog += l[e] * v[o[e]]->fog;
                in.fog_factor = fog;
                in.fog_color = st.fog_color;
                Vec4 c = evaluate(st.combiner, in);
                float* d = &t.px[(static_cast<std::size_t>(y) * W + x) * 4];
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
