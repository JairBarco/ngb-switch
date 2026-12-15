// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: frame-time history with percentile statistics (RENDERER.md §12 "Report": mean, P95, P99, counts
// of frames over 33.3 / 50 / 100 ms) and the ADR 0004 "cadence" metric (share of presented intervals that differ
// from the nominal interval).
#pragma once
#include <cstddef>
#include <vector>

namespace ngb::gfx {

struct FrameStats {
    std::size_t count = 0;
    double mean = 0, stddev = 0, min = 0, max = 0;
    double p50 = 0, p95 = 0, p99 = 0;
    std::size_t over_33 = 0, over_50 = 0, over_100 = 0;  // strictly greater than 33.4 / 50.1 / 100.1 ms
};

// Fixed-capacity ring of frame times in milliseconds. Not thread-safe: owned by the render thread.
class FrameTimeHistory {
public:
    explicit FrameTimeHistory(std::size_t capacity = 600);  // 10 s at 60 fps
    void push(double ms);
    void clear();
    std::size_t size() const { return count_; }
    std::size_t capacity() const { return buf_.size(); }
    // Samples oldest first.
    std::vector<double> samples() const;
    // Nearest-rank percentile, p in [0, 100]. 0 when empty.
    double percentile(double p) const;
    FrameStats stats() const;
    // Share (0..1) of samples whose value differs from nominal_ms by more than tol_ms.
    double off_cadence_share(double nominal_ms, double tol_ms = 1.0) const;

private:
    std::vector<double> buf_;
    std::size_t head_ = 0, count_ = 0;
};

double percentile_of(std::vector<double> v, double p);

}  // namespace ngb::gfx
