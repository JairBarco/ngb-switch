// SPDX-License-Identifier: GPL-3.0-or-later
// The private boot splash background (--splash): default path unchanged, and the dark panels behind the text when a
// background is present. Synthetic cells only.
#define NGB_TEST_NAME "boot_splash_bg"
#include "../platform/check.hpp"

#include <vector>

#include "../../src/overlay/raster.hpp"
#include "../../src/present/boot_scene.hpp"

using namespace ngb::present;
using ngb::overlay::DrawList;

namespace {
BootInfo info() {
    BootInfo b;
    b.version = "ngb-switch test";
    b.stage = SplashStage::Audio;
    b.elapsed_ms = 4000;
    return b;
}
// One bright white row-run per grid row: the worst case for text legibility.
std::vector<SplashBgRun> white_cells() {
    std::vector<SplashBgRun> v;
    for (int y = 0; y < kSplashBgH; ++y) v.push_back({0, static_cast<std::uint8_t>(y), kSplashBgW, 248, 248, 248});
    return v;
}
}  // namespace

TEST(no_background_is_the_original_look) {
    CHECK(splash_embedded_bg() == nullptr);   // host builds never have a generated splash_bg.inc
    for (Extent e : {Extent{1280, 720}, Extent{1920, 1080}}) {
        DrawList a, b;
        build_boot(a, e, info());
        BootInfo i2 = info();
        i2.background = nullptr;
        build_boot(b, e, i2);
        CHECK(a.cmds.size() == b.cmds.size());
        // No full-screen rect and no translucent panel on the default path.
        for (const auto& c : a.cmds) CHECK(!(c.type == ngb::overlay::CmdType::Rect && c.color.a != 255));
    }
}

TEST(override_draws_cells_scaled_and_a_translucent_panel) {
    const auto cells = white_cells();
    const SplashBg bg{cells.data(), cells.size()};
    for (Extent e : {Extent{1280, 720}, Extent{1920, 1080}}) {
        BootInfo i = info();
        i.background = &bg;
        DrawList dl;
        build_boot(dl, e, i);
        DrawList plain;
        build_boot(plain, e, info());
        CHECK(dl.cmds.size() > plain.cmds.size());
        const int cw = e.w / kSplashBgW;
        int panels = 0, cell_runs = 0;
        for (const auto& c : dl.cmds) {
            if (c.type != ngb::overlay::CmdType::Rect) continue;
            if (c.color.a < 255 && c.color.a > 128) ++panels;
            if (c.w == kSplashBgW * cw && c.h == e.h / kSplashBgH) ++cell_runs;
        }
        CHECK(panels == 2);
        CHECK(cell_runs == kSplashBgH);

        // Rendered over a pure-white background, the text area is dark (readable), the margins stay bright.
        ngb::overlay::Image img(e.w, e.h, kBootPanel);
        ngb::overlay::render(dl, img);
        const auto centre = img.at(e.w / 2, e.h / 2);
        CHECK(centre.r < 80 && centre.g < 80 && centre.b < 90);
        const auto margin = img.at(8, e.h / 2);
        CHECK(margin.r > 200);
        const auto footer = img.at(8, e.h - 4);
        CHECK(footer.r < 80);
    }
}

TEST(stalled_log_lines_get_their_own_band) {
    const auto cells = white_cells();
    const SplashBg bg{cells.data(), cells.size()};
    BootInfo i = info();
    i.background = &bg;
    i.stage = SplashStage::Files;
    i.stalled = true;
    i.last_lines[0] = "STAGE Files t=1000 opening";
    DrawList dl;
    build_boot(dl, Extent{1280, 720}, i);
    ngb::overlay::Image img(1280, 720, kBootPanel);
    ngb::overlay::render(dl, img);
    // The log line sits above the hint; its left edge pixel row must be inside the dark band.
    CHECK(img.at(4, 670).r < 80);
}
