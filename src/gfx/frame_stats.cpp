// SPDX-License-Identifier: GPL-3.0-or-later
#include "frame_stats.hpp"

#include <algorithm>
#include <cmath>

namespace ngb::gfx {

FrameTimeHistory::FrameTimeHistory(std::size_t capacity) : buf_(capacity ? capacity : 1, 0.0) {}

void FrameTimeHistory::push(double ms) {
    buf_[head_] = ms;
    head_ = (head_ + 1) % buf_.size();
    if (count_ < buf_.size()) ++count_;
}

void FrameTimeHistory::clear() { head_ = count_ = 0; }

std::vector<double> FrameTimeHistory::samples() const {
    std::vector<double> out;
    out.reserve(count_);
    std::size_t start = (head_ + buf_.size() - count_) % buf_.size();
    for (std::size_t i = 0; i < count_; ++i) out.push_back(buf_[(start + i) % buf_.size()]);
    return out;
}

double percentile_of(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    p = std::min(std::max(p, 0.0), 100.0);
    // Nearest rank: the smallest value such that at least p% of samples are <= it.
    std::size_t rank = static_cast<std::size_t>(std::ceil(p / 100.0 * v.size()));
    if (rank == 0) rank = 1;
    return v[rank - 1];
}

double FrameTimeHistory::percentile(double p) const { return percentile_of(samples(), p); }

FrameStats FrameTimeHistory::stats() const {
    FrameStats s;
    std::vector<double> v = samples();
    s.count = v.size();
    if (v.empty()) return s;
    double sum = 0, sq = 0;
    s.min = v[0];
    s.max = v[0];
    for (double x : v) {
        sum += x;
        sq += x * x;
        s.min = std::min(s.min, x);
        s.max = std::max(s.max, x);
        if (x > 33.4) ++s.over_33;
        if (x > 50.1) ++s.over_50;
        if (x > 100.1) ++s.over_100;
    }
    s.mean = sum / v.size();
    s.stddev = std::sqrt(std::max(0.0, sq / v.size() - s.mean * s.mean));
    std::sort(v.begin(), v.end());
    auto pr = [&](double p) {
        std::size_t rank = static_cast<std::size_t>(std::ceil(p / 100.0 * v.size()));
        return v[(rank ? rank : 1) - 1];
    };
    s.p50 = pr(50);
    s.p95 = pr(95);
    s.p99 = pr(99);
    return s;
}

double FrameTimeHistory::off_cadence_share(double nominal_ms, double tol_ms) const {
    if (count_ == 0) return 0.0;
    std::size_t off = 0;
    for (double x : samples())
        if (std::fabs(x - nominal_ms) > tol_ms) ++off;
    return static_cast<double>(off) / count_;
}

}  // namespace ngb::gfx
