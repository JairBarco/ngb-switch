// SPDX-License-Identifier: GPL-3.0-or-later
#include "scene.hpp"

#include "hash.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace ngb::gfx {

namespace {

std::vector<std::string> split_ws(const std::string& line) {
    std::istringstream is(line);
    std::vector<std::string> v;
    std::string t;
    while (is >> t) v.push_back(t);
    return v;
}

bool parse_vec4_csv(const std::string& s, Vec4* v) {
    double c[4];
    int n = 0;
    std::stringstream ss(s);
    std::string part;
    while (std::getline(ss, part, ',')) {
        if (n >= 4) return false;
        char* end = nullptr;
        c[n++] = std::strtod(part.c_str(), &end);
        if (end == part.c_str()) return false;
    }
    if (n != 4) return false;
    *v = {c[0], c[1], c[2], c[3]};
    return true;
}

bool parse_attrs(const std::vector<std::string>& t, std::size_t from, SceneVertex* v, std::string* err) {
    for (std::size_t i = from; i < t.size(); ++i) {
        auto eq = t[i].find('=');
        if (eq == std::string::npos) { *err = "bad attribute " + t[i]; return false; }
        std::string k = t[i].substr(0, eq), val = t[i].substr(eq + 1);
        if (k == "fog") { v->fog = std::atof(val.c_str()); continue; }
        Vec4* dst = k == "v0" ? &v->v0 : k == "v1" ? &v->v1 : k == "t0" ? &v->t[0] : k == "t1" ? &v->t[1]
                  : k == "t2" ? &v->t[2] : k == "t3" ? &v->t[3] : nullptr;
        if (!dst || !parse_vec4_csv(val, dst)) { *err = "bad attribute " + t[i]; return false; }
    }
    return true;
}

bool parse_ff_op(const std::string& s, FfOp* op) {
    for (int i = 0; i <= static_cast<int>(FfOp::BumpEnvMapLuminance); ++i)
        if (s == ff_op_name(static_cast<FfOp>(i))) { *op = static_cast<FfOp>(i); return true; }
    return false;
}

bool parse_ff_arg(const std::string& s, FfArg* a) {
    std::string base = s, mods;
    auto c = s.find(':');
    if (c != std::string::npos) { base = s.substr(0, c); mods = s.substr(c + 1); }
    if (base == "diffuse") a->src = FfSrc::Diffuse;
    else if (base == "current") a->src = FfSrc::Current;
    else if (base == "tex") a->src = FfSrc::Texture;
    else if (base == "tfactor") a->src = FfSrc::TFactor;
    else if (base == "specular") a->src = FfSrc::Specular;
    else return false;
    a->complement = mods.find('c') != std::string::npos;
    a->alpha_replicate = mods.find('a') != std::string::npos;
    return mods.find_first_not_of("ca") == std::string::npos;
}

}  // namespace

std::string parse_scene(const std::string& text, Scene* out) {
    Scene s;
    std::istringstream is(text);
    std::string line;
    int lineno = 0;
    std::vector<SceneVertex> pending;
    while (std::getline(is, line)) {
        ++lineno;
        auto hash = line.find('#');
        if (hash != std::string::npos) line = line.substr(0, hash);
        std::vector<std::string> t = split_ws(line);
        if (t.empty()) continue;
        const std::string at = "line " + std::to_string(lineno) + ": ";
        const std::string& k = t[0];
        std::string err;
        if (k == "scene" && t.size() == 2) s.name = t[1];
        else if (k == "desc") {
            const std::size_t d = line.find("desc") + 4;  // a bare "desc" has no text after it
            s.desc = d < line.size() ? line.substr(d + 1) : std::string();
        }
        else if (k == "size" && t.size() == 3) {
            s.w = std::atoi(t[1].c_str());
            s.h = std::atoi(t[2].c_str());
            if (s.w < 1 || s.h < 1 || s.w > 1024 || s.h > 1024) return at + "size out of range";
        } else if (k == "clear" && t.size() == 5) s.clear = {std::atof(t[1].c_str()), std::atof(t[2].c_str()), std::atof(t[3].c_str()), std::atof(t[4].c_str())};
        else if (k == "fog_color" && t.size() == 5) s.fog_color = {std::atof(t[1].c_str()), std::atof(t[2].c_str()), std::atof(t[3].c_str()), std::atof(t[4].c_str())};
        else if (k == "scissor" && t.size() == 5) s.scissor = {std::atoi(t[1].c_str()), std::atoi(t[2].c_str()), std::atoi(t[3].c_str()), std::atoi(t[4].c_str())};
        else if (k == "tolerance" && t.size() == 2) s.tolerance = std::atoi(t[1].c_str());
        else if (k == "max_outliers" && t.size() == 2) s.max_outliers = static_cast<std::size_t>(std::atol(t[1].c_str()));
        else if (k == "scale_check" && t.size() == 2) s.scale_check = t[1] == "on";
        else if (k == "v" && t.size() >= 3) {
            SceneVertex v;
            v.x = std::atof(t[1].c_str());
            v.y = std::atof(t[2].c_str());
            if (!parse_attrs(t, 3, &v, &err)) return at + err;
            pending.push_back(v);
            if (pending.size() == 3) {
                s.tris.push_back({pending[0], pending[1], pending[2]});
                pending.clear();
            }
        } else if (k == "rect" && t.size() >= 5) {
            SceneVertex v;
            if (!parse_attrs(t, 5, &v, &err)) return at + err;
            double x0 = std::atof(t[1].c_str()), y0 = std::atof(t[2].c_str()), x1 = std::atof(t[3].c_str()), y1 = std::atof(t[4].c_str());
            SceneVertex a = v, b = v, c = v, d = v;
            a.x = x0; a.y = y0; b.x = x1; b.y = y0; c.x = x1; c.y = y1; d.x = x0; d.y = y1;
            s.tris.push_back({a, b, c});
            s.tris.push_back({a, c, d});
        } else if (k == "rc_random" && t.size() == 3) {
            Rng rng(std::strtoull(t[1].c_str(), nullptr, 10));
            // random_config writes stages[0..n) and retries until the config validates: n outside 1..8 overflowed
            // the stage array or looped forever.
            const int n = std::atoi(t[2].c_str());
            if (n < 1 || n > static_cast<int>(kMaxCombinerStages)) return at + "rc_random stage count must be 1..8";
            s.combiner = random_config(rng, n);
        } else if (k.rfind("rc_", 0) == 0) {
            err = parse_combiner_line(line, &s.combiner);
            if (!err.empty()) return at + err;
        } else if (k == "ff_stage" && t.size() == 12 && t[2] == "color" && t[7] == "alpha") {
            int i = std::atoi(t[1].c_str());
            if (i < 0 || i > 3) return at + "ff_stage index";
            FfStage& st = s.ff.stages[static_cast<std::size_t>(i)];
            if (!parse_ff_op(t[3], &st.color_op) || !parse_ff_arg(t[4], &st.color_arg1) || !parse_ff_arg(t[5], &st.color_arg2) ||
                !parse_ff_arg(t[6], &st.color_arg0) || !parse_ff_op(t[8], &st.alpha_op) || !parse_ff_arg(t[9], &st.alpha_arg1) ||
                !parse_ff_arg(t[10], &st.alpha_arg2) || !parse_ff_arg(t[11], &st.alpha_arg0))
                return at + "bad ff_stage";
            s.uses_ff = true;
        } else if (k == "ff_tfactor" && t.size() == 5) {
            s.ff.tfactor = {std::atof(t[1].c_str()), std::atof(t[2].c_str()), std::atof(t[3].c_str()), std::atof(t[4].c_str())};
            s.uses_ff = true;
        } else if (k == "ff_specular" && t.size() == 2) {
            s.ff.specular_enable = t[1] == "on";
            s.uses_ff = true;
        } else if (k == "ff_fog" && t.size() == 2) {
            s.ff.fog_enable = t[1] == "on";
            s.uses_ff = true;
        } else {
            return at + "unknown directive '" + k + "'";
        }
    }
    if (!pending.empty()) return "vertex count is not a multiple of 3";
    if (s.name.empty()) return "missing 'scene <name>'";
    if (s.uses_ff) {
        std::string e = ff_to_combiner(s.ff, &s.combiner);
        if (!e.empty()) return "ff: " + e;
    }
    std::string v = validate(s.combiner);
    if (!v.empty()) return "combiner: " + v;
    *out = s;
    return "";
}

bool load_scene_file(const std::string& path, Scene* out, std::string* err) {
    std::ifstream f(path);
    if (!f) {
        *err = "cannot open " + path;
        return false;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    *err = parse_scene(ss.str(), out);
    return err->empty();
}

IRect scene_scissor(const Scene& s, int scale) {
    Size target{s.w * scale, s.h * scale};
    if (s.scissor.w() <= 0 || s.scissor.h() <= 0) return {0, 0, target.w, target.h};
    return scale_rect(s.scissor, scale, scale, target);
}

std::vector<float> scene_vertex_buffer(const Scene& s, int scale) {
    std::vector<float> v;
    v.reserve(s.tris.size() * 3 * kSceneVertexFloats);
    for (const auto& tri : s.tris)
        for (const SceneVertex& p : tri) {
            v.push_back(static_cast<float>(p.x * scale));
            v.push_back(static_cast<float>(p.y * scale));
            for (const Vec4* c : {&p.v0, &p.v1, &p.t[0], &p.t[1], &p.t[2], &p.t[3]}) {
                v.push_back(static_cast<float>(c->r));
                v.push_back(static_cast<float>(c->g));
                v.push_back(static_cast<float>(c->b));
                v.push_back(static_cast<float>(c->a));
            }
            v.push_back(static_cast<float>(p.fog));
        }
    return v;
}

namespace {

std::uint8_t q8(double x) {
    x = std::isnan(x) ? 0.0 : std::min(std::max(x, 0.0), 1.0);  // NaN survives min/max; the cast would be UB
    return static_cast<std::uint8_t>(std::floor(x * 255.0 + 0.5));
}

Vec4 lerp3(const Vec4& a, const Vec4& b, const Vec4& c, double wa, double wb, double wc) {
    return {a.r * wa + b.r * wb + c.r * wc, a.g * wa + b.g * wb + c.g * wc, a.b * wa + b.b * wb + c.b * wc,
            a.a * wa + b.a * wb + c.a * wc};
}

double seg_dist(double px, double py, double x0, double y0, double x1, double y1) {
    double dx = x1 - x0, dy = y1 - y0;
    double l2 = dx * dx + dy * dy;
    double t = l2 > 0 ? ((px - x0) * dx + (py - y0) * dy) / l2 : 0;
    t = std::min(std::max(t, 0.0), 1.0);
    double qx = x0 + t * dx - px, qy = y0 + t * dy - py;
    return std::sqrt(qx * qx + qy * qy);
}

}  // namespace

RenderOutput render_reference(const Scene& s, int scale) {
    RenderOutput out;
    const int W = s.w * scale, H = s.h * scale;
    out.image = Image(W, H);
    out.edge_mask.assign(static_cast<std::size_t>(W) * H, 0);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            std::uint8_t* p = out.image.px(x, y);
            p[0] = q8(s.clear.r); p[1] = q8(s.clear.g); p[2] = q8(s.clear.b); p[3] = q8(s.clear.a);
        }
    const IRect sc = scene_scissor(s, scale);
    for (const auto& tri : s.tris) {
        SceneVertex v[3] = {tri[0], tri[1], tri[2]};
        for (auto& p : v) { p.x *= scale; p.y *= scale; }
        double area = (v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[1].y - v[0].y) * (v[2].x - v[0].x);
        if (area == 0) continue;
        if (area < 0) { std::swap(v[1], v[2]); area = -area; }
        // Clamp in double before converting: a far-off (or NaN) vertex must not overflow the int cast (UB).
        auto to_px = [](double d, int hi) { return d >= 0 ? (d <= hi ? static_cast<int>(d) : hi) : (d < 0 ? -1 : hi); };
        int x0 = std::max(0, to_px(std::floor(std::min({v[0].x, v[1].x, v[2].x})), W) - 1);
        int x1 = std::min(W - 1, to_px(std::ceil(std::max({v[0].x, v[1].x, v[2].x})), W) + 1);
        int y0 = std::max(0, to_px(std::floor(std::min({v[0].y, v[1].y, v[2].y})), H) - 1);
        int y1 = std::min(H - 1, to_px(std::ceil(std::max({v[0].y, v[1].y, v[2].y})), H) + 1);
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const double px = x + 0.5, py = y + 0.5;
                const bool in_scissor = x >= sc.x0 && x < sc.x1 && y >= sc.y0 && y < sc.y1;
                for (int e = 0; e < 3; ++e) {
                    const SceneVertex& a = v[e];
                    const SceneVertex& b = v[(e + 1) % 3];
                    if (in_scissor && seg_dist(px, py, a.x, a.y, b.x, b.y) < 1.0)
                        out.edge_mask[static_cast<std::size_t>(y) * W + x] = 1;
                }
                if (!in_scissor) continue;
                // Edge functions; a pixel centre exactly on an edge counts only for "top-left" edges.
                double w[3];
                bool inside = true;
                for (int e = 0; e < 3; ++e) {
                    const SceneVertex& a = v[(e + 1) % 3];
                    const SceneVertex& b = v[(e + 2) % 3];
                    w[e] = (b.x - a.x) * (py - a.y) - (b.y - a.y) * (px - a.x);
                    const double dx = b.x - a.x, dy = b.y - a.y;
                    const bool top_left = (dy < 0) || (dy == 0 && dx > 0);
                    if (w[e] < 0 || (w[e] == 0 && !top_left)) inside = false;
                }
                if (!inside) continue;
                const double l0 = w[0] / area, l1 = w[1] / area, l2 = w[2] / area;
                CombinerInputs in;
                in.v0 = lerp3(v[0].v0, v[1].v0, v[2].v0, l0, l1, l2);
                in.v1 = lerp3(v[0].v1, v[1].v1, v[2].v1, l0, l1, l2);
                for (int k = 0; k < 4; ++k) in.t[k] = lerp3(v[0].t[k], v[1].t[k], v[2].t[k], l0, l1, l2);
                in.fog_factor = v[0].fog * l0 + v[1].fog * l1 + v[2].fog * l2;
                in.fog_color = s.fog_color;
                Vec4 c = evaluate(s.combiner, in);
                std::uint8_t* p = out.image.px(x, y);
                p[0] = q8(c.r); p[1] = q8(c.g); p[2] = q8(c.b); p[3] = q8(c.a);
            }
    }
    return out;
}

}  // namespace ngb::gfx
