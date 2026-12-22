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
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace ngb::pgraph {

enum class GpuSeg : std::uint8_t { Other, Pass, ClearImage, Resolve, Upload, Copy, Readback, MovieFsr };

inline const char* gpu_seg_name(GpuSeg k) {
    switch (k) {
        case GpuSeg::Pass: return "pass";
        case GpuSeg::ClearImage: return "clear_image";
        case GpuSeg::Resolve: return "resolve";
        case GpuSeg::Upload: return "upload";
        case GpuSeg::Copy: return "copy";
        case GpuSeg::Readback: return "readback";
        case GpuSeg::MovieFsr: return "movie_fsr";   // FSR1 EASU + RCAS of one movie frame (settings v14)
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

// Ticks between two timestamps of one queue, wrap-safe for a queue family with fewer than 64 valid bits
// (VkQueueFamilyProperties::timestampValidBits; 0 or 64 = the full counter, then b < a counts as zero).
inline std::uint64_t gpu_ts_delta(std::uint64_t a, std::uint64_t b, unsigned valid_bits) {
    if (valid_bits == 0 || valid_bits >= 64) return b >= a ? b - a : 0;
    const std::uint64_t mask = (std::uint64_t{1} << valid_bits) - 1;
    return (b - a) & mask;
}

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

// ---- rc11 R1: the console GPU_PASSES table ------------------------------------------------------------------------
// Per scene class (the profiler's PROF_CLASS classes: menu, movie, loading, gameplay; "all" when the profiler is off):
// per pass, the GPU ms per flip (p50/p95 over the flips the pass ran in), its draws per flip and the share of them on
// the uber combiner (the rest ran specialised pipelines). Fed with the same segments as GpuPassStats; the owner calls
// end_flip() once per presented frame and close_scene(cls) when the profiler closes a scene (the flips since the
// previous close are that scene's). Bounded: kMaxPasses names per class and per scene, the rest share "other".

// Log-spaced millisecond histogram: bin 0 holds <= 0.01 ms, bin i (i >= 1) (0.01*1.15^(i-1), 0.01*1.15^i]; the last
// bin is open (above ~200 ms). Percentiles are the geometric middle of their bin (about 7 % either way).
class GpuMsHist {
public:
    static constexpr int kBins = 72;
    void add(double ms) {
        ++b_[bin(ms)];
        ++n_;
    }
    void merge(const GpuMsHist& o) {
        for (int i = 0; i < kBins; ++i) b_[i] += o.b_[i];
        n_ += o.n_;
    }
    std::uint64_t count() const { return n_; }
    double percentile(double p) const {
        if (!n_) return 0.0;
        const double want = std::max(1.0, std::ceil(p / 100.0 * static_cast<double>(n_)));
        std::uint64_t acc = 0;
        for (int i = 0; i < kBins; ++i) {
            acc += b_[i];
            if (static_cast<double>(acc) >= want) return mid(i);
        }
        return mid(kBins - 1);
    }
    static int bin(double ms) {
        if (!(ms > kLo)) return 0;
        const int i = 1 + static_cast<int>(std::floor(std::log(ms / kLo) / std::log(kStep)));
        return std::min(std::max(i, 1), kBins - 1);
    }
    static double mid(int i) { return i == 0 ? kLo / 2 : kLo * std::pow(kStep, i - 0.5); }

private:
    static constexpr double kLo = 0.01, kStep = 1.15;
    std::uint32_t b_[kBins] = {};
    std::uint64_t n_ = 0;
};

class GpuPassTable {
public:
    static constexpr int kClasses = 5;          // menu, movie, loading, gameplay (prof::SceneClass order), all
    static constexpr int kAll = 4;              // unclassified: the profiler is off
    static constexpr std::size_t kMaxPasses = 24;
    static constexpr std::uint64_t kOther = ~std::uint64_t{0};

    static const char* class_name(int c) {
        static const char* const n[kClasses] = {"menu", "movie", "loading", "gameplay", "all"};
        return c >= 0 && c < kClasses ? n[c] : "?";
    }
    // Pass name key: kind, size and depth/samples for render passes and resolves; the kind alone for other transfers
    // (an upload's size is not known and per-image sizes would only fragment the table).
    static std::uint64_t key_of(const GpuSegMeta& m) {
        const bool sized = m.kind == GpuSeg::Pass || m.kind == GpuSeg::Resolve;
        return static_cast<std::uint64_t>(m.kind) | (sized ? (static_cast<std::uint64_t>(m.w & 0xffff) << 8 |
                                                              static_cast<std::uint64_t>(m.h & 0xffff) << 24 |
                                                              static_cast<std::uint64_t>(m.depth ? 1 : 0) << 40 |
                                                              static_cast<std::uint64_t>(m.samples & 0xff) << 41)
                                                           : 0);
    }
    static std::string name_of(std::uint64_t k) {
        if (k == kOther) return "other";
        const auto kind = static_cast<GpuSeg>(k & 0xff);
        std::string n = gpu_seg_name(kind);
        if (kind == GpuSeg::Pass || kind == GpuSeg::Resolve) {
            char t[48];
            const unsigned samples = static_cast<unsigned>((k >> 41) & 0xff);
            std::snprintf(t, sizeof t, ":%ux%u%s", static_cast<unsigned>((k >> 8) & 0xffff),
                          static_cast<unsigned>((k >> 24) & 0xffff), (k >> 40) & 1 ? "z" : "");
            n += t;
            if (samples > 1) n += "x" + std::to_string(samples);
        }
        return n;
    }

    // One completed segment (its command buffer's fence was waited for: no stall here).
    void add(const GpuSegMeta& m, double ms) {
        Acc& a = slot(flip_, key_of(m));
        a.ms += ms;
        a.draws += m.draws;
        a.uber += m.uber;
        ++flip_segs_;
    }
    // Once per presented frame: the segments completed since the previous call become one flip of the open scene.
    void end_flip() {
        ++scene_.flips;
        if (flip_segs_) {
            double total = 0;
            for (const auto& kv : flip_) {
                Row& r = row(scene_.rows, kv.first);
                r.h.add(kv.second.ms);
                r.draws += kv.second.draws;
                r.uber += kv.second.uber;
                total += kv.second.ms;
                scene_.draws += kv.second.draws;
                scene_.uber += kv.second.uber;
            }
            scene_.total.add(total);
        }
        flip_.clear();
        flip_segs_ = 0;
    }
    // The open scene's flips go to class `cls` (0..kClasses-1); the next scene starts empty.
    void close_scene(int cls) {
        if (cls < 0 || cls >= kClasses) cls = kAll;
        Cls& c = cls_[cls];
        c.flips += scene_.flips;
        c.draws += scene_.draws;
        c.uber += scene_.uber;
        c.total.merge(scene_.total);
        for (const auto& kv : scene_.rows) {
            Row& r = row(c.rows, kv.first);
            r.h.merge(kv.second.h);
            r.draws += kv.second.draws;
            r.uber += kv.second.uber;
        }
        scene_ = Cls();
    }
    std::uint64_t flips(int cls) const { return cls >= 0 && cls < kClasses ? cls_[cls].flips : 0; }

    // "GPU_PASSES ..." lines without the prefix, '\n' separated: a header, then per class with flips one summary line
    // and its `top` costliest passes (by mean ms per flip over the class's flips).
    std::string table(const std::string& header, std::size_t top = 6) const {
        std::string out = header;
        char t[256];
        for (int ci = 0; ci < kClasses; ++ci) {
            const Cls& c = cls_[ci];
            if (!c.flips) continue;
            const double f = static_cast<double>(c.flips);
            std::snprintf(t, sizeof t, "\ncls=%s flips=%llu gpu_ms=%.2f/%.2f draws=%.0f spec_pct=%.1f uber_pct=%.1f",
                          class_name(ci), static_cast<unsigned long long>(c.flips), c.total.percentile(50),
                          c.total.percentile(95), static_cast<double>(c.draws) / f, pct(c.draws - c.uber, c.draws),
                          pct(c.uber, c.draws));
            out += t;
            std::vector<std::pair<double, const std::pair<const std::uint64_t, Row>*>> v;
            for (const auto& kv : c.rows) v.push_back({mean_cost(kv.second), &kv});
            std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            for (std::size_t i = 0; i < v.size() && i < top; ++i) {
                const Row& r = v[i].second->second;
                const double n = static_cast<double>(r.h.count());
                std::snprintf(t, sizeof t, "\ncls=%s pass=%s ms=%.3f/%.3f in_pct=%.0f draws=%.0f uber_pct=%.1f",
                              class_name(ci), name_of(v[i].second->first).c_str(), r.h.percentile(50), r.h.percentile(95),
                              100.0 * n / f, n > 0 ? static_cast<double>(r.draws) / n : 0.0, pct(r.uber, r.draws));
                out += t;
            }
        }
        return out;
    }

private:
    struct Acc {
        double ms = 0;
        std::uint64_t draws = 0, uber = 0;
    };
    struct Row {
        GpuMsHist h;
        std::uint64_t draws = 0, uber = 0;
    };
    struct Cls {
        std::uint64_t flips = 0, draws = 0, uber = 0;
        GpuMsHist total;
        std::map<std::uint64_t, Row> rows;
    };
    template <class T>
    static T& slot_in(std::map<std::uint64_t, T>& m, std::uint64_t k) {
        auto it = m.find(k);
        if (it != m.end()) return it->second;
        if (m.size() >= kMaxPasses && k != kOther) return m[kOther];
        return m[k];
    }
    static Acc& slot(std::map<std::uint64_t, Acc>& m, std::uint64_t k) { return slot_in(m, k); }
    static Row& row(std::map<std::uint64_t, Row>& m, std::uint64_t k) { return slot_in(m, k); }
    static double pct(std::uint64_t a, std::uint64_t b) { return b ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : 0.0; }
    // Ranking only: the histogram's middle-of-bin mean is close enough to order passes.
    static double mean_cost(const Row& r) { return r.h.percentile(50) * static_cast<double>(r.h.count()); }

    std::map<std::uint64_t, Acc> flip_;
    std::uint64_t flip_segs_ = 0;
    Cls scene_;
    Cls cls_[kClasses];
};

}  // namespace ngb::pgraph
