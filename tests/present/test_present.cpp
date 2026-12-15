// SPDX-License-Identifier: GPL-3.0-or-later
// Presenter tests on the host NullBackend: swapchain lifecycle, handheld/docked recreation, failure paths, the hello screen
// goldens (golden/*.png), the lifecycle event-log golden (golden/lifecycle.txt) and the check that overlay scenes replayed
// through the presenter are pixel-identical to the overlay goldens. NGB_PRESENT_BLESS=1 rewrites the goldens.
#define NGB_TEST_NAME "present"
#include "../platform/check.hpp"

#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "../../src/overlay/overlay.hpp"
#include "../../src/overlay/png.hpp"
#include "../../src/overlay/scenes.hpp"
#include "../../src/present/hello_scene.hpp"
#include "../../src/present/presenter.hpp"

using namespace ngb::present;
using ngb::overlay::Scene;

static bool bless() { const char* e = std::getenv("NGB_PRESENT_BLESS"); return e && *e == '1'; }

static HelloInfo fixed_info(OutputMode m) {
    HelloInfo i;
    i.version = "ngb-switch 0.0.1 (golden)";
    i.backend = "null";
    i.gpu_status = "Vulkan: skipped (NXVK not in the pinned toolchain, ADR 0024)";
    i.mode = m;
    i.frame = 42;
    i.buttons = 0x400;
    i.idle_exit_s = 30;
    return i;
}

// Compares img with golden/<name>.png (or writes it when blessing). Returns true when equal.
static bool golden_png(const std::string& name, const Image& img) {
    std::vector<std::uint8_t> png = ngb::overlay::encode_png(img);
    const std::string path = "golden/" + name + ".png";
    if (bless()) {
        bool ok = ngb::overlay::write_file(path, png);
        std::printf("  blessed %s (%zu bytes)\n", path.c_str(), png.size());
        return ok;
    }
    std::vector<std::uint8_t> bytes;
    if (!ngb::overlay::read_file(path, &bytes)) { std::printf("  missing golden %s\n", path.c_str()); return false; }
    if (bytes.size() >= 200 * 1024) { std::printf("  golden %s too large\n", path.c_str()); return false; }
    Image g;
    if (!ngb::overlay::decode_png(bytes.data(), bytes.size(), &g)) return false;
    long d = ngb::overlay::diff_pixels(img, g);
    if (d) {
        mkdir("../../src/present/build", 0755);
        mkdir("../../src/present/build/golden-actual", 0755);
        ngb::overlay::write_file("../../src/present/build/golden-actual/" + name + ".png", png);
        std::printf("  %s differs in %ld pixels (actual in src/present/build/golden-actual)\n", name.c_str(), d);
    }
    return d == 0;
}

static bool golden_text(const std::string& name, const std::string& text) {
    const std::string path = "golden/" + name;
    if (bless()) return ngb::overlay::write_file(path, std::vector<std::uint8_t>(text.begin(), text.end()));
    std::vector<std::uint8_t> bytes;
    if (!ngb::overlay::read_file(path, &bytes)) { std::printf("  missing golden %s\n", path.c_str()); return false; }
    std::string want(bytes.begin(), bytes.end());
    if (want != text) std::printf("  %s differs; actual:\n%s", name.c_str(), text.c_str());
    return want == text;
}

TEST(extents_follow_mode) {
    CHECK(extent_for(OutputMode::Handheld) == (Extent{1280, 720}));
    CHECK(extent_for(OutputMode::Docked) == (Extent{1920, 1080}));
    CHECK(std::string(mode_name(OutputMode::Docked)) == "docked");
    CHECK(hello_text_scale(Extent{1280, 720}) == 2);
    CHECK(hello_text_scale(Extent{1920, 1080}) == 3);
}

TEST(hello_goldens_handheld_and_docked) {
    for (OutputMode m : {OutputMode::Handheld, OutputMode::Docked}) {
        NullBackend nb;
        Presenter p(nb);
        CHECK(p.open(m));
        DrawList dl;
        build_hello(dl, p.extent(), fixed_info(m));
        CHECK(p.present(dl, kHelloClear));
        CHECK(nb.last.w == extent_for(m).w && nb.last.h == extent_for(m).h);
        // Corner markers reach the surface edges: the whole swapchain image is covered.
        const Image& f = nb.last;
        CHECK(f.at(0, 0) == (Color{220, 40, 40, 255}));
        CHECK(f.at(f.w - 1, 0) == (Color{40, 200, 70, 255}));
        CHECK(f.at(f.w - 1, f.h - 1) == (Color{50, 90, 230, 255}));
        CHECK(f.at(0, f.h - 1) == (Color{240, 240, 240, 255}));
        CHECK(f.at(f.w / 2, f.h - 1) == kHelloClear);
        CHECK(golden_png(std::string("hello-") + mode_name(m), f));
    }
}

TEST(lifecycle_event_log_golden) {
    NullBackend nb;
    {
        Presenter p(nb);
        CHECK(p.open(OutputMode::Handheld));
        DrawList dl;
        build_hello(dl, p.extent(), fixed_info(OutputMode::Handheld));
        CHECK(p.present(dl, kHelloClear));
        CHECK(p.set_mode(OutputMode::Docked));          // dock: recreate at 1080p
        CHECK(p.set_mode(OutputMode::Docked));          // repeated event: no-op
        dl.clear();
        build_hello(dl, p.extent(), fixed_info(OutputMode::Docked));
        CHECK(p.present(dl, kHelloClear));
        CHECK(p.set_mode(OutputMode::Handheld));        // undock
        CHECK(p.present(DrawList{}, kHelloClear));
        CHECK(p.stats().frames == 3);
        CHECK(p.stats().recreations == 2);
    }   // destructor closes
    CHECK(!nb.opened);
    std::string log;
    for (const std::string& e : nb.events) log += e + "\n";
    CHECK(golden_text("lifecycle.txt", log));
    CHECK(nb.events.front() == "open 1280x720");
    CHECK(nb.events.back() == "close");
}

TEST(mode_change_inside_frame_is_deferred) {
    NullBackend nb;
    Presenter p(nb);
    CHECK(p.open(OutputMode::Handheld));
    Image& img = p.begin_frame(kHelloClear);
    CHECK(img.w == 1280);
    CHECK(p.set_mode(OutputMode::Docked));
    CHECK(p.extent() == (Extent{1280, 720}));         // not yet: the frame in flight keeps its size
    CHECK(p.end_frame());
    CHECK(nb.events[1].rfind("submit 1280x720", 0) == 0);
    CHECK(nb.events[2] == "resize 1920x1080");
    CHECK(p.extent() == (Extent{1920, 1080}));
    CHECK(p.begin_frame(kHelloClear).w == 1920);
    CHECK(p.end_frame());
    CHECK(nb.last.w == 1920 && nb.last.h == 1080);
}

TEST(failure_paths) {
    {
        NullBackend nb;
        nb.fail_open = true;
        Presenter p(nb);
        CHECK(!p.open(OutputMode::Docked));
        CHECK(p.state() == PresenterState::Failed);
        CHECK(!p.present(DrawList{}, kHelloClear));
        CHECK(nb.submits == 0);
        CHECK(!p.set_mode(OutputMode::Handheld));
        p.close();
        CHECK(p.state() == PresenterState::Closed);
    }
    {
        NullBackend nb;
        Presenter p(nb);
        CHECK(p.open(OutputMode::Handheld));
        nb.fail_resize = true;
        CHECK(!p.set_mode(OutputMode::Docked));
        CHECK(p.state() == PresenterState::Failed);
        CHECK(!p.present(DrawList{}, kHelloClear));
        CHECK(nb.submits == 0);
    }
    {
        NullBackend nb;
        nb.fail_submit_at = 1;
        Presenter p(nb);
        CHECK(p.open(OutputMode::Handheld));
        CHECK(p.present(DrawList{}, kHelloClear));
        CHECK(!p.present(DrawList{}, kHelloClear));
        CHECK(p.present(DrawList{}, kHelloClear));     // a dropped frame does not close the swapchain
        CHECK(p.stats().frames == 2 && p.stats().submit_failures == 1);
        CHECK(p.is_open());
    }
    {
        NullBackend nb;
        Presenter p(nb);
        CHECK(!p.present(DrawList{}, kHelloClear));    // before open
        CHECK(!p.end_frame());                         // no frame begun
        CHECK(p.set_mode(OutputMode::Docked));          // remembered while closed
        CHECK(nb.events.empty());
        p.close();
        p.close();
        CHECK(nb.events.empty());                       // never opened: nothing to close
    }
}

TEST(clear_is_opaque) {
    NullBackend nb;
    Presenter p(nb);
    CHECK(p.open(OutputMode::Handheld));
    CHECK(p.present(DrawList{}, Color{1, 2, 3, 0}));
    CHECK(nb.last.at(640, 360) == (Color{1, 2, 3, 255}));
}

// The overlay goldens are the software rasteriser's output; the presenter must produce the same pixels for the same
// draw list, so the console shows what the reviewed images show.
TEST(overlay_scenes_through_presenter_match_overlay_goldens) {
    int compared = 0;
    for (const Scene& s : ngb::overlay::scenes()) {
        OutputMode m = s.h == 1080 ? OutputMode::Docked : OutputMode::Handheld;
        if (extent_for(m) != (Extent{s.w, s.h})) continue;
        NullBackend nb;
        Presenter p(nb);
        CHECK(p.open(m));
        Image& img = p.begin_frame(kHelloClear);
        ngb::overlay::fill_test_backdrop(img);
        DrawList dl;
        s.build(dl);
        ngb::overlay::render(dl, img);
        CHECK(p.end_frame());
        std::vector<std::uint8_t> bytes;
        CHECK(ngb::overlay::read_file(std::string("../overlay/golden/") + s.name + ".png", &bytes));
        Image g;
        CHECK(ngb::overlay::decode_png(bytes.data(), bytes.size(), &g));
        long d = ngb::overlay::diff_pixels(nb.last, g);
        if (d) std::printf("  %s: %ld pixels differ\n", s.name, d);
        CHECK(d == 0);
        ++compared;
    }
    CHECK(compared >= 15);
}

// The hello NRO's frame: hello screen plus the live overlay controller, opened with the chord.
TEST(hello_with_overlay_menu_opened_by_chord) {
    using namespace ngb::overlay;
    NullBackend nb;
    Presenter p(nb);
    CHECK(p.open(OutputMode::Handheld));
    OverlayController ctl(ngb::settings::Settings{}, ngb::settings::OperationMode::Handheld);
    ctl.set_surface(p.extent().w, p.extent().h);
    PadFrame pad;
    OverlayOutput out = ctl.update(16, pad);
    CHECK(!out.block_game_input);
    DrawList dl;
    build_hello(dl, p.extent(), fixed_info(OutputMode::Handheld));
    ctl.draw(dl);
    CHECK(p.present(dl, kHelloClear));
    const Image closed = nb.last;
    pad.buttons = ctl.chord_mask();
    out = ctl.update(16, pad);
    CHECK(ctl.menu.is_open());
    CHECK(out.block_game_input && out.game_buttons == 0);
    dl.clear();
    build_hello(dl, p.extent(), fixed_info(OutputMode::Handheld));
    ctl.draw(dl);
    CHECK(p.present(dl, kHelloClear));
    CHECK(ngb::overlay::diff_pixels(closed, nb.last) > 10000);
    CHECK(golden_png("hello-overlay-open", nb.last));
}

TEST(milestone_lines) {
    CHECK(milestone_line(milestone::kClearOk, "1280x720") == "NGB_HELLO CLEAR_OK 1280x720\n");
    CHECK(milestone_line(milestone::kExitOk, "") == "NGB_HELLO EXIT_OK\n");
    CHECK(std::string(milestone::kVkDeviceOk) == "VK_DEVICE_OK");
    CHECK(std::string(milestone::kButtonRead) == "BUTTON_READ");
}
