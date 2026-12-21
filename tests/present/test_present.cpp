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
#include "../../src/overlay/session.hpp"
#include "../../src/platform/input_map.hpp"
#include "../../src/present/boot_scene.hpp"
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

TEST(a_failed_recreation_is_retried_once_and_then_falls_back_to_the_previous_size) {
    {   // one transient failure: the retry succeeds, the new size is in force
        NullBackend nb;
        Presenter p(nb);
        CHECK(p.open(OutputMode::Handheld));
        nb.fail_resizes = 1;
        CHECK(p.set_mode(OutputMode::Docked));
        CHECK(p.state() == PresenterState::Open && p.mode() == OutputMode::Docked && p.extent() == extent_for(OutputMode::Docked));
        CHECK(p.stats().recreate_retries == 1 && p.stats().recreate_fallbacks == 0 && p.stats().recreations == 1);
        CHECK(p.present(DrawList{}, kHelloClear));
    }
    {   // two failures: back to the working size, the mode still follows the console, frames keep flowing
        NullBackend nb;
        Presenter p(nb);
        CHECK(p.open(OutputMode::Handheld));
        nb.fail_resizes = 2;
        CHECK(p.set_mode(OutputMode::Docked));
        CHECK(p.state() == PresenterState::Open && p.mode() == OutputMode::Docked && p.extent() == extent_for(OutputMode::Handheld));
        CHECK(p.stats().recreate_retries == 1 && p.stats().recreate_fallbacks == 1 && p.stats().recreations == 0);
        CHECK(p.present(DrawList{}, kHelloClear) && nb.extent == extent_for(OutputMode::Handheld));
        CHECK(p.set_mode(OutputMode::Docked));   // the same request again is a no-op for the loop (mode already matches)
    }
    {   // the deferred (inside a frame) path takes the same retry
        NullBackend nb;
        Presenter p(nb);
        CHECK(p.open(OutputMode::Handheld));
        p.begin_frame(kHelloClear);
        CHECK(p.set_mode(OutputMode::Docked));
        nb.fail_resizes = 1;
        CHECK(p.end_frame() && p.extent() == extent_for(OutputMode::Docked) && p.stats().recreate_retries == 1);
    }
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
    for (int i = 0; i < 40; ++i) out = ctl.update(16, pad);   // held past the open delay
    CHECK(ctl.menu.is_open());
    CHECK(out.block_game_input && out.game_buttons == 0);
    dl.clear();
    build_hello(dl, p.extent(), fixed_info(OutputMode::Handheld));
    ctl.draw(dl);
    CHECK(p.present(dl, kHelloClear));
    CHECK(ngb::overlay::diff_pixels(closed, nb.last) > 10000);
    CHECK(golden_png("hello-overlay-open", nb.last));
}

// ---- overlay composited over a game frame (M6): the same path on the framebuffer and the Vulkan backend, because both
// take the finished RGBA frame through Backend::submit(). Synthetic frames only.

static ngb::overlay::Session make_session(ngb::settings::OperationMode m, const char* tag, bool perf = false) {
    mkdir("../../src/present/build", 0755);
    ngb::overlay::SessionConfig c;
    c.settings_path = std::string("../../src/present/build/") + tag + "-missing.toml";   // absent: defaults
    c.mode = m;
    ngb::overlay::Session s(c);
    if (perf) s.menu().set_value(ngb::overlay::Field::PerfOverlay, 1);
    return s;
}

static Image game_frame(int w, int h) {
    Image g(w, h);
    ngb::overlay::fill_test_backdrop(g);
    return g;
}

static void press_chord(ngb::overlay::Session& s) {
    ngb::overlay::PadFrame p;
    p.buttons = ngb::platform::kOverlayChord;
    for (int i = 0; i < 40; ++i) s.update(16, p);   // held past the open delay
    p.buttons = 0;
    s.update(16, p);
}

TEST(overlay_over_a_game_frame_handheld) {
    NullBackend nb;
    Presenter p(nb);
    CHECK(p.open(OutputMode::Handheld));
    ngb::overlay::Session s = make_session(ngb::settings::OperationMode::Handheld, "hh");
    const Image game = game_frame(1280, 720);
    // Closed: the presented frame is the game frame, bit for bit.
    DrawList dl;
    s.draw(dl);
    CHECK(dl.cmds.empty());
    CHECK(p.present_over(&game, dl, kHelloClear));
    CHECK(ngb::overlay::diff_pixels(nb.last, game) == 0);
    // Open: the menu panel covers the middle, the frame edge stays the game's.
    press_chord(s);
    CHECK(s.menu().is_open());
    dl.clear();
    s.draw(dl);
    CHECK(p.present_over(&game, dl, kHelloClear));
    // Outside the panel the game frame shows through, only dimmed (the menu darkens everything behind it).
    CHECK(nb.last.at(2, 2).g < game.at(2, 2).g && nb.last.at(2, 2).g > 0);
    CHECK(ngb::overlay::diff_pixels(nb.last, game) > 100000);
    CHECK(ngb::overlay::diff_pixels(game, game_frame(1280, 720)) == 0);   // the source frame is never modified
    CHECK(golden_png("composite-handheld-graphics", nb.last));
    // The session's own compose() gives the same pixels as the presenter path.
    Image direct = game;
    s.compose(direct);
    CHECK(ngb::overlay::diff_pixels(direct, nb.last) == 0);
}

TEST(overlay_over_a_scaled_game_frame_docked_with_perf_meter) {
    NullBackend nb;
    Presenter p(nb);
    CHECK(p.open(OutputMode::Docked));
    ngb::overlay::Session s = make_session(ngb::settings::OperationMode::Docked, "dk", true);
    s.set_surface(1920, 1080);
    for (int i = 0; i < 30; ++i) s.ctl().perf.push(ngb::overlay::PerfSample{16.7, 6.0, 9.0});   // synthetic frame times
    const Image game = game_frame(1280, 720);   // internal 720p target shown on the 1080p output
    press_chord(s);
    s.menu().set_page(ngb::overlay::Page::Performance);
    DrawList dl;
    s.draw(dl);
    CHECK(p.present_over(&game, dl, kHelloClear));
    CHECK(nb.last.w == 1920 && nb.last.h == 1080);
    CHECK(nb.last.at(1, 1).g <= game.at(0, 0).g && nb.last.at(1919, 1079).g <= game.at(1279, 719).g);
    CHECK(nb.last.at(1, 1).b > 0 || nb.last.at(1, 1).g > 0);   // the scaled game frame is still visible behind the dim layer
    CHECK(golden_png("composite-docked-perf", nb.last));
}

TEST(boot_screen_under_the_overlay_and_a_mode_change) {
    NullBackend nb;
    Presenter p(nb);
    CHECK(p.open(OutputMode::Handheld));
    ngb::overlay::Session s = make_session(ngb::settings::OperationMode::Handheld, "boot");
    BootInfo bi;
    bi.version = "ngb-switch 0.0.1 (golden)";
    bi.running = true;
    bi.pause_requested = true;
    bi.status = "stage: run\nend: time-limit\nthreads 3/1\nkernel calls 1234 (synthetic)";
    bi.frame = 7;
    press_chord(s);
    CHECK(s.pause_requested());
    DrawList dl;
    build_boot(dl, p.extent(), bi);
    s.draw(dl);
    CHECK(p.present(dl, kBootClear));
    CHECK(golden_png("composite-boot-handheld", nb.last));
    // Undock while the menu is open: the swapchain is recreated, the surface follows, the overlay redraws at 1080p.
    CHECK(p.set_mode(OutputMode::Docked));
    s.set_mode(ngb::settings::OperationMode::Docked);
    s.set_surface(p.extent().w, p.extent().h);
    bi.mode = OutputMode::Docked;
    dl.clear();
    build_boot(dl, p.extent(), bi);
    s.draw(dl);
    CHECK(p.present(dl, kBootClear));
    CHECK(nb.last.w == 1920 && nb.last.h == 1080 && p.stats().recreations == 1);
    CHECK(s.menu().items(ngb::overlay::Page::Info)[0].value == "Docked");
}

TEST(scale_nearest_is_exact_for_integer_factors) {
    Image a(2, 2);
    a.set(0, 0, Color{1, 0, 0, 255}); a.set(1, 0, Color{2, 0, 0, 255});
    a.set(0, 1, Color{3, 0, 0, 255}); a.set(1, 1, Color{4, 0, 0, 255});
    Image b(4, 4);
    scale_nearest(a, b);
    CHECK(b.at(0, 0).r == 1 && b.at(1, 1).r == 1 && b.at(2, 0).r == 2 && b.at(3, 3).r == 4 && b.at(0, 3).r == 3);
    Image same(2, 2);
    scale_nearest(a, same);
    CHECK(ngb::overlay::diff_pixels(a, same) == 0);
}

TEST(gpu_present_path_is_optional_and_counted) {
    NullBackend nb;
    Presenter p(nb);
    CHECK(p.open(OutputMode::Handheld));
    int calls = 0;
    auto rec = [&](const ngb::present::GpuTarget& t, ngb::present::GpuTargetState* st) {
        ++calls;
        CHECK(t.extent == (Extent{1280, 720}));
        st->layout = 7;  // TRANSFER_DST_OPTIMAL
        return true;
    };
    CHECK(!p.gpu_capable());
    CHECK(!p.present_gpu(rec));      // no GPU path: the caller composes on the CPU
    CHECK(calls == 0);
    CHECK(p.stats().submit_failures == 0u);
    nb.gpu = true;
    nb.fail_gpu_at = 1;
    CHECK(p.present_gpu(rec));
    CHECK(!p.present_gpu(rec));      // a failed GPU frame is counted, the caller falls back
    CHECK(p.present_gpu(rec));
    CHECK(p.stats().frames == 2u && p.stats().gpu_frames == 2u && p.stats().submit_failures == 1u);
    CHECK(nb.last_gpu_state.layout == 7u);
    CHECK(nb.events.back() == "gpu 1280x720 slot=0");
    CHECK(p.set_mode(OutputMode::Docked));
    CHECK(p.present_gpu([&](const ngb::present::GpuTarget& t, ngb::present::GpuTargetState*) {
        return t.extent == Extent{1920, 1080};
    }));
    CHECK(!p.present_gpu([](const ngb::present::GpuTarget&, ngb::present::GpuTargetState*) { return false; }));
    p.begin_frame(Color{});
    CHECK(!p.present_gpu(rec));      // not inside a CPU frame
    p.end_frame();
}

TEST(milestone_lines) {
    CHECK(milestone_line(milestone::kClearOk, "1280x720") == "NGB_HELLO CLEAR_OK 1280x720\n");
    CHECK(milestone_line(milestone::kExitOk, "") == "NGB_HELLO EXIT_OK\n");
    CHECK(std::string(milestone::kVkDeviceOk) == "VK_DEVICE_OK");
    CHECK(std::string(milestone::kButtonRead) == "BUTTON_READ");
}

// A game booted without widescreen is shown as a centred 4:3 box: the bars are the clear colour, the box holds the game frame.
TEST(present_over_into_a_pillarbox_leaves_bars) {
    NullBackend nb;
    Presenter p(nb);
    CHECK(p.open(OutputMode::Handheld));   // 1280x720
    Image game(720, 480, ngb::overlay::Color{200, 40, 40, 255});
    DrawList none;
    const ngb::overlay::Color clear{0, 0, 0, 255};
    CHECK(p.present_over(&game, none, clear, Presenter::Picture{160, 0, 1120, 720}));
    CHECK(nb.last.at(10, 360) == clear && nb.last.at(1270, 360) == clear);                        // bars
    CHECK(nb.last.at(160, 0) == game.at(0, 0) && nb.last.at(1119, 719) == game.at(0, 0));         // the box edges are the frame
    CHECK(nb.last.at(640, 360) == game.at(0, 0));
    // an empty or full rectangle is the whole frame
    CHECK(p.present_over(&game, none, clear, Presenter::Picture{0, 0, 1280, 720}));
    CHECK(nb.last.at(10, 360) == game.at(0, 0));
}
