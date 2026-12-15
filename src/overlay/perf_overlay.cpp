// SPDX-License-Identifier: GPL-3.0-or-later
#include "perf_overlay.hpp"

#include <algorithm>
#include <cstdio>

namespace ngb::overlay {

PerfOverlay::PerfOverlay() : history_(600) { graph_.reserve(kGraphSamples + 1); }

void PerfOverlay::push(const PerfSample& s) {
    history_.push(s.frame_ms);
    graph_.push_back(s);
    if (graph_.size() > kGraphSamples) graph_.erase(graph_.begin());
}

void PerfOverlay::set_pacer(const gfx::FramePacer& p) { set_pacer_counters(p.late_frames(), p.presented_frames(), p.rate_mode()); }

void PerfOverlay::set_pacer_counters(std::uint64_t late, std::uint64_t presented, gfx::RateMode m) {
    late_ = late; presented_ = presented; mode_ = m; have_pacer_ = true;
}

void PerfOverlay::clear() {
    history_.clear();
    graph_.clear();
    late_ = presented_ = 0;
    have_pacer_ = false;
}

static double mean_tail(const std::vector<PerfSample>& g, double PerfSample::*f, std::size_t n) {
    if (g.empty()) return 0;
    n = std::min(n, g.size());
    double sum = 0;
    for (std::size_t i = g.size() - n; i < g.size(); ++i) sum += g[i].*f;
    return sum / static_cast<double>(n);
}

double PerfOverlay::fps() const {
    double m = mean_tail(graph_, &PerfSample::frame_ms, 30);
    return m > 0 ? 1000.0 / m : 0;
}
double PerfOverlay::cpu_avg() const { return mean_tail(graph_, &PerfSample::cpu_ms, 30); }
double PerfOverlay::gpu_avg() const { return mean_tail(graph_, &PerfSample::gpu_ms, 30); }

Color frame_time_color(double ms, bool hc) {
    if (ms <= 17.5) return hc ? rgba(0, 255, 0) : rgba(90, 220, 120);
    if (ms <= 34.5) return hc ? rgba(255, 255, 0) : rgba(240, 200, 70);
    return hc ? rgba(255, 70, 70) : rgba(240, 90, 90);
}

static std::string f1(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.1f", v);
    return b;
}

static const char* rate_name(gfx::RateMode m) {
    switch (m) {
        case gfx::RateMode::Fps60: return "60";
        case gfx::RateMode::PresentCap30: return "30 cap";
        case gfx::RateMode::FullSpeed30: return "30 2-tick";
    }
    return "?";
}

void PerfOverlay::draw(DrawList& dl, int W, int H, Lang lang, bool hc, int scale) const {
    (void)W;
    const int S = scale > 0 ? scale : (H >= 1000 ? 2 : 1);
    const int cw = kGlyphW * S, ch = kGlyphH * S;
    const int pad = 3 * S;
    const int cols = 48;
    const int sw = std::max(1, cols * cw / static_cast<int>(kGraphSamples));  // pixels per sample
    const int gw = sw * static_cast<int>(kGraphSamples);
    const int pw = std::max(cols * cw, gw) + 2 * pad;
    const int graph_h = 40 * S;
    const int meter_h = 4 * S;
    const int x = 8 * S, y = 8 * S;
    const int ph = pad * 2 + ch * 3 + graph_h + pad + 2 * ch;
    const Color panel = hc ? rgba(0, 0, 0, 255) : rgba(10, 12, 18, 215);
    const Color text = hc ? rgba(255, 255, 255) : rgba(235, 238, 245);
    const Color dim = hc ? rgba(200, 200, 200) : rgba(150, 156, 170);
    dl.rect(x, y, pw, ph, panel);
    if (hc) dl.frame(x, y, pw, ph, S, text);
    int ty = y + pad;
    const int tx = x + pad;

    if (graph_.empty()) {
        dl.text(tx, ty, S, dim, tr(lang, Str::PerfNoData));
        return;
    }
    const double last = graph_.back().frame_ms;
    dl.text(tx, ty, S, text, fit_text(std::string(tr(lang, Str::PerfFps)) + " " + f1(fps()) + "  " + tr(lang, Str::PerfFrame) + " " + f1(last) + " ms", cols));
    ty += ch;
    dl.text(tx, ty, S, text, std::string(tr(lang, Str::PerfCpu)) + " " + f1(cpu_avg()) + " ms  " + tr(lang, Str::PerfGpu) + " " + f1(gpu_avg()) + " ms");
    ty += ch;
    gfx::FrameStats st = history_.stats();
    std::string l3 = "P95 " + f1(st.p95) + "  P99 " + f1(st.p99);
    if (have_pacer_) l3 += std::string("  ") + tr(lang, Str::PerfLate) + " " + std::to_string(late_) + "  " + tr(lang, Str::PerfMode) + " " + rate_name(mode_);
    dl.text(tx, ty, S, dim, fit_text(l3, cols));
    ty += ch + pad;

    // graph: bars scaled so 50 ms fills the height; guide lines at 16.7 and 33.3 ms
    const double kMax = 50.0;
    dl.rect(tx, ty, gw, graph_h, hc ? rgba(30, 30, 30) : rgba(0, 0, 0, 120));
    const std::size_t n = graph_.size();
    for (std::size_t i = 0; i < n; ++i) {
        double ms = std::min(graph_[i].frame_ms, kMax);
        int bh = std::max(1, static_cast<int>(ms / kMax * graph_h));
        int bx = tx + static_cast<int>(kGraphSamples - n + i) * sw;
        dl.rect(bx, ty + graph_h - bh, sw, bh, frame_time_color(graph_[i].frame_ms, hc));
    }
    for (double g : {16.7, 33.3}) {
        int gy = ty + graph_h - static_cast<int>(g / kMax * graph_h);
        dl.rect(tx, gy, gw, 1, hc ? rgba(255, 255, 255, 220) : rgba(255, 255, 255, 90));
    }
    ty += graph_h + pad;

    // CPU and GPU meters, full width = 33.3 ms
    const double vals[2] = {cpu_avg(), gpu_avg()};
    const char* names[2] = {tr(lang, Str::PerfCpu), tr(lang, Str::PerfGpu)};
    for (int k = 0; k < 2; ++k) {
        dl.text(tx, ty, S, dim, names[k]);
        const int bx = tx + 4 * cw, bw = pw - 2 * pad - 4 * cw;
        const int by = ty + (ch - meter_h) / 2;
        dl.rect(bx, by, bw, meter_h, hc ? rgba(60, 60, 60) : rgba(255, 255, 255, 40));
        int fw = static_cast<int>(std::min(vals[k], 33.3) / 33.3 * bw);
        dl.rect(bx, by, fw, meter_h, frame_time_color(vals[k] * 1.0, hc));
        ty += ch;
    }
}

}  // namespace ngb::overlay
