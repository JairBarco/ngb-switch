// SPDX-License-Identifier: GPL-3.0-or-later
#include "frame_hud.hpp"

#include <algorithm>
#include <cstdio>

#include "perf_overlay.hpp"

namespace ngb::overlay {

void FrameHud::push(const FrameSample& s) {
    if (ring_.size() < kWindow) { ring_.push_back(s); return; }
    ring_[head_] = s;
    head_ = (head_ + 1) % kWindow;
}

FrameSample FrameHud::at(std::size_t i) const { return ring_[(head_ + i) % ring_.size()]; }

double FrameHud::mean(std::size_t n) const {
    n = std::min(n, ring_.size());
    if (!n) return 0;
    double sum = 0;
    for (std::size_t i = ring_.size() - n; i < ring_.size(); ++i) sum += at(i).frame_ms;
    return sum / static_cast<double>(n);
}

static double mean_of(const std::vector<double>& v) {
    if (v.empty()) return -1;
    double s = 0;
    for (double x : v) s += x;
    return s / static_cast<double>(v.size());
}

double FrameHud::mean_cpu(std::size_t n) const {
    n = std::min(n, ring_.size());
    std::vector<double> v;
    for (std::size_t i = ring_.size() - n; i < ring_.size(); ++i)
        if (at(i).cpu_ms >= 0) v.push_back(at(i).cpu_ms);
    return mean_of(v);
}

double FrameHud::mean_gpu(std::size_t n) const {
    n = std::min(n, ring_.size());
    std::vector<double> v;
    for (std::size_t i = ring_.size() - n; i < ring_.size(); ++i)
        if (at(i).gpu_ms >= 0) v.push_back(at(i).gpu_ms);
    return mean_of(v);
}

static double nearest_rank(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    std::size_t k = static_cast<std::size_t>(p / 100.0 * static_cast<double>(v.size()) + 0.999999);
    k = std::min(std::max<std::size_t>(k, 1), v.size());
    return v[k - 1];
}

double FrameHud::percentile(double p, std::size_t n) const {
    n = std::min(n, ring_.size());
    std::vector<double> v;
    for (std::size_t i = ring_.size() - n; i < ring_.size(); ++i) v.push_back(at(i).frame_ms);
    return nearest_rank(v, p);
}

HudVerdict FrameHud::verdict(double budget) const {
    if (ring_.size() < kMeanWindow) return HudVerdict::NoData;
    if (mean(kMeanWindow) > budget * 1.05) return HudVerdict::Over;
    if (game_fps_ >= 0 && (game_fps_ <= 0 || 1000.0 / game_fps_ > budget * 1.05)) return HudVerdict::Over;
    if (game_speed_ >= 0 && game_speed_ < 0.95) return HudVerdict::Over;
    if (percentile(99, kSpikeWindow) > budget * 2.0) return HudVerdict::Spikes;
    return HudVerdict::Ok;
}

bool FrameHud::headroom_proven(double budget) const {
    if (ring_.size() < kWindow) return false;
    if (game_fps_ >= 0 && (game_fps_ <= 0 || 1000.0 / game_fps_ > budget * 1.03)) return false;
    std::vector<double> work;
    for (std::size_t i = 0; i < ring_.size(); ++i) {
        if (at(i).work_ms <= 0) return false;
        work.push_back(at(i).work_ms);
    }
    double wsum = 0;
    for (double w : work) wsum += w;
    return mean(kWindow) <= budget * 1.03 && percentile(99, kWindow) <= budget * 1.15 &&
           wsum / static_cast<double>(work.size()) <= budget * 0.80 && nearest_rank(work, 99) <= budget * 0.95;
}

static std::string f1(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.1f", v);
    return b;
}

void FrameHud::draw(DrawList& dl, int W, int H, Lang lang, bool hc, double budget, int scale) const {
    const int S = scale > 0 ? scale : (H >= 1000 ? 2 : 1);
    const int cw = kGlyphW * S, ch = kGlyphH * S, pad = 3 * S;
    const int cols = 34;
    const int sw = std::max(1, cols * cw / static_cast<int>(kGraphSamples));
    const int gw = sw * static_cast<int>(kGraphSamples);
    const int pw = std::max(cols * cw, gw) + 2 * pad;
    const int graph_h = 28 * S;
    // A fourth line with the CPU and GPU work, only once the presenter measures them (ADR 0031).
    const double cpu = ring_.empty() ? -1 : mean_cpu(kMeanWindow), gpu = ring_.empty() ? -1 : mean_gpu(kMeanWindow);
    const bool work_line = cpu >= 0 || gpu >= 0;
    const bool game_line = game_fps_ >= 0;
    const int ph = pad * 3 + ch * (3 + (work_line ? 1 : 0) + (game_line ? 1 : 0)) + graph_h;
    const int x = std::max(0, W - pw - 8 * S), y = 8 * S;
    const Color panel = hc ? rgba(0, 0, 0, 255) : rgba(10, 12, 18, 215);
    const Color text = hc ? rgba(255, 255, 255) : rgba(235, 238, 245);
    const Color dim = hc ? rgba(200, 200, 200) : rgba(150, 156, 170);
    dl.rect(x, y, pw, ph, panel);
    if (hc) dl.frame(x, y, pw, ph, S, text);
    const int tx = x + pad;
    int ty = y + pad;
    if (ring_.empty()) {
        dl.text(tx, ty, S, dim, tr(lang, Str::PerfNoData));
        return;
    }
    const double avg = mean(kMeanWindow);
    if (game_line) {
        // The game's rate first: that is what the player feels. The display line below is the presenter's pacing.
        char sp[24];
        std::snprintf(sp, sizeof sp, "%.0f%% ", game_speed_ * 100.0);
        dl.text(tx, ty, S, text,
                fit_text(std::string(tr(lang, Str::HudGame)) + " " + f1(game_fps_) + " fps  " +
                             (game_speed_ >= 0 ? std::string(sp) + tr(lang, Str::HudSpeed)
                                               : (game_fps_ > 0 ? f1(1000.0 / game_fps_) : std::string("-")) + " ms"),
                         cols));
        ty += ch;
    }
    dl.text(tx, ty, S, game_line ? dim : text,
            fit_text(std::string(tr(lang, game_line ? Str::HudDisplay : Str::HudAvg)) + " " + f1(avg) + " ms  " +
                         f1(avg > 0 ? 1000.0 / avg : 0) + " fps", cols));
    ty += ch;
    dl.text(tx, ty, S, dim, fit_text("P95 " + f1(percentile(95, kSpikeWindow)) + "  P99 " + f1(percentile(99, kSpikeWindow)) + "  " +
                                         tr(lang, Str::HudBudget) + " " + f1(budget), cols));
    ty += ch;
    if (work_line) {
        char rs[16] = "";
        if (render_scale_ > 0) std::snprintf(rs, sizeof rs, "  %.2fx", render_scale_);
        dl.text(tx, ty, S, dim, fit_text("CPU " + (cpu >= 0 ? f1(cpu) : std::string("-")) + "  GPU " +
                                             (gpu >= 0 ? f1(gpu) : std::string("-")) + " ms" + rs, cols));
        ty += ch;
    }
    ty += pad;
    // Graph: bars scaled so twice the budget fills the height; the line marks the budget.
    const double kMax = budget * 2.0;
    dl.rect(tx, ty, gw, graph_h, hc ? rgba(30, 30, 30) : rgba(0, 0, 0, 120));
    const std::size_t n = std::min(ring_.size(), kGraphSamples);
    for (std::size_t i = 0; i < n; ++i) {
        const double ms = at(ring_.size() - n + i).frame_ms;
        const int bh = std::max(1, static_cast<int>(std::min(ms, kMax) / kMax * graph_h));
        const int bx = tx + static_cast<int>(kGraphSamples - n + i) * sw;
        dl.rect(bx, ty + graph_h - bh, sw, bh, frame_time_color(ms * (16.7 / budget), hc));
    }
    dl.rect(tx, ty + graph_h / 2, gw, 1, hc ? rgba(255, 255, 255, 220) : rgba(255, 255, 255, 110));
    ty += graph_h + pad;
    const HudVerdict v = verdict(budget);
    if (v == HudVerdict::Over || v == HudVerdict::Spikes)
        dl.text(tx, ty, S, hc ? rgba(255, 70, 70) : rgba(240, 90, 90), tr(lang, v == HudVerdict::Over ? Str::HudOver : Str::HudSpikes));
    else
        dl.text(tx, ty, S, hc ? rgba(0, 255, 0) : rgba(90, 220, 120), tr(lang, Str::HudOk));
}

}  // namespace ngb::overlay
