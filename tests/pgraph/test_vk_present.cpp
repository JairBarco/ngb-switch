// SPDX-License-Identifier: GPL-3.0-or-later
// Zero-copy present on the host (ADR 0025 amendment 5): a synthetic Kelvin stream rendered by VkNvRenderer, snapshot on
// the GPU, blitted by VkCompositor into VkOffscreenBackend's "swapchain" image with the overlay drawn on the GPU, and
// read back only here to compare. Goldens (tests/pgraph/golden/present_*.pam) are the CPU reference of the same frame:
// the renderer's CPU golden, scaled with Vulkan's blit maths, with the overlay replayed by the software rasteriser.
// The test also checks that reference against the stored golden, so neither side drifts silently.
// NGB_PGRAPH_BLESS=1 rewrites the goldens (only in a PR that says why). Prints SKIP without a Vulkan device.
// Synthetic data only.
#include "../gfx/nv_streams.hpp"
#include "../gfx/test_util.hpp"

#include "../../src/gfx/effective_state.hpp"
#include "../../src/gfx/image.hpp"
#include "../../src/gfx/quality_map.hpp"
#include "../../src/overlay/raster.hpp"
#include "../../src/pgraph/vk_compositor.hpp"
#include "../../src/pgraph/vk_loader.hpp"
#include "../../src/pgraph/vk_offscreen.hpp"
#include "../../src/pgraph/vk_renderer.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>

using ngb::overlay::Color;
using ngb::overlay::DrawList;
using ngb::pgraph::GpuFrame;
using ngb::pgraph::VkCompositor;
using ngb::pgraph::VkNvRenderer;
using ngb::pgraph::VkOffscreenBackend;
namespace present = ngb::present;

namespace {

VkNvRenderer* g_vk = nullptr;
VkCompositor* g_comp = nullptr;

// The overlay used by the goldens: translucent and opaque rectangles, text at scale 1 and 2, a glyph outside ASCII,
// a rectangle partly off the target.
void overlay_list(DrawList& dl, int w, int h) {
    dl.rect(2, 2, w - 4, 14, Color{10, 12, 30, 170});
    dl.text(4, 1, 1, Color{240, 240, 255, 255}, "NGB \xC3\xA9 0-9");
    dl.frame(1, h / 2, w / 2, h / 3, 2, Color{255, 200, 40, 255});
    dl.text(w / 2 - 8, h - 34, 2, Color{90, 255, 120, 200}, "Ok");
    dl.rect(w - 10, h - 6, 30, 30, Color{255, 0, 0, 120});
}

ngb::overlay::Image to_overlay(const ngb::gfx::Image& g) {
    ngb::overlay::Image o;
    o.w = g.w;
    o.h = g.h;
    o.rgba = g.rgba;
    for (std::size_t i = 3; i < o.rgba.size(); i += 4) o.rgba[i] = 255;
    return o;
}
ngb::gfx::Image to_gfx(const ngb::overlay::Image& o) {
    ngb::gfx::Image g(o.w, o.h);
    g.rgba = o.rgba;
    return g;
}

// vkCmdBlitImage with VK_FILTER_LINEAR over the whole images (Vulkan spec "Image Blits": texel centres, clamp to edge),
// in integer fixed point with 8-bit weights so the golden is the same on every compiler and CPU (no floating-point
// contraction differences).
ngb::overlay::Image blit_linear(const ngb::overlay::Image& s, int dw, int dh) {
    ngb::overlay::Image d(dw, dh);
    // Source coordinate of a destination texel centre: u = ((2x + 1) * sw - dw) / (2 * dw), split into a floor and an
    // 8-bit fraction.
    auto split = [](int x, int sn, int dn, int* i0, int* f) {
        const long long num = static_cast<long long>(2 * x + 1) * sn - dn, den = 2LL * dn;
        long long fl = num >= 0 ? num / den : -((-num + den - 1) / den);
        *i0 = static_cast<int>(fl);
        *f = static_cast<int>(((num - fl * den) * 256) / den);
    };
    for (int y = 0; y < dh; ++y) {
        int y0, fy;
        split(y, s.h, dh, &y0, &fy);
        for (int x = 0; x < dw; ++x) {
            int x0, fx;
            split(x, s.w, dw, &x0, &fx);
            Color out{0, 0, 0, 255};
            for (int c = 0; c < 3; ++c) {
                auto at = [&](int xx, int yy) {
                    xx = xx < 0 ? 0 : xx >= s.w ? s.w - 1 : xx;
                    yy = yy < 0 ? 0 : yy >= s.h ? s.h - 1 : yy;
                    return static_cast<long long>(s.rgba[(static_cast<std::size_t>(yy) * s.w + xx) * 4 + c]);
                };
                const long long t = at(x0, y0) * (256 - fx) + at(x0 + 1, y0) * fx;
                const long long bt = at(x0, y0 + 1) * (256 - fx) + at(x0 + 1, y0 + 1) * fx;
                (&out.r)[c] = static_cast<std::uint8_t>((t * (256 - fy) + bt * fy + 32768) >> 16);
            }
            d.set(x, y, out);
        }
    }
    return d;
}

// Renders the stream and returns its snapshot (the last flip), plus the CPU golden of the same stream.
bool snapshot_of(ngbt_nv::Stream s, GpuFrame* f, ngb::overlay::Image* cpu) {
    ngb::gfx::Kelvin k(*g_vk, &s.ram);
    bool got = false;
    k.set_present([&](const ngb::gfx::NvSurface& surf) { got = g_vk->snapshot(surf, f); });
    for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
    std::vector<std::uint8_t> bytes;
    ngb::gfx::Image gold;
    if (!ngb::gfx::read_file_bytes("../gfx/golden/" + s.name + ".pam", &bytes) || !ngb::gfx::decode_pam(bytes, &gold)) return false;
    *cpu = to_overlay(gold);
    return got;
}

// Golden check: the CPU reference must equal the stored golden exactly; the GPU frame must be within `tol`, with at
// most `slack` pixels over it (rasteriser and blit filtering precision differ between drivers).
void check_golden(const char* name, const ngb::overlay::Image& ref, const ngb::overlay::Image& gpu, int tol,
                  std::size_t slack) {
    const std::string path = std::string("golden/") + name + ".pam";
    if (std::getenv("NGB_PGRAPH_BLESS")) ngb::gfx::write_file_bytes(path, ngb::gfx::encode_pam(to_gfx(ref)));
    std::vector<std::uint8_t> bytes;
    ngb::gfx::Image gold;
    CHECK_MSG(ngb::gfx::read_file_bytes(path, &bytes) && ngb::gfx::decode_pam(bytes, &gold), path);
    const ngb::gfx::CompareResult ref_cr = ngb::gfx::compare_images(to_gfx(ref), gold, nullptr, 0);
    CHECK_MSG(!ref_cr.size_mismatch && ref_cr.max_delta == 0, std::string(name) + ": CPU reference drifted from golden");
    const ngb::gfx::CompareResult cr = ngb::gfx::compare_images(to_gfx(gpu), gold, nullptr, tol);
    std::printf("  %s: max delta %d, pixels over %d: %zu of %zu\n", name, cr.max_delta, tol, cr.over_tolerance,
                cr.compared);
    const bool ok = !cr.size_mismatch && cr.over_tolerance <= slack;
    CHECK_MSG(ok, name);
    if (!ok) {
        ngb::gfx::write_file_bytes(std::string("vk-") + name + ".png", ngb::gfx::encode_png(to_gfx(gpu)));
        ngb::gfx::write_file_bytes(std::string("vk-") + name + "-diff.png",
                         ngb::gfx::encode_png(ngb::gfx::diff_image(to_gfx(gpu), gold, nullptr, tol)));
    }
}

bool present_gpu(VkOffscreenBackend& be, const GpuFrame* f, const DrawList& dl, Color clear, VkCompositor::Filter flt,
                 ngb::overlay::Image* out) {
    present::GpuTargetState st;
    const bool ok = be.submit_gpu([&](const present::GpuTarget& t, present::GpuTargetState* s) {
        const bool r = g_comp->record(t, f, dl, clear, flt, s);
        st = *s;
        return r;
    });
    return ok && be.read_last(out);
}

}  // namespace

TEST(overlay_over_a_renderer_frame_matches_the_cpu_composite) {
    GpuFrame f;
    ngb::overlay::Image base;
    CHECK(snapshot_of(ngbt_nv::scene_textured_quad(), &f, &base));
    CHECK(f.w == ngbt_nv::kW && f.h == ngbt_nv::kH && f.layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    DrawList dl;
    overlay_list(dl, f.w, f.h);
    ngb::overlay::Image ref = base;
    ngb::overlay::render(dl, ref);
    for (VkFormat fmt : {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM}) {   // Switch swapchain, typical desktop one
        VkOffscreenBackend be(g_vk->shared(), fmt);
        CHECK(be.open({f.w, f.h}));
        ngb::overlay::Image got;
        CHECK(present_gpu(be, &f, dl, Color{}, VkCompositor::Filter::Linear, &got));
        check_golden("present_overlay", ref, got, 2, 0);
        be.close();
    }
}

TEST(scaled_output_matches_the_linear_blit_reference) {
    GpuFrame f;
    ngb::overlay::Image base;
    CHECK(snapshot_of(ngbt_nv::scene_mip_yuv(), &f, &base));
    const int W = 200, H = 150;   // 3.125x: a non-integer scale like 480 -> 1080 lines
    DrawList dl;
    overlay_list(dl, W, H);
    ngb::overlay::Image ref = blit_linear(base, W, H);
    ngb::overlay::render(dl, ref);
    VkOffscreenBackend be(g_vk->shared(), VK_FORMAT_R8G8B8A8_UNORM);
    CHECK(be.open({W, H}));
    ngb::overlay::Image got;
    CHECK(present_gpu(be, &f, dl, Color{}, VkCompositor::Filter::Linear, &got));
    // Blit filtering runs at reduced sub-texel precision on some drivers (MoltenVK, lavapipe): 3/255, 1 % of pixels.
    check_golden("present_scaled", ref, got, 3, static_cast<std::size_t>(W * H / 100));
}

// FSR1 (Filter::Fsr, Performance preset with Settings "Upscaling"): an upscale goes through EASU + RCAS. The picture is
// the same image as the linear blit up to the filter (close on average, not equal), edges come out with more contrast,
// the overlay is still drawn on top, and the source frame is left in TRANSFER_SRC_OPTIMAL with its pixels (the renderer's
// read_snapshot reads it back). No upscale (same size): the blit, untouched, and no FSR frame counted.
namespace {
double gradient_energy(const ngb::overlay::Image& im, int x0, int y0, int x1, int y1) {
    double e = 0.0;
    for (int y = y0; y < y1 - 1; ++y)
        for (int x = x0; x < x1 - 1; ++x)
            for (int c = 0; c < 3; ++c) {
                const int p = im.rgba[(static_cast<std::size_t>(y) * im.w + x) * 4 + c];
                const int dx = im.rgba[(static_cast<std::size_t>(y) * im.w + x + 1) * 4 + c] - p;
                const int dy = im.rgba[(static_cast<std::size_t>(y + 1) * im.w + x) * 4 + c] - p;
                e += dx * dx + dy * dy;
            }
    return e;
}
double mean_abs_delta(const ngb::overlay::Image& a, const ngb::overlay::Image& b) {
    double d = 0.0;
    std::size_t n = 0;
    for (std::size_t i = 0; i < a.rgba.size() && i < b.rgba.size(); ++i)
        if (i % 4 != 3) { d += std::abs(int(a.rgba[i]) - int(b.rgba[i])); ++n; }
    return n ? d / n : 0.0;
}
}  // namespace

TEST(fsr_upscale_is_the_linear_picture_with_sharper_edges) {
    GpuFrame f;
    ngb::overlay::Image base;
    CHECK(snapshot_of(ngbt_nv::scene_mip_yuv(), &f, &base));
    const int W = f.w * 2 + f.w / 2, H = f.h * 2 + f.h / 2;   // 2.5x, about 0.6 -> 1.5 of the console's 480 lines
    VkOffscreenBackend be(g_vk->shared(), VK_FORMAT_R8G8B8A8_UNORM);
    CHECK(be.open({W, H}));
    const DrawList none;
    ngb::overlay::Image lin, fsr;
    const std::uint64_t n0 = g_comp->fsr_frames();
    CHECK(present_gpu(be, &f, none, Color{}, VkCompositor::Filter::Linear, &lin));
    CHECK(g_comp->fsr_frames() == n0);
    CHECK(present_gpu(be, &f, none, Color{}, VkCompositor::Filter::Fsr, &fsr));
    CHECK_MSG(g_comp->fsr_frames() == n0 + 1, g_comp->fsr_error());
    CHECK(fsr.w == W && fsr.h == H);
    const double mad = mean_abs_delta(fsr, lin);
    const double e_lin = gradient_energy(lin, 0, 0, W, H), e_fsr = gradient_energy(fsr, 0, 0, W, H);
    std::printf("  fsr vs linear: mean |delta| %.2f, gradient energy x%.3f\n", mad, e_lin > 0 ? e_fsr / e_lin : 0.0);
    CHECK(mad > 0.0 && mad < 12.0);
    CHECK(e_fsr > e_lin);
    // The source frame is back in TRANSFER_SRC_OPTIMAL with its pixels.
    ngb::gfx::Image back;
    CHECK(g_vk->read_snapshot(f, &back));
    const ngb::gfx::CompareResult cr = ngb::gfx::compare_images(back, to_gfx(base), nullptr, 2);
    CHECK(!cr.size_mismatch && cr.over_tolerance == 0);
    // The overlay is drawn over the FSR picture as over the blit.
    DrawList dl;
    overlay_list(dl, W, H);
    ngb::overlay::Image with_ol, ref = fsr;
    ngb::overlay::render(dl, ref);
    CHECK(present_gpu(be, &f, dl, Color{}, VkCompositor::Filter::Fsr, &with_ol));
    const ngb::gfx::CompareResult ocr = ngb::gfx::compare_images(to_gfx(with_ol), to_gfx(ref), nullptr, 2);
    CHECK(!ocr.size_mismatch && ocr.over_tolerance == 0);
    // Pillarbox: the bars stay black, the picture is the FSR upscale.
    const VkCompositor::Picture pic{W / 4, 0, W - W / 4, H};
    ngb::overlay::Image pb;
    CHECK(be.submit_gpu([&](const present::GpuTarget& t, present::GpuTargetState* s) {
        return g_comp->record(t, &f, none, Color{}, VkCompositor::Filter::Fsr, s, &pic);
    }) && be.read_last(&pb));
    CHECK(g_comp->fsr_frames() == n0 + 3);
    CHECK(pb.at(0, H / 2) == (Color{0, 0, 0, 255}) && pb.at(W - 1, H / 2) == (Color{0, 0, 0, 255}));
    be.close();
    // No upscale: the plain blit, bit for bit, and FSR not used.
    VkOffscreenBackend same(g_vk->shared(), VK_FORMAT_R8G8B8A8_UNORM);
    CHECK(same.open({f.w, f.h}));
    ngb::overlay::Image a, b;
    CHECK(present_gpu(same, &f, none, Color{}, VkCompositor::Filter::Linear, &a));
    CHECK(present_gpu(same, &f, none, Color{}, VkCompositor::Filter::Fsr, &b));
    CHECK(ngb::overlay::diff_pixels(a, b) == 0);
    CHECK(g_comp->fsr_frames() == n0 + 3);
    same.close();
}

// Stable 30 (VkCompositor::set_fsr_prewarm): the FSR objects are built on a Linear frame, which stays the plain blit bit
// for bit; the first Filter::Fsr frame after it then finds them ready.
TEST(fsr_prewarm_builds_on_a_linear_frame_and_leaves_it_unchanged) {
    GpuFrame f;
    ngb::overlay::Image base;
    CHECK(snapshot_of(ngbt_nv::scene_mip_yuv(), &f, &base));
    const int W = f.w * 2, H = f.h * 2;
    VkOffscreenBackend be(g_vk->shared(), VK_FORMAT_R8G8B8A8_UNORM);
    CHECK(be.open({W, H}));
    const DrawList none;
    VkCompositor c;
    CHECK(c.open(g_vk->shared()));
    auto shot = [&](VkCompositor::Filter fl, ngb::overlay::Image* out) {
        return be.submit_gpu([&](const present::GpuTarget& t, present::GpuTargetState* s) {
            return c.record(t, &f, none, Color{}, fl, s);
        }) && be.read_last(out);
    };
    ngb::overlay::Image plain, warm, fsr;
    CHECK(shot(VkCompositor::Filter::Linear, &plain));
    CHECK(!c.fsr_ready());
    c.set_fsr_prewarm(true);
    CHECK(shot(VkCompositor::Filter::Linear, &warm));
    CHECK_MSG(c.fsr_ready(), c.fsr_error());
    CHECK(c.fsr_frames() == 0);
    CHECK(ngb::overlay::diff_pixels(plain, warm) == 0);
    CHECK(shot(VkCompositor::Filter::Fsr, &fsr));
    CHECK_MSG(c.fsr_frames() == 1, c.fsr_error());
    CHECK(ngb::overlay::diff_pixels(plain, fsr) > 0);
    c.close();
    be.close();
}

// Screen size, end to end (rc4: the options changed nothing on the console): a Settings value -> resolve -> NvQuality ->
// the renderer's real frame size -> the swapchain picture rectangle. Docked and handheld, each option before and after.
// A 4:3 game (booted without widescreen) is a centred pillarbox with black bars; a widescreen game fills the swapchain.
TEST(screen_size_settings_reach_the_renderer_and_the_swapchain) {
    namespace st = ngb::settings;
    struct Case { st::OperationMode mode; present::OutputMode out; int sw, sh; };
    const Case cases[] = {{st::OperationMode::Handheld, present::OutputMode::Handheld, 1280, 720},
                          {st::OperationMode::Docked, present::OutputMode::Docked, 1920, 1080}};
    for (const Case& c : cases) {
        st::Settings s;
        st::GraphicsProfile& p = c.mode == st::OperationMode::Docked ? s.docked : s.handheld;
        int prev_w = -1;
        for (st::ResolutionPreset r : {st::ResolutionPreset::P480, st::ResolutionPreset::P720, st::ResolutionPreset::P1080}) {
            p.resolution_preset = r;
            const st::ResolvedGraphics g = st::resolve(s, c.mode);
            g_vk->set_quality(ngb::gfx::nv_quality_for(g));
            GpuFrame f;
            ngb::overlay::Image base;
            CHECK(snapshot_of(ngbt_nv::scene_textured_quad(), &f, &base));
            // The synthetic stream draws a kW x kH surface; the real title's is 720x480. The scale is what the setting decides.
            const ngb::gfx::EffectiveDisplay e = ngb::gfx::effective_display(g, ngbt_nv::kW, ngbt_nv::kH, c.sw, c.sh, true);
            CHECK(f.w == e.internal_w && f.h == e.internal_h);   // the renderer produced what the readout promises
            CHECK(f.w != prev_w);                                // and each choice is a different image size
            prev_w = f.w;
            for (bool wide : {true, false}) {
                const ngb::gfx::PicRect pr = ngb::gfx::picture_rect(c.sw, c.sh, wide);
                const VkCompositor::Picture pic{pr.x0, pr.y0, pr.x1, pr.y1};
                VkOffscreenBackend be(g_vk->shared(), VK_FORMAT_R8G8B8A8_UNORM);
                CHECK(be.open({c.sw, c.sh}));
                ngb::overlay::Image got;
                present::GpuTargetState sst;
                DrawList none;
                CHECK(be.submit_gpu([&](const present::GpuTarget& t, present::GpuTargetState* o) {
                    const bool ok = g_comp->record(t, &f, none, Color{0, 0, 0, 255}, VkCompositor::Filter::Linear, o, &pic);
                    sst = *o;
                    return ok;
                }));
                CHECK(be.read_last(&got) && got.w == c.sw && got.h == c.sh);
                if (!wide) {
                    // the bars are black, the picture centre is the game's frame
                    CHECK(got.at(pr.x0 / 2, c.sh / 2) == (Color{0, 0, 0, 255}));
                    CHECK(got.at(c.sw - 1 - pr.x0 / 2, c.sh / 2) == (Color{0, 0, 0, 255}));
                    CHECK(pr.w() * 3 == pr.h() * 4);
                } else {
                    CHECK(pr.w() == c.sw && pr.h() == c.sh);
                }
                be.close();
            }
        }
    }
    g_vk->set_quality(ngb::gfx::NvQuality());
}

TEST(no_game_frame_is_a_gpu_clear_under_the_overlay) {
    const Color clear{16, 24, 40, 255};
    const int W = 96, H = 64;
    DrawList dl;
    overlay_list(dl, W, H);
    ngb::overlay::Image ref(W, H, clear);
    ngb::overlay::render(dl, ref);
    VkOffscreenBackend be(g_vk->shared(), VK_FORMAT_B8G8R8A8_UNORM);
    CHECK(be.open({W, H}));
    ngb::overlay::Image got;
    CHECK(present_gpu(be, nullptr, dl, clear, VkCompositor::Filter::Linear, &got));
    const ngb::gfx::CompareResult cr = ngb::gfx::compare_images(to_gfx(got), to_gfx(ref), nullptr, 2);
    CHECK(!cr.size_mismatch && cr.over_tolerance == 0);
    // An empty overlay records no render pass: the target is the clear alone.
    DrawList none;
    CHECK(present_gpu(be, nullptr, none, clear, VkCompositor::Filter::Linear, &got));
    CHECK(got.at(5, 5) == clear && got.at(W - 1, H - 1) == clear);
}

TEST(cpu_fallback_upload_and_resize) {
    VkOffscreenBackend be(g_vk->shared());
    present::Presenter p(be);
    CHECK(p.open(present::OutputMode::Handheld));
    CHECK(p.gpu_capable());
    DrawList dl;
    overlay_list(dl, 1280, 720);
    CHECK(p.present(dl, Color{30, 30, 30, 255}));
    ngb::overlay::Image got;
    CHECK(be.read_last(&got));
    CHECK(ngb::overlay::diff_pixels(got, p.last_frame()) == 0);   // the CPU path is a verbatim upload
    CHECK(p.set_mode(present::OutputMode::Docked));
    CHECK(p.present_gpu([&](const present::GpuTarget& t, present::GpuTargetState* s) {
        return g_comp->record(t, static_cast<const GpuFrame*>(nullptr), dl, Color{0, 0, 0, 255}, VkCompositor::Filter::Linear, s);
    }));
    CHECK(be.read_last(&got) && got.w == 1920 && got.h == 1080);
    CHECK(p.stats().gpu_frames == 1u && p.stats().frames == 2u);
}

TEST(snapshot_never_reuses_the_image_a_consumer_holds) {
    ngbt_nv::Stream s = ngbt_nv::scene_clear();
    ngb::gfx::Kelvin k(*g_vk, &s.ram);
    std::vector<GpuFrame> got;
    VkImage held = VK_NULL_HANDLE;
    k.set_present([&](const ngb::gfx::NvSurface& surf) {
        GpuFrame f;
        if (g_vk->snapshot(surf, &f, held)) got.push_back(f);
    });
    for (int i = 0; i < 7; ++i) {
        for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
        if (i == 1) held = got.back().image;   // the presenter keeps frame 2 for a while
    }
    CHECK(got.size() == 7u);
    for (std::size_t i = 2; i < got.size(); ++i) CHECK(got[i].image != held);
    CHECK(got.back().seq > got.front().seq);
}

// rc9 ping-pong present: after the present images exist, a flip hands out the target's own image; the frames read back
// are the same as the copies were, a flip with no drawing shows the previous pixels (owed pixels copied back), and a
// frame that starts with a whole-surface clear skips that copy.
TEST(ping_pong_present_keeps_the_pixels) {
    ngbt_nv::Stream full = ngbt_nv::scene_clear();
    ngbt_nv::Stream bare;   // the same surface, flipped with nothing drawn
    ngbt_nv::surface_setup(bare, 0x0);
    bare.op(0x012C, 0);
    const auto before = g_vk->work();
    std::vector<ngb::gfx::Image> shown;
    ngb::gfx::NvSurface last;
    auto run = [&](ngbt_nv::Stream& s) {
        ngb::gfx::Kelvin k(*g_vk, &s.ram);
        k.set_present([&](const ngb::gfx::NvSurface& surf) {
            GpuFrame f;
            ngb::gfx::Image img;
            if (g_vk->snapshot(surf, &f) && g_vk->read_snapshot(f, &img)) shown.push_back(img);
            last = surf;
        });
        for (const auto& mp : s.m) k.method(0x97, mp.first, mp.second);
    };
    for (int i = 0; i < 5; ++i) run(full);
    run(bare);
    run(bare);
    ngb::gfx::Image now;
    CHECK(g_vk->read(last, &now));   // the surface itself, after two flips without drawing
    run(full);
    const auto after = g_vk->work();
    CHECK(shown.size() == 8u);
    for (const auto& im : shown) CHECK(im.w == shown[0].w && im.h == shown[0].h && im.rgba == shown[0].rgba);
    CHECK(now.rgba == shown[0].rgba);
    CHECK(after.present_swaps > before.present_swaps);
    CHECK(after.present_fills > before.present_fills);
    CHECK(after.present_fills_skipped > before.present_fills_skipped);
}

TEST(device_loss_is_fatal_and_stops_the_renderer) {
    PFN_vkGetInstanceProcAddr gipa = ngb::pgraph::load_vulkan_loader();
    VkNvRenderer vk;
    CHECK(vk.open(gipa));
    CHECK(!vk.fatal());
    vk.inject_fault(VK_ERROR_DEVICE_LOST);
    ngbt_nv::Stream s = ngbt_nv::scene_triangle();
    ngb::gfx::Image img;
    CHECK(!ngbt_nv::run(s, vk, &img));   // the flip's readback submit fails
    CHECK(vk.fatal() && vk.fatal_result() == VK_ERROR_DEVICE_LOST);
    ngbt_nv::Stream s2 = ngbt_nv::scene_clear();
    CHECK(!ngbt_nv::run(s2, vk, &img));  // every later call is a no-op
    vk.close();
}

int main() {
    PFN_vkGetInstanceProcAddr gipa = ngb::pgraph::load_vulkan_loader();
    std::unique_ptr<VkNvRenderer> vk(new VkNvRenderer);
    if (!gipa || !vk->open(gipa)) {
        std::printf("vk_present: SKIP (%s)\n", gipa ? vk->error().c_str() : "no Vulkan loader");
        return 0;
    }
    std::unique_ptr<VkCompositor> comp(new VkCompositor);
    if (!comp->open(vk->shared())) {
        std::printf("vk_present: compositor open failed: %s\n", comp->error().c_str());
        return 1;
    }
    std::printf("vk_present: device %s\n", vk->device_name().c_str());
    g_vk = vk.get();
    g_comp = comp.get();
    const int rc = ngbt::run_all("vk_present");
    comp.reset();
    vk.reset();
    return rc;
}
