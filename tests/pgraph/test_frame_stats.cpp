// SPDX-License-Identifier: GPL-3.0-or-later
// Presented-frame statistics and the flash detector (NGB_FLASH_LOG triage): synthetic frames only.
#include "../gfx/test_util.hpp"

#include "../../src/pgraph/frame_stats.hpp"

#include <vector>

using ngb::pgraph::FlashDetector;
using ngb::pgraph::frame_stats;
using ngb::pgraph::FrameStats;

namespace {
std::vector<std::uint8_t> solid(int w, int h, std::uint8_t v, std::uint8_t tag = 0) {
    std::vector<std::uint8_t> px(static_cast<std::size_t>(w) * h * 4, v);
    for (std::size_t i = 3; i < px.size(); i += 4) px[i] = 255;
    px[0] = static_cast<std::uint8_t>(v ^ tag);   // a distinct hash per tag
    return px;
}
FrameStats stats(std::uint8_t v, std::uint8_t tag = 0) {
    const auto px = solid(16, 8, v, tag);
    return frame_stats(px.data(), 16, 8);
}
int spikes(const std::vector<FrameStats>& seq, int* stale = nullptr) {
    FlashDetector d;
    int n = 0, s = 0;
    for (const auto& f : seq)
        for (const auto& e : d.push(f)) (e.stale ? s : n)++;
    if (stale) *stale = s;
    return n;
}
}  // namespace

TEST(luma_and_white) {
    const FrameStats b = stats(0), w = stats(255);
    CHECK(b.luma < 0.5 && b.white == 0);
    CHECK(w.luma > 254.5 && w.white > 0.99);
    // The centre is the middle half of each axis: a bright border leaves it dark.
    std::vector<std::uint8_t> px(16 * 8 * 4, 255);
    for (int y = 2; y < 6; ++y)
        for (int x = 4; x < 12; ++x) px[(y * 16 + x) * 4] = px[(y * 16 + x) * 4 + 1] = px[(y * 16 + x) * 4 + 2] = 0;
    const FrameStats c = frame_stats(px.data(), 16, 8);
    CHECK(c.luma_centre < 0.5 && c.luma > 150);
}

TEST(one_and_two_frame_flashes) {
    CHECK_EQ(spikes({stats(40, 1), stats(41, 2), stats(250, 3), stats(42, 4), stats(40, 5)}), 1);
    CHECK_EQ(spikes({stats(40, 1), stats(250, 2), stats(251, 3), stats(42, 4), stats(40, 5)}), 1);
    // A fade to white that stays is not a flash; neither is gentle motion.
    CHECK_EQ(spikes({stats(40, 1), stats(120, 2), stats(250, 3), stats(250, 4), stats(250, 5)}), 0);
    CHECK_EQ(spikes({stats(40, 1), stats(44, 2), stats(48, 3), stats(44, 4), stats(40, 5)}), 0);
}

TEST(stale_frame_shown_again) {
    int stale = 0;
    spikes({stats(40, 1), stats(41, 2), stats(40, 1), stats(42, 3)}, &stale);
    CHECK_EQ(stale, 1);
    // A repeated frame (held, no new one) is not stale.
    spikes({stats(40, 1), stats(40, 1), stats(41, 2), stats(41, 2)}, &stale);
    CHECK_EQ(stale, 0);
}

int main() { return ngbt::run_all("frame_stats"); }
