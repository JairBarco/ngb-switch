// SPDX-License-Identifier: GPL-3.0-or-later
// Presented-frame statistics for flash triage (NGB_FLASH_LOG, local harness only; no game data is written, only
// numbers): mean luma of the whole frame and of its centre, the fraction of near-white pixels, and a content hash.
// FlashDetector flags single presented frames far brighter than both neighbours (a "white flash") and frames equal to
// the one before the previous while different from the previous (a stale image shown again).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace ngb::pgraph {

struct FrameStats {
    double luma = 0;          // mean luma, 0..255 (Rec. 601 weights)
    double luma_centre = 0;   // mean luma of the centre (middle half of each axis)
    double white = 0;         // fraction of pixels with R, G and B all >= 235
    std::uint64_t hash = 0;   // FNV-1a over the RGB bytes (alpha ignored)
};

// RGBA8, w x h, tightly packed.
inline FrameStats frame_stats(const std::uint8_t* rgba, int w, int h) {
    FrameStats st;
    if (!rgba || w <= 0 || h <= 0) return st;
    std::uint64_t sum = 0, csum = 0, cn = 0, white = 0, hash = 1469598103934665603ull;
    const int cx0 = w / 4, cx1 = w - w / 4, cy0 = h / 4, cy1 = h - h / 4;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* p = rgba + static_cast<std::size_t>(y) * w * 4;
        const bool cy = y >= cy0 && y < cy1;
        for (int x = 0; x < w; ++x, p += 4) {
            const std::uint32_t l = 77u * p[0] + 150u * p[1] + 29u * p[2];   // luma x 256
            sum += l;
            if (cy && x >= cx0 && x < cx1) {
                csum += l;
                ++cn;
            }
            if (p[0] >= 235 && p[1] >= 235 && p[2] >= 235) ++white;
            hash = (hash ^ (static_cast<std::uint64_t>(p[0]) | p[1] << 8 | p[2] << 16)) * 1099511628211ull;
        }
    }
    const double n = static_cast<double>(w) * h;
    st.luma = sum / 256.0 / n;
    st.luma_centre = cn ? csum / 256.0 / static_cast<double>(cn) : st.luma;
    st.white = white / n;
    st.hash = hash;
    return st;
}

// Fed one presented frame at a time. A flash: frame i is brighter than both neighbours by more than `luma_jump` (or its
// white fraction exceeds both by `white_jump`), for runs of one or two frames. A stale frame: hash(i) == hash(i-2) and
// != hash(i-1) (an older image shown again between two newer ones: "twice").
class FlashDetector {
public:
    struct Event {
        std::uint64_t frame = 0;   // 0-based index of the flagged frame
        bool stale = false;        // false: brightness spike
        double delta = 0;          // spike: luma above the brighter neighbour (or white-fraction jump x 100)
    };
    double luma_jump = 24.0, white_jump = 0.10;

    // Returns the events completed by this frame (a spike is known one or two frames later).
    std::vector<Event> push(const FrameStats& f) {
        std::vector<Event> out;
        hist_.push_back(f);
        if (hist_.size() > 4) hist_.pop_front();
        const std::uint64_t i = n_++;
        const std::size_t k = hist_.size();
        if (k >= 3 && hist_[k - 1].hash == hist_[k - 3].hash && hist_[k - 1].hash != hist_[k - 2].hash)
            out.push_back({i, true, 0});
        // One-frame spike: [k-3] < [k-2] > [k-1].
        if (k >= 3) spike(hist_[k - 3], &hist_[k - 2], nullptr, hist_[k - 1], i - 1, &out);
        // Two-frame spike: [k-4] < [k-3],[k-2] > [k-1] (reported at its first frame).
        if (k >= 4) spike(hist_[k - 4], &hist_[k - 3], &hist_[k - 2], hist_[k - 1], i - 2, &out);
        return out;
    }

private:
    void spike(const FrameStats& before, const FrameStats* a, const FrameStats* b, const FrameStats& after,
               std::uint64_t at, std::vector<Event>* out) const {
        const double nb = std::max(before.luma, after.luma), nw = std::max(before.white, after.white);
        double dl = a->luma - nb, dw = a->white - nw;
        if (b) {
            dl = std::min(dl, b->luma - nb);
            dw = std::min(dw, b->white - nw);
            // Not a two-frame spike if one of the two is already a one-frame spike on its own.
            if (std::fabs(a->luma - b->luma) > luma_jump) return;
        }
        if (dl > luma_jump || dw > white_jump) out->push_back({at, false, dl > luma_jump ? dl : dw * 100});
    }
    std::deque<FrameStats> hist_;
    std::uint64_t n_ = 0;
};

}  // namespace ngb::pgraph
