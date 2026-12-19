// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch pgraph: per-pass GPU time (diagnostic, NGB_PGRAPH_GPU_PASSES=1; docs/perf/FRAME_BUDGET.md "rc8 GPU passes").
//
// The renderer writes one timestamp at every boundary between GPU work items of a command buffer: a render pass begun
// on a target, a transfer outside a pass (render-target or zeta clear on creation, MSAA resolve, texture upload, the
// flip's snapshot copy, a readback). Timestamps are only written outside render passes (a timestamp inside a pass may
// split it on a tiler), so the time of a segment is that of the pass or transfer plus the barriers in front of it.
// Segments are aggregated per class (kind, target size, depth, samples) with the draws they recorded, the blended
// ones, the ones drawn with the uber combiner, and the clears drawn as quads. Pure bookkeeping: no Vulkan here.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace ngb::pgraph {

enum class GpuSeg : std::uint8_t { Other, Pass, ClearImage, Resolve, Upload, Copy, Readback };

inline const char* gpu_seg_name(GpuSeg k) {
    switch (k) {
        case GpuSeg::Pass: return "pass";
        case GpuSeg::ClearImage: return "clear_image";
        case GpuSeg::Resolve: return "resolve";
        case GpuSeg::Upload: return "upload";
        case GpuSeg::Copy: return "copy";
        case GpuSeg::Readback: return "readback";
        default: return "other";
    }
}

struct GpuSegMeta {
    GpuSeg kind = GpuSeg::Other;
    int w = 0, h = 0;          // target (pass) or image (transfer) size in pixels; 0 when unknown
    bool depth = false;        // the pass has a zeta attachment
    std::uint8_t samples = 1;
    std::uint32_t draws = 0, blended = 0, uber = 0, quad_clears = 0, att_clears = 0;
};

class GpuPassStats {
public:
    struct Row {
        std::uint64_t n = 0, draws = 0, blended = 0, uber = 0, quad_clears = 0, att_clears = 0;
        double ms = 0, max_ms = 0;
    };
    using Key = std::tuple<int, int, int, int, int>;   // kind, w, h, depth, samples

    void add(const GpuSegMeta& m, double ms) {
        Row& r = rows_[Key{static_cast<int>(m.kind), m.w, m.h, m.depth ? 1 : 0, m.samples}];
        ++r.n;
        r.ms += ms;
        r.max_ms = std::max(r.max_ms, ms);
        r.draws += m.draws;
        r.blended += m.blended;
        r.uber += m.uber;
        r.quad_clears += m.quad_clears;
        r.att_clears += m.att_clears;
        total_ms_ += ms;
        ++segments_;
    }
    void note_overflow() { ++overflows_; }
    double total_ms() const { return total_ms_; }
    std::uint64_t segments() const { return segments_; }
    const std::map<Key, Row>& rows() const { return rows_; }

    // One line per class, costliest first (at most `top`), per flip: segments, GPU ms, draws, blended, uber, clears.
    std::string report(std::uint64_t flips, std::size_t top = 24) const {
        const double f = flips ? static_cast<double>(flips) : 1.0;
        std::vector<std::pair<Key, Row>> v(rows_.begin(), rows_.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.ms > b.second.ms; });
        std::string out;
        char t[320];
        std::snprintf(t, sizeof t, "gpu_passes flips=%llu segments=%llu gpu_ms_per_flip=%.3f overflows=%llu",
                      static_cast<unsigned long long>(flips), static_cast<unsigned long long>(segments_), total_ms_ / f,
                      static_cast<unsigned long long>(overflows_));
        out += t;
        for (std::size_t i = 0; i < v.size() && i < top; ++i) {
            const Key& k = v[i].first;
            const Row& r = v[i].second;
            std::snprintf(t, sizeof t,
                          "\ngpu_pass kind=%s size=%dx%d depth=%d samples=%d per_flip n=%.2f ms=%.3f share=%.1f%% "
                          "draws=%.1f blended=%.1f uber=%.1f quad_clears=%.2f att_clears=%.2f max_ms=%.3f",
                          gpu_seg_name(static_cast<GpuSeg>(std::get<0>(k))), std::get<1>(k), std::get<2>(k),
                          std::get<3>(k), std::get<4>(k), r.n / f, r.ms / f, total_ms_ > 0 ? 100.0 * r.ms / total_ms_ : 0.0,
                          r.draws / f, r.blended / f, r.uber / f, r.quad_clears / f, r.att_clears / f, r.max_ms);
            out += t;
        }
        return out;
    }

private:
    std::map<Key, Row> rows_;
    double total_ms_ = 0;
    std::uint64_t segments_ = 0, overflows_ = 0;
};

}  // namespace ngb::pgraph
