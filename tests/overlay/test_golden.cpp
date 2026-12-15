// SPDX-License-Identifier: GPL-3.0-or-later
// Golden-image tests: each demo scene (src/overlay/scenes.cpp) is rendered by the software rasteriser and compared pixel for
// pixel with tests/overlay/golden/<name>.png. NGB_OVERLAY_BLESS=1 rewrites the goldens (make -C src/overlay bless).
#define NGB_TEST_NAME "overlay_golden"
#include "../platform/check.hpp"

#include <cstdlib>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "../../src/overlay/png.hpp"
#include "../../src/overlay/scenes.hpp"

using namespace ngb::overlay;

static bool bless() { const char* e = std::getenv("NGB_OVERLAY_BLESS"); return e && *e == '1'; }

TEST(scenes_match_goldens) {
    mkdir("../../src/overlay/build", 0755);
    mkdir("../../src/overlay/build/golden-actual", 0755);
    for (const Scene& s : scenes()) {
        Image img = render_scene(s);
        std::string gpath = std::string("golden/") + s.name + ".png";
        std::vector<std::uint8_t> png = encode_png(img);
        if (bless()) {
            CHECK(write_file(gpath, png));
            std::printf("  blessed %s (%zu bytes)\n", gpath.c_str(), png.size());
            continue;
        }
        std::vector<std::uint8_t> bytes;
        if (!read_file(gpath, &bytes)) {
            std::printf("  missing golden %s\n", gpath.c_str());
            CHECK(false);
            continue;
        }
        Image golden;
        std::string err;
        CHECK(decode_png(bytes.data(), bytes.size(), &golden, &err));
        long diff = diff_pixels(img, golden);
        if (diff != 0) {
            std::string out = std::string("../../src/overlay/build/golden-actual/") + s.name + ".png";
            write_file(out, png);
            std::printf("  %s differs in %ld pixels; actual written to %s\n", s.name, diff, out.c_str());
        }
        CHECK(diff == 0);
    }
}

TEST(golden_set_is_complete_and_small) {
    std::vector<std::string> expected;
    for (const Scene& s : scenes()) expected.push_back(std::string(s.name) + ".png");
    DIR* d = opendir("golden");
    CHECK(d != nullptr);
    int found = 0;
    if (d) {
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n.size() < 5 || n.substr(n.size() - 4) != ".png") continue;
            ++found;
            bool known = false;
            for (const std::string& x : expected) known |= x == n;
            if (!known) std::printf("  orphan golden %s\n", n.c_str());
            CHECK(known);
            std::vector<std::uint8_t> bytes;
            CHECK(read_file("golden/" + n, &bytes));
            CHECK(bytes.size() < 200 * 1024);   // the repository guard and the size budget
        }
        closedir(d);
    }
    CHECK(found == static_cast<int>(expected.size()));
}

TEST(scenes_are_not_blank_and_differ) {
    std::vector<Image> imgs;
    for (const Scene& s : scenes()) imgs.push_back(render_scene(s));
    for (std::size_t i = 0; i < imgs.size(); ++i) {
        Image bg(imgs[i].w, imgs[i].h);
        fill_test_backdrop(bg);
        CHECK(diff_pixels(imgs[i], bg) > 2000);          // something was drawn over the backdrop
        for (std::size_t j = i + 1; j < imgs.size(); ++j)
            if (imgs[i].w == imgs[j].w && imgs[i].h == imgs[j].h) CHECK(diff_pixels(imgs[i], imgs[j]) > 0);
    }
}

TEST(rendering_twice_gives_identical_pixels) {
    for (const Scene& s : scenes()) CHECK(render_scene(s).rgba == render_scene(s).rgba);
}
