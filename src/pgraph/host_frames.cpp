// SPDX-License-Identifier: GPL-3.0-or-later
#include "host_frames.hpp"

#include <algorithm>
#include <vector>

#include "frame_capture.hpp"
#include "frame_dir.hpp"
#include "frame_stats.hpp"

#include "../gfx/image.hpp"
#include "../gfx/kelvin.hpp"
#include "../gfx/nv_renderer.hpp"
#include "../overlay/png.hpp"
#include "../platform/prof_hooks.hpp"
#include "pgraph_tap.hpp"
#include "render_split.hpp"
#include "vk_loader.hpp"
#include "../gfx/quality_map.hpp"
#include "../gfx/stable30.hpp"
#include "../gfx/stable30_under30.hpp"
#include "../overlay/session.hpp"
#include "../platform/input_map.hpp"
#include "vk_compositor.hpp"
#include "vk_offscreen.hpp"
#include "vk_renderer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace ngb::pgraph {

namespace {
// Local triage (NGB_PGRAPH_REF_DIFF, never in CI): area-average resize of an RGBA image to w x h.
gfx::Image area_resize(const gfx::Image& in, int w, int h) {
    if (in.w == w && in.h == h) return in;
    gfx::Image out(w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const double x0 = double(x) * in.w / w, x1 = double(x + 1) * in.w / w;
            const double y0 = double(y) * in.h / h, y1 = double(y + 1) * in.h / h;
            double acc[4] = {0, 0, 0, 0}, wsum = 0;
            for (int sy = int(y0); sy < in.h && sy < y1; ++sy)
                for (int sx = int(x0); sx < in.w && sx < x1; ++sx) {
                    const double wx = std::min<double>(sx + 1, x1) - std::max<double>(sx, x0);
                    const double wy = std::min<double>(sy + 1, y1) - std::max<double>(sy, y0);
                    const double wt = wx * wy;
                    const std::uint8_t* p = in.px(sx, sy);
                    for (int c = 0; c < 4; ++c) acc[c] += wt * p[c];
                    wsum += wt;
                }
            std::uint8_t* o = out.px(x, y);
            for (int c = 0; c < 4; ++c) o[c] = static_cast<std::uint8_t>(wsum > 0 ? acc[c] / wsum + 0.5 : 0);
        }
    return out;
}
present::Image to_png(const gfx::Image& g) {
    present::Image o;
    o.w = g.w;
    o.h = g.h;
    o.rgba = g.rgba;
    return o;
}
}  // namespace

bool FrameDumpBackend::submit(const present::Image& f) {
    const std::uint64_t k = frames++;
    ++inspected;
    bool any = false;
    for (std::size_t i = 4; i + 3 < f.rgba.size() && !any; i += 4)
        any = std::memcmp(&f.rgba[i], &f.rgba[0], 3) != 0;
    if (!any && !f.rgba.empty()) any = f.rgba[0] | f.rgba[1] | f.rgba[2];
    if (any) ++non_empty;
    if (k % every_ != 0) return true;
    char name[64];
    std::snprintf(name, sizeof name, "/frame_%06llu.png", static_cast<unsigned long long>(k));
    if (overlay::write_file(dir_ + name, overlay::encode_png(f))) ++written;
    else ++write_failures;
    return true;
}

// Stable 30 on the harness: frames reported by the flip probe (any thread), consumed by the render thread.
namespace {
std::mutex g_s30_mu;
std::vector<gfx::Stable30Frame> g_s30_frames;
std::atomic<bool> g_s30_external{false};
std::atomic<double> g_s30_gpu_ms{0};
}  // namespace
void stable30_host_frame(double frame_ms, double cpu_ms, double gpu_ms) {
    g_s30_external.store(true, std::memory_order_relaxed);
    std::lock_guard<std::mutex> g(g_s30_mu);
    if (g_s30_frames.size() < 4096) g_s30_frames.push_back({frame_ms, cpu_ms, gpu_ms});
}
double host_flip_gpu_ms() { return g_s30_gpu_ms.load(std::memory_order_relaxed); }

struct HostFrames::Impl final : PgraphTap::Consumer {
    VkNvRenderer vk;   // the Vulkan renderer; Vulkan-only calls (pipelines(), shared(), rt_samples()...) stay on it
    std::unique_ptr<GpuBackend> native;   // an injected backend (Options::open_native); null on the Vulkan path
    GpuBackend& gb;   // everything the harness needs from any backend goes through the seam
    explicit Impl(std::unique_ptr<GpuBackend> n) : native(std::move(n)), gb(native ? *native : static_cast<GpuBackend&>(vk)) {}
    // Render split (render_split.hpp; on unless NGB_RENDER_SPLIT=0): Kelvin draws through it; destroyed before vk.
    std::unique_ptr<RenderSplit> split;
    std::unique_ptr<FrameDumpBackend> backend;
    std::unique_ptr<gfx::Kelvin> kelvin;
    std::unique_ptr<PgraphTap> tap;
    bool finished = false;
    mutable std::mutex mu;  // guards the counters read by summary() from another thread
    std::uint64_t present_failures = 0;

    // Reference diff (local triage, NGB_PGRAPH_REF_DIFF="from-to[,from-to...]" in flips, NGB_PGRAPH_REF_EVERY=n, default
    // 1): a second decoder with the CPU reference renderer sees the same methods; inside a window it draws, and at every
    // n-th flip of the window its image is compared with the GPU renderer's, per 16x16 tile (frames stay under the
    // frame directory, which is under ~/ngb-local).
    gfx::NvCpuRenderer ref_r;
    std::unique_ptr<gfx::Kelvin> ref;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ref_win;
    unsigned ref_every = 1;
    std::string ref_dir;
    gfx::Image ref_img;
    std::uint64_t ref_img_flip = ~0ull, ref_flips = 0;
    bool ref_in_window(std::uint64_t f) const {
        for (const auto& w : ref_win)
            if (f >= w.first && f <= w.second) return true;
        return false;
    }
    bool ref_compare_flip(std::uint64_t f) const {
        for (const auto& w : ref_win)
            if (f >= w.first && f <= w.second && ((f - w.first) % ref_every) == (ref_every - 1)) return true;
        return false;
    }
    void ref_prepare() {   // before each method: draw in the window (flip numbers are 1-based as presented)
        if (ref) ref->set_state_only(!ref_in_window(ref->stats().flips + 1));
    }
    void ref_present(const gfx::NvSurface& s) {
        ref_flips = ref->stats().flips;   // counts flips seen in state-only mode too
        if (ref_compare_flip(ref_flips) && ref_r.read(s, &ref_img)) ref_img_flip = ref_flips;
    }
    void ref_compare(const gfx::Image& vkimg) {
        if (ref_img_flip != flips || ref_img.w <= 0) return;
        const gfx::Image g = area_resize(vkimg, ref_img.w, ref_img.h);
        gfx::Image diff(g.w, g.h);
        const int T = 16, tx = (g.w + T - 1) / T, ty = (g.h + T - 1) / T;
        std::vector<double> tile(static_cast<std::size_t>(tx) * ty, 0.0);
        double total = 0;
        for (int y = 0; y < g.h; ++y)
            for (int x = 0; x < g.w; ++x) {
                const std::uint8_t *a = g.px(x, y), *b = ref_img.px(x, y);
                int d = 0;
                for (int c = 0; c < 3; ++c) d += std::abs(int(a[c]) - int(b[c]));
                d /= 3;
                total += d;
                tile[static_cast<std::size_t>(y / T) * tx + x / T] += d;
                std::uint8_t* o = diff.px(x, y);
                o[0] = static_cast<std::uint8_t>(std::min(255, d * 4));
                o[1] = o[2] = static_cast<std::uint8_t>(std::min(255, d));
                o[3] = 255;
            }
        std::vector<std::pair<double, int>> order;
        for (std::size_t i = 0; i < tile.size(); ++i) order.emplace_back(tile[i] / (T * T), static_cast<int>(i));
        std::sort(order.rbegin(), order.rend());
        double edge[4] = {0, 0, 0, 0};   // left, right, top, bottom 16 px strips (cut-off edges show there first)
        for (int y = 0; y < g.h; ++y)
            for (int x = 0; x < g.w; ++x) {
                const std::uint8_t *a = g.px(x, y), *b = ref_img.px(x, y);
                const int d = (std::abs(int(a[0]) - b[0]) + std::abs(int(a[1]) - b[1]) + std::abs(int(a[2]) - b[2])) / 3;
                if (x < T) edge[0] += d;
                if (x >= g.w - T) edge[1] += d;
                if (y < T) edge[2] += d;
                if (y >= g.h - T) edge[3] += d;
            }
        char nm[96];
        std::snprintf(nm, sizeof nm, "/ref_%06llu_", static_cast<unsigned long long>(flips));
        overlay::write_file(ref_dir + nm + "gpu.png", overlay::encode_png(to_png(g)));
        overlay::write_file(ref_dir + nm + "cpu.png", overlay::encode_png(to_png(ref_img)));
        overlay::write_file(ref_dir + nm + "diff.png", overlay::encode_png(to_png(diff)));
        std::fprintf(stderr, "[refdiff] flip=%llu size=%dx%d (gpu %dx%d) mean=%.3f edges(l,r,t,b)=%.2f,%.2f,%.2f,%.2f worst:",
                     (unsigned long long)flips, g.w, g.h, vkimg.w, vkimg.h, total / (double(g.w) * g.h),
                     edge[0] / (T * g.h), edge[1] / (T * g.h), edge[2] / (T * g.w), edge[3] / (T * g.w));
        for (std::size_t i = 0; i < 6 && i < order.size(); ++i)
            std::fprintf(stderr, " (%d,%d)=%.1f", (order[i].second % tx) * T, (order[i].second / tx) * T, order[i].first);
        std::fprintf(stderr, "\n");
        ref_img_flip = ~0ull;
    }

    std::function<bool()> draw_from;   // Options::draw_from; cleared once it returned true
    void check_draw_from() {
        if (draw_from && draw_from()) {
            draw_from = nullptr;
            kelvin->set_state_only(false);
        }
    }
    void method(std::uint32_t cls, std::uint32_t m, std::uint32_t p) override {
        std::lock_guard<std::mutex> g(mu);
        check_draw_from();
        const Item one{m, p, cls};
        capture.before(&one, 1);
        if (ref) { ref_prepare(); ref->method(cls, m, p); }
        kelvin->method(cls, m, p);
        capture.after(&one, 1, *kelvin, tap->nv2a());
    }
    void batch(const Item* it, std::size_t n) override {   // one lock per batch, not per method
        std::lock_guard<std::mutex> g(mu);
        check_draw_from();
        static_assert(sizeof(Item) == 3 * sizeof(std::uint32_t), "Item is three words (method_run stride)");
        capture.before(it, n);
        for (std::size_t i = 0; i < n; ++i) {
            // rc8: a run of one index or inline-array method in one call (as GameFrames); not with the CPU reference
            // renderer attached, which takes every method.
            if (!ref && gfx::Kelvin::may_span(it[i].cls, it[i].method)) {
                if (const std::size_t k = kelvin->method_span(&it[i].method, n - i)) {
                    beat();
                    i += k - 1;
                    continue;
                }
            }
            if (ref) { ref_prepare(); ref->method(it[i].cls, it[i].method, it[i].param); }
            kelvin->method(it[i].cls, it[i].method, it[i].param);
            // A slow batch (GPU-bound draws) is progress, not a stall (pgraph_tap.hpp). Every 64 methods: an atomic add
            // per method was 8 % of the harness's render thread (the console's GameFrames has no per-method beat), which
            // skewed the host-to-console render factor (FRAME_BUDGET.md, rc8 budget model).
            if ((i & 63) == 63) beat();
        }
        capture.after(it, n, *kelvin, tap->nv2a());
        beat();
    }
    // Frame capture (frame_capture.hpp; local): NGB_PGRAPH_CAPTURE_FLIP=n arms it at the n-th decoded flip, so frame n + 1
    // is captured into NGB_PGRAPH_CAPTURE_OUT (default frame.ngbcap); the GPU image of that frame's surface goes next
    // to it as <out>.ref.png for the round trip (tools/tests/capture_roundtrip.sh).
    FrameCapture capture;
    std::uint64_t capture_flip = 0;
    std::string capture_out;
    // Readback-free flip (ADR 0025 amendment 4): the surface is copied on the GPU and submitted without a wait; only
    // the frames written as PNG (every Nth) are read back. NGB_PGRAPH_READBACK=1 restores a readback per flip.
    bool readback_all = false;
    bool fsr = false;   // NGB_PGRAPH_PRESET=performance + NGB_PGRAPH_FSR=1: the compositor upscales with FSR1
    // Stable 30 (NGB_STABLE30=1): the console's controller on the harness. s30_base is the quality without the mode.
    bool s30_on = false, s30_fsr_base = false, s30_msaa_ready = false;
    gfx::Stable30Controller s30;
    gfx::NvQuality s30_base;
    double s30_floor = 1.0, s30_gpu_prev = 0;
    std::chrono::steady_clock::time_point s30_last{};
    void stable30_step() {
        const auto now = std::chrono::steady_clock::now();
        const double now_ms = std::chrono::duration<double, std::milli>(now.time_since_epoch()).count();
        std::vector<gfx::Stable30Frame> fed;
        {
            std::lock_guard<std::mutex> g(g_s30_mu);
            fed.swap(g_s30_frames);
        }
        if (g_s30_external.load(std::memory_order_relaxed)) {
            for (const gfx::Stable30Frame& f : fed) s30.frame(f);
        } else if (s30_last.time_since_epoch().count()) {   // no probe: the renderer's own flip-to-flip time
            s30.frame({std::chrono::duration<double, std::milli>(now - s30_last).count(), 0,
                       g_s30_gpu_ms.load(std::memory_order_relaxed)});
        }
        s30_last = now;
        if (s30_base.msaa > 1) {   // as on the console: an MSAA step (either way) only with its pipelines built
            const auto ps = gb.pipeline_stats();
            const bool ready = ps.prewarm_other_ready && ps.prewarm_left == 0 && ps.spec_requested <= ps.spec_built + ps.spec_failed;
            s30.set_up_blocked(!ready && s30.level() >= 2);
            const bool offer = ready || s30.level() >= 2;
            if (offer != s30_msaa_ready) {
                s30_msaa_ready = offer;
                s30.set_available(gfx::stable30_available(s30_base, s30_floor, offer));
                std::fprintf(stderr, "[pgraph] STABLE30_MSAA_READY %d flip=%llu other_count_recipes=%llu\n", offer ? 1 : 0,
                             (unsigned long long)flips, (unsigned long long)ps.prewarm_other_samples);
            }
        }
        const int before = s30.level(), reverts = s30.reverts();
        if (!s30.tick(now_ms)) return;
        stable30_set(before, s30.level() > before ? "down" : s30.reverts() > reverts ? "revert" : "up");
    }
    void stable30_set(int before, const char* what) {
        bool f = false;
        const gfx::NvQuality q = gfx::stable30_apply(s30_base, s30.level(), s30_floor, &f);
        gb.set_quality(q);
        gfx::stable30_publish_level(true, s30.level());   // under30: level=
        fsr = s30_fsr_base || f;
        std::fprintf(stderr, "[pgraph] STABLE30 step=%s flip=%llu level=%d (%s) from=%d scale=%.3f msaa=%d pcf=%d aniso=%d fsr=%d %s\n",
                     what, (unsigned long long)flips, s30.level(), s30.level_name(), before,
                     q.scale, q.msaa, q.shadow_pcf ? 1 : 0, q.anisotropy, fsr ? 1 : 0, s30.diag_fields().c_str());
    }
    VkCompositor compositor;
    std::unique_ptr<VkOffscreenBackend> offscreen;
    std::unique_ptr<present::Presenter> gpu_presenter;
    overlay::DrawList overlay_dl;   // the overlay session's draw list (empty without --overlay-chord)
    std::unique_ptr<overlay::Session> session;
    unsigned chord_frame = 0;
    std::uint64_t overlay_open_frames = 0, overlay_open_written = 0, overlay_opened = 0;
    bool was_open = false;
    // Runs the settings overlay for this presented frame: the chord is held for 40 frames (past the open hold) from chord_frame.
    void step_overlay() {
        overlay_dl.clear();
        if (!session) return;
        overlay::PadFrame pf;
        const std::uint64_t k = backend->frames;
        if (k >= chord_frame && k < chord_frame + 40) pf.buttons = platform::kOverlayChord;
        session->update(16, pf);
        const bool open = session->menu().is_open();
        if (open && !was_open) ++overlay_opened;
        was_open = open;
        if (open) {
            ++overlay_open_frames;
            if (backend->wants(k)) ++overlay_open_written;
        }
        session->draw(overlay_dl);
    }
    std::uint64_t present_ns = 0, flips = 0;
    // Flash triage (NGB_FLASH_LOG=<file>, local only): every presented frame read back from the output image, its
    // luma / white fraction / hash written per line (numbers only) and spikes and stale frames counted.
    std::FILE* flash_log = nullptr;
    FlashDetector flash;
    std::uint64_t flash_spikes = 0, flash_stale = 0, flash_frames = 0;
    void flash_frame(const present::Image& im, const gfx::KelvinStats& k) {
        const FrameStats f = frame_stats(im.rgba.data(), im.w, im.h);
        ++flash_frames;
        for (const auto& e : flash.push(f)) ++(e.stale ? flash_stale : flash_spikes);
        const auto& w = gb.work();
        const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch()).count();
        std::fprintf(flash_log, "%llu %lld %.3f %.3f %.5f %016llx %llu %llu %llu %llu %llu %llu\n", (unsigned long long)flips,
                     now, f.luma, f.luma_centre, f.white, (unsigned long long)f.hash, (unsigned long long)k.draws,
                     (unsigned long long)w.present_swaps, (unsigned long long)w.present_copies,
                     (unsigned long long)w.present_fills, (unsigned long long)w.present_fills_skipped,
                     (unsigned long long)gb.pipeline_stats().uber_draws);
    }
    // Per-flip counters for frame-time analysis (NGB_PGRAPH_FRAME_LOG=<file>, local measurement, ADR 0028): wall
    // clock (ms since the epoch, as --timeline), then cumulative render-thread busy and CPU time, GPU time, pipelines
    // and draws. Counts and timings only.
    std::FILE* frame_log = nullptr;
    gfx::PosixFileSystem cache_fs;
    void log_frame(const gfx::KelvinStats& k) {
        if (!frame_log) return;
        const PgraphTap::Counters c = tap->counters();
        const auto& w = gb.work();
        const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::system_clock::now().time_since_epoch()).count();
        const auto ps = gb.pipeline_stats();
        RenderSplit::Counters sc;
        if (split) sc = split->counters();
        std::fprintf(frame_log, "%llu %lld %llu %llu %.3f %llu %llu %llu %.3f %llu %llu %llu %.3f %llu %llu %llu %llu %llu "
                                "%llu %.3f %llu %.3f %llu %.3f %llu %llu %llu\n",
                     (unsigned long long)flips, now, (unsigned long long)c.busy_us, (unsigned long long)c.busy_cpu_us,
                     w.gpu_ms, (unsigned long long)vk.pipelines(), (unsigned long long)k.draws,
                     (unsigned long long)k.draws_ff_gpu, w.pipeline_ms, (unsigned long long)ps.spec_draws,
                     (unsigned long long)ps.uber_draws, (unsigned long long)ps.spec_built, ps.spec_compile_ms,
                     (unsigned long long)sc.record_busy_us, (unsigned long long)sc.record_cpu_us,
                     (unsigned long long)(sc.parse_full_us + sc.parse_flip_us), (unsigned long long)sc.lag_us_sum,
                     (unsigned long long)sc.flip_exec_us_sum,
                     // rc10.1 stall attribution (cumulative): GPU drains, draw waits, texture uploads, targets created
                     (unsigned long long)w.idle_waits, w.ns_idle / 1e6, (unsigned long long)ps.draw_waits, ps.draw_wait_ms,
                     (unsigned long long)w.tex_uploads, w.ns_tex / 1e6, (unsigned long long)w.targets_created,
                     (unsigned long long)ps.ondemand_compiles, (unsigned long long)ps.uber_built);
    }
    // Per-pass GPU time window (NGB_PGRAPH_GPU_PASSES=1, NGB_PGRAPH_GPU_PASSES_FLIPS=from-to; whole run otherwise): the
    // stats restart at flip `from` and the report is kept at flip `to` (local measurement, gpu_pass_prof.hpp).
    std::uint64_t pass_from = 0, pass_to = 0;
    std::string pass_report;
    std::uint32_t scene_seen = 0;   // the last profiler scene close seen (prof_hooks.hpp g_scene_closed)
    void gpu_pass_window() {
        if (!gb.gpu_pass_profiling()) return;
        if (flips == pass_from && pass_from) vk.reset_gpu_pass_stats();
        if (flips == pass_to && pass_to) pass_report = vk.gpu_pass_stats().report(pass_to - pass_from);
        // rc11 R1: the console's per-class GPU_PASSES table, fed the same way as boot::GameFrames does on the console
        GpuPassTable& t = gb.gpu_pass_table();
        t.end_flip();
        const std::uint32_t sc = ngb::prof::g_scene_closed.load(std::memory_order_acquire);
        if (sc != scene_seen) {
            scene_seen = sc;
            t.close_scene(static_cast<int>(sc & 15u));
        } else if (!ngb::prof::g_prof_active.load(std::memory_order_relaxed)) {
            t.close_scene(GpuPassTable::kAll);
        }
    }
    // Render thread, from Kelvin's flip: present now, or (render split) queue it behind the frame's draws with the
    // decoder's counters as they are at this flip.
    void on_flip(const gfx::NvSurface& s) {
        const bool cap_ref = capture.recording();   // this flip ends the captured frame
        if (capture_flip && kelvin->stats().flips == capture_flip)
            capture.arm(capture_out, "harness flip=" + std::to_string(capture_flip + 1));
        if (split && split->poll()) {
            const gfx::KelvinStats k = kelvin->stats();
            split->flip([this, s, k, cap_ref] { present(s, k, cap_ref); });
        } else {
            present(s, kelvin->stats(), cap_ref);
        }
    }
    void present(const gfx::NvSurface& s, const gfx::KelvinStats& kst, bool cap_ref = false) {
        if (cap_ref) {   // the captured frame's surface as the GPU drew it (the replay's reference)
            gfx::Image g;
            if (gb.read(s, &g)) {   // PNG to look at, PAM for ngb-vk-replay --ref
                gfx::write_file_bytes(capture_out + ".ref.png", gfx::encode_png(g));
                gfx::write_file_bytes(capture_out + ".ref.pam", gfx::encode_pam(g));
            }
        }
        const auto t0 = std::chrono::steady_clock::now();
        ++flips;
        {   // frame boundary for the raw sample trace and the RC12 event trace / stall watchdog
            const std::uint32_t np = ngb::prof::g_presents.fetch_add(1, std::memory_order_relaxed) + 1;
            ngb::etrace::event(ngb::etrace::kPresent, 0, np, 0);
        }
        log_frame(kst);
        gpu_pass_window();
        {   // GPU time of the newest flip with timestamps (cumulative counter, lags the flip by a frame or two): for the
            // harness's gpu-scale load model and Stable 30. A counter only; nothing is drawn differently.
            const double gpu_total = gb.work().gpu_ms;
            if (gpu_total > s30_gpu_prev) g_s30_gpu_ms.store(gpu_total - s30_gpu_prev, std::memory_order_relaxed);
            s30_gpu_prev = gpu_total;
        }
        if (s30_on) stable30_step();
        // rc11 stall work (local A/B): NGB_PGRAPH_SCALE_TOGGLE=a:b:n switches the render scale between a and b every n
        // flips, as dynamic resolution does on the console, to measure what a scale change costs (target re-creation).
        {
            static const struct T { double a = 0, b = 0; unsigned long long n = 0; } tg = [] {
                T t;
                if (const char* e = std::getenv("NGB_PGRAPH_SCALE_TOGGLE")) std::sscanf(e, "%lf:%lf:%llu", &t.a, &t.b, &t.n);
                return t;
            }();
            if (tg.n && flips % tg.n == 0) {
                gfx::NvQuality q = vk.quality();
                q.scale = (flips / tg.n) % 2 ? tg.b : tg.a;
                gb.set_quality(q);
            }
        }
        gfx::Image img;
        bool ok;
        if (ref && ref_img_flip == flips) {   // reference diff frame: read the GPU image back and compare
            gfx::Image g;
            if (gb.read(s, &g)) ref_compare(g);
        }
        if (readback_all) {
            ok = gb.read(s, &img);
        } else if (gpu_presenter) {
            step_overlay();
            // The Switch path on the host (ADR 0025 amendment 6): snapshot, blit into the "swapchain" image (output
            // size, linear scaling), nothing on the CPU; the frames written as PNG are read back from that image.
            GpuFrame f;
            ok = vk.snapshot(s, &f) &&
                 gpu_presenter->present_gpu([&](const present::GpuTarget& t, present::GpuTargetState* st) {
                     return compositor.record(t, &f, overlay_dl, overlay::Color{0, 0, 0, 255},
                                              fsr ? VkCompositor::Filter::Fsr : VkCompositor::Filter::Linear, st);
                 });
            const bool want = backend->wants(backend->frames);
            if (ok && (want || flash_log)) {
                present::Image shown;
                ok = offscreen->read_last(&shown);
                if (ok && flash_log) flash_frame(shown, kst);
                if (want) {
                    img.w = shown.w;
                    img.h = shown.h;
                    img.rgba = std::move(shown.rgba);
                }
            }
        } else if (backend->wants(backend->frames)) {
            ok = gb.read(s, &img);
        } else {
            if (native) {   // an injected backend: a snapshot when it has one, else nothing to keep (the frame is not written)
                GpuFrameHandle h;
                ok = !native->snapshots() || native->snapshot_frame(s, &h, 0);
            } else {
                GpuFrame f;
                ok = vk.snapshot(s, &f);
            }
        }
        if (!ok) ++present_failures;
        else if (!img.rgba.empty()) {
            present::Image out;
            out.w = img.w;
            out.h = img.h;
            out.rgba = std::move(img.rgba);
            backend->submit(out);
        } else {
            backend->skip();
        }
        present_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    }
};

std::unique_ptr<HostFrames> HostFrames::start(const Options& o, std::string* err) {
    const char* home = std::getenv("HOME");
    if (!prepare_frame_dir(o.dir, home ? home : "", err)) return nullptr;
    std::unique_ptr<GpuBackend> injected;
    if (o.open_native) {
        injected = o.open_native(err);
        if (!injected) {
            if (err && err->empty()) *err = "the injected backend did not open";
            return nullptr;
        }
    }
    auto impl = std::make_unique<Impl>(std::move(injected));
    const bool vulkan = !impl->native;   // the Vulkan-only parts below run for the default backend only
    if (vulkan) {
        PFN_vkGetInstanceProcAddr gipa = load_vulkan_loader();
        if (!gipa) {
            *err = "no Vulkan loader (install: brew install molten-vk vulkan-loader)";
            return nullptr;
        }
        if (!impl->vk.open(gipa)) {
            *err = impl->gb.error();
            return nullptr;
        }
    }
    impl->backend = std::make_unique<FrameDumpBackend>(o.dir, o.every);
    impl->tap = std::make_unique<PgraphTap>(PgraphTap::Options{20, o.flip_wait_ms});
    // The reference diff reads both decoders at the flip on one thread: no split with it.
    if (render_split_from_env() && !std::getenv("NGB_PGRAPH_REF_DIFF")) {
        impl->split = std::make_unique<RenderSplit>(impl->gb);
        std::fprintf(stderr, "[pgraph] render split on (NGB_RENDER_SPLIT=0 turns it off): parse and record on two threads\n");
    }
    impl->kelvin = std::make_unique<gfx::Kelvin>(impl->split ? static_cast<gfx::NvRenderer&>(*impl->split) : static_cast<gfx::NvRenderer&>(impl->gb),
                                                 &impl->tap->memory());
    impl->kelvin->set_log([](const std::string& l) { std::fprintf(stderr, "%s\n", l.c_str()); });
    impl->readback_all = std::getenv("NGB_PGRAPH_READBACK") != nullptr;
    if (const char* f = std::getenv("NGB_FLASH_LOG")) impl->flash_log = std::fopen(f, "w");
    // ADR 0028 A/B: NGB_PGRAPH_CPU_FF=1 keeps the fixed-function transform on the CPU.
    if (vulkan && !raw::gpu_ff_from_env(true)) impl->vk.set_gpu_ff(false);
    // ADR 0028 option 4: NGB_PGRAPH_SPEC=off|sync|async (default async) and the pipeline cache under the user's cache
    // directory (NGB_PGRAPH_CACHE_DIR overrides; NGB_PGRAPH_CACHE_DIR=off disables it).
    if (const char* m = vulkan ? std::getenv("NGB_PGRAPH_SPEC") : nullptr)
        impl->vk.set_spec_pipelines(!std::strcmp(m, "off") ? SpecPipelines::Off
                                    : !std::strcmp(m, "sync") ? SpecPipelines::Sync : SpecPipelines::Async);
    // Production default: no pipeline is built on the render thread. NGB_PGRAPH_SYNC_UBER=1 restores the old first-use
    // compile (A/B for docs/perf/HITCHES.md).
    impl->gb.set_async_uber(!std::getenv("NGB_PGRAPH_SYNC_UBER"));
    // rc10.1: before the pipeline cache opens, as on the console: the prewarm builds at the MSAA the draws use.
    // F2 on the harness (local measurement): NGB_PGRAPH_SCALE=1.5 (handheld 720p) or 2.25 (docked 1080p),
    // NGB_PGRAPH_ANISO=1..16.
    {
        gfx::NvQuality q;
        double s30_floor = 0.75;   // Stable 30: the preset's dynamic-resolution floor when a preset is named
        // NGB_PGRAPH_PRESET=performance|balanced|quality|enhanced (+ NGB_PGRAPH_DOCKED=1): the settings preset mapped to the
        // renderer exactly as the console build does (gfx::nv_quality_for); the knobs below then override single fields.
        if (const char* pr = std::getenv("NGB_PGRAPH_PRESET")) {
            const bool docked = std::getenv("NGB_PGRAPH_DOCKED") != nullptr;
            const std::string n = pr;
            int qi = -1;
            for (int i = 0; i < 4; ++i)
                if (n == settings::to_string(static_cast<settings::QualityPreset>(i))) qi = i;
            if (qi >= 0) {
                settings::Settings st;
                settings::GraphicsProfile& gp = docked ? st.docked : st.handheld;
                settings::apply_quality_preset(gp, static_cast<settings::QualityPreset>(qi), docked, true);
                const settings::ResolvedGraphics rg =
                    settings::resolve(st, docked ? settings::OperationMode::Docked : settings::OperationMode::Handheld);
                q = gfx::nv_quality_for(rg);
                s30_floor = gfx::dyn_res_plan_for(rg).floor;
                // rc11 FSR1, as on the console: NGB_PGRAPH_FSR=1 turns the preset's Settings "Upscaling" on (Performance only).
                impl->fsr = gfx::fsr_active(rg, gfx::fsr_override_from(std::getenv("NGB_PGRAPH_FSR")));
            } else {
                std::fprintf(stderr, "[pgraph] unknown NGB_PGRAPH_PRESET '%s'\n", pr);
            }
        }
        if (const char* v = std::getenv("NGB_PGRAPH_LOD")) q.lod_bias = static_cast<float>(std::atof(v));
        if (const char* v = std::getenv("NGB_PGRAPH_SCALE")) q.scale = std::atof(v);
        if (const char* v = std::getenv("NGB_PGRAPH_ANISO")) q.anisotropy = std::atoi(v);
        if (const char* v = std::getenv("NGB_PGRAPH_MSAA")) q.msaa = std::atoi(v);
        if (const char* v = std::getenv("NGB_PGRAPH_PCF")) q.shadow_pcf = v[0] != '0';   // rc10.1: shadow 2x2 PCF A/B
        // Movie upscaling (settings v14, default on as on the console): NGB_PGRAPH_FSR_MOVIE=0 off, =1 on.
        {
            const gfx::FsrOverride mo = gfx::fsr_override_from(std::getenv("NGB_PGRAPH_FSR_MOVIE"));
            if (mo != gfx::FsrOverride::None) q.movie_fsr = mo == gfx::FsrOverride::On;
        }
        // MEM-7: texture-cache cap in MiB (default: the renderer's 256, the application plan's cap).
        if (const char* v = std::getenv("NGB_PGRAPH_TEX_BUDGET_MB"))
            impl->gb.set_texture_budget(static_cast<std::uint64_t>(std::atof(v) * 1048576.0));
        // Stable 30 (NGB_STABLE30=1; off: nothing below runs). The first level's scale is the preset's dynamic-resolution
        // floor (NGB_STABLE30_FLOOR overrides; 0.75 without a preset). NGB_STABLE30_GPU_GATE_MS moves the GPU gate,
        // NGB_STABLE30_LEVEL=n pins level n from the first frame (cost of one level, no controller).
        if (gfx::stable30_enabled(false, std::getenv("NGB_STABLE30"))) {
            impl->s30_on = true;
            q.keep_other_msaa_warm = true;   // recipes first drawn in this run get their twin at the other MSAA count too
            impl->s30_base = q;
            impl->s30_fsr_base = impl->fsr;
            impl->s30_floor = s30_floor;
            if (const char* v = std::getenv("NGB_STABLE30_FLOOR")) impl->s30_floor = std::atof(v);
            gfx::Stable30Config sc;
            if (const char* v = std::getenv("NGB_STABLE30_GPU_GATE_MS")) sc.gpu_gate_ms = std::atof(v);
            impl->s30 = gfx::Stable30Controller(sc);
            impl->s30.set_available(gfx::stable30_available(q, impl->s30_floor, false));
            impl->gb.set_prewarm_also_samples({1, 2});   // as the console does (#298): both preset MSAA counts are prewarmed
            impl->compositor.set_fsr_prewarm(true);
            std::fprintf(stderr, "[pgraph] STABLE30 on avail=0x%x floor=%.3f gpu_gate_ms=%.1f\n", impl->s30.available(),
                         impl->s30_floor, impl->s30.config().gpu_gate_ms);
            gfx::stable30_publish_level(true, 0);   // under30: level= (the controller starts at the preset)
            if (const char* v = std::getenv("NGB_STABLE30_LEVEL")) {
                gfx::stable30_publish_level(true, std::max(0, std::min(gfx::kStable30Levels - 1, std::atoi(v))));
                impl->s30_on = false;   // pinned: no controller
                bool f = false;
                q = gfx::stable30_apply(q, std::atoi(v), impl->s30_floor, &f);
                impl->fsr = impl->fsr || f;
                std::fprintf(stderr, "[pgraph] STABLE30 pinned level=%d fsr=%d\n", std::atoi(v), impl->fsr ? 1 : 0);
            }
        }
        impl->gb.set_quality(q);
        if (impl->fsr) std::fprintf(stderr, "[pgraph] upscaler fsr1 easu+rcas (NGB_PGRAPH_FSR=1, Performance preset)\n");
        if (q != gfx::NvQuality())
            std::fprintf(stderr, "[pgraph] quality scale=%.3f anisotropy=%d msaa=%d lod_bias=%.1f\n", impl->vk.quality().scale,
                         impl->vk.quality().anisotropy, impl->vk.samples(), static_cast<double>(impl->vk.quality().lod_bias));
    }
    {
        std::string dir;
        if (const char* d = std::getenv("NGB_PGRAPH_CACHE_DIR")) dir = d;
        else if (const char* x = std::getenv("XDG_CACHE_HOME")) dir = std::string(x) + "/ngb-switch/pipelines";
#ifdef __APPLE__
        else if (home) dir = std::string(home) + "/Library/Caches/ngb-switch/pipelines";
#else
        else if (home) dir = std::string(home) + "/.cache/ngb-switch/pipelines";
#endif
        if (!dir.empty() && dir != "off") {
            impl->gb.open_pipeline_cache(impl->cache_fs, dir);
            const auto ps = impl->gb.pipeline_stats();
            std::fprintf(stderr, "[pgraph] pipeline cache %s: blob %llu bytes, %llu recipes prewarming\n", dir.c_str(),
                         (unsigned long long)ps.cache_loaded_bytes, (unsigned long long)ps.recipes_loaded);
            std::string from = o.prewarm_from;
            if (from.empty())
                if (const char* f = std::getenv("NGB_PGRAPH_PREWARM_FROM")) from = f;
            if (!from.empty()) {
                const std::size_t n = impl->gb.add_prewarm_recipes(impl->cache_fs, from);
                std::fprintf(stderr, "[pgraph] --prewarm-from: %llu recipes added to the prewarm list\n", (unsigned long long)n);
            }
            // rc10 first-launch prewarm phase as the console runs it (local A/B): NGB_PGRAPH_PREWARM_PHASE=<helpers> builds
            // every recipe not yet prewarmed before the first frame, then prints the console's PREWARM line.
            if (const char* ph = std::getenv("NGB_PGRAPH_PREWARM_PHASE")) {
                const unsigned helpers = static_cast<unsigned>(std::max(0, std::atoi(ph)));
                if (impl->gb.begin_prewarm_phase(helpers, nullptr) > 0) {
                    GpuPrewarmPhase p = impl->gb.prewarm_phase();
                    while (!(p = impl->gb.prewarm_phase()).finished) std::this_thread::sleep_for(std::chrono::milliseconds(16));
                    impl->gb.end_prewarm_phase(false);
                    p = impl->gb.prewarm_phase();
                    std::fprintf(stderr,
                                 "[pgraph] PREWARM total=%llu done=%llu ms=%.0f build_ms=%.1f per_build_ms=%.1f recipes=%llu "
                                 "resumed=%llu threads=%u skipped=0\n",
                                 (unsigned long long)p.total, (unsigned long long)p.done, p.elapsed_ms, p.build_ms,
                                 p.done ? p.build_ms / static_cast<double>(p.done) : 0.0, (unsigned long long)p.recipes,
                                 (unsigned long long)p.recipes_resumed, p.threads);
                } else {
                    std::fprintf(stderr, "[pgraph] PREWARM none (fewer than %zu recipes not prewarmed)\n", VkNvRenderer::kPrewarmPhaseMin);
                }
            }
        }
    }
    if (const char* w = std::getenv("NGB_PGRAPH_GPU_PASSES_FLIPS")) {
        unsigned long long a = 0, b = 0;
        if (std::sscanf(w, "%llu-%llu", &a, &b) == 2 && b > a) {
            impl->pass_from = a;
            impl->pass_to = b;
        }
    }
    if (const char* f = std::getenv("NGB_PGRAPH_FRAME_LOG")) {
        impl->frame_log = std::fopen(f, "w");
        if (impl->frame_log)
            std::fprintf(impl->frame_log, "# flip wall_ms busy_us busy_cpu_us gpu_ms pipelines draws draws_ff_gpu "
                                          "pipeline_ms spec_draws uber_draws spec_built spec_compile_ms "
                                          "rec_busy_us rec_cpu_us parse_stall_us lag_us flip_exec_us "
                                          "idle_waits idle_ms draw_waits draw_wait_ms tex_uploads tex_ms targets_created "
                                          "ondemand uber_built\n");
    }
    if (o.draw_from) {
        impl->draw_from = o.draw_from;
        impl->kelvin->set_state_only(true);
    }
    if (o.overlay_chord_frame) {
        overlay::SessionConfig sc;
        sc.settings_path = o.dir + "/settings.toml";   // local, next to the frames (never in the repository)
        sc.surface_w = 1280;
        sc.surface_h = 720;
        impl->session = std::make_unique<overlay::Session>(sc);
        impl->chord_frame = o.overlay_chord_frame;
    }
    // Zero-copy presenter at the handheld output size, like the Switch (NGB_PGRAPH_NO_GPU_PRESENT=1: snapshot only).
    if (!impl->readback_all && vulkan && !std::getenv("NGB_PGRAPH_NO_GPU_PRESENT") && impl->compositor.open(impl->vk.shared())) {
        impl->offscreen = std::make_unique<VkOffscreenBackend>(impl->vk.shared(), VK_FORMAT_R8G8B8A8_UNORM);
        impl->gpu_presenter = std::make_unique<present::Presenter>(*impl->offscreen);
        if (!impl->gpu_presenter->open(present::OutputMode::Handheld)) {
            std::fprintf(stderr, "[pgraph] zero-copy presenter: %s; snapshot only\n", impl->offscreen->error().c_str());
            impl->gpu_presenter.reset();
            impl->offscreen.reset();
        }
    }
    if (const char* rd = std::getenv("NGB_PGRAPH_REF_DIFF")) {
        for (const char* q = rd; *q;) {
            char* e1 = nullptr;
            const unsigned long long a = std::strtoull(q, &e1, 10);
            unsigned long long b = a;
            if (*e1 == '-') b = std::strtoull(e1 + 1, &e1, 10);
            impl->ref_win.emplace_back(a, b);
            if (*e1 != ',') break;
            q = e1 + 1;
        }
        if (const char* v = std::getenv("NGB_PGRAPH_REF_EVERY")) impl->ref_every = std::max(1, std::atoi(v));
        impl->ref_dir = o.dir;
        impl->ref = std::make_unique<gfx::Kelvin>(impl->ref_r, &impl->tap->memory());
        impl->ref->set_state_only(true);
        Impl* rr = impl.get();
        impl->ref->set_present([rr](const gfx::NvSurface& s) { rr->ref_present(s); });
        std::fprintf(stderr, "[pgraph] reference diff: %zu window(s), every %u\n", impl->ref_win.size(), impl->ref_every);
    }
    if (const char* t = std::getenv("NGB_PGRAPH_TRACE_DRAWS")) impl->kelvin->set_trace_draws(std::atoi(t));  // local triage
    if (const char* f = std::getenv("NGB_PGRAPH_CAPTURE_FLIP")) {   // frame capture (local; the file holds game data)
        impl->capture_flip = std::strtoull(f, nullptr, 10);
        const char* o = std::getenv("NGB_PGRAPH_CAPTURE_OUT");
        impl->capture_out = o && *o ? o : "frame.ngbcap";
        std::fprintf(stderr, "[pgraph] frame capture armed at flip %llu -> %s\n",
                     static_cast<unsigned long long>(impl->capture_flip), impl->capture_out.c_str());
    }
    Impl* raw = impl.get();
    impl->kelvin->set_present([raw](const gfx::NvSurface& s) { raw->on_flip(s); });
    if (impl->split) impl->split->start();
    impl->tap->start(impl.get());
    dev::set_method_tap(impl->tap.get());
    std::fprintf(stderr, "[pgraph] renderer on %s, frames every %u to the frame directory\n", impl->gb.device_name().c_str(), o.every);
    return std::unique_ptr<HostFrames>(new HostFrames(std::move(impl)));
}

HostFrames::HostFrames(std::unique_ptr<Impl> i) : impl_(std::move(i)) {}

HostFrames::~HostFrames() {
    dev::set_method_tap(nullptr);
    if (impl_ && impl_->tap) impl_->tap->stop();
    if (impl_ && impl_->split) impl_->split->stop();
    if (impl_ && impl_->frame_log) std::fclose(impl_->frame_log);
    if (impl_ && impl_->flash_log) std::fclose(impl_->flash_log);
}

void HostFrames::finish() {
    if (!impl_ || impl_->finished) return;
    impl_->finished = true;
    if (impl_->tap) impl_->tap->stop();
    if (impl_->split) impl_->split->stop();   // the queued draws and flips first
    impl_->gb.wait_pipelines();
    impl_->gb.save_pipeline_cache();
}

std::string HostFrames::under30_lines(const char* prefix, bool fight_route) const {
    // Only the all class (and fight on a fight route): the harness never calls Profiler::guest_flip (the console's main
    // loop does), so every harness scene has an empty guest-frame histogram and classifies as loading.
    return impl_->tap->under30().lines(prefix, false, fight_route);
}

std::string HostFrames::summary() const {
    std::lock_guard<std::mutex> g(impl_->mu);
    const gfx::KelvinStats& k = impl_->kelvin->stats();
    const PgraphTap::Counters c = impl_->tap->counters();
    const FrameDumpBackend& b = *impl_->backend;
    char s[512];
    std::snprintf(s, sizeof s,
                  "pgraph: frames=%llu written=%llu non_empty=%llu/%llu draws=%llu triangles=%llu clears=%llu "
                  "unimplemented=%llu distinct_unimplemented=%zu unsupported_features=%llu texture_failures=%llu "
                  "vertex_fetch_failures=%llu ring_pushed=%llu dropped=%llu flip_timeouts=%llu vk_submits=%llu "
                  "pipelines=%llu textures=%llu",
                  (unsigned long long)b.frames, (unsigned long long)b.written, (unsigned long long)b.non_empty,
                  (unsigned long long)b.inspected,
                  (unsigned long long)k.draws, (unsigned long long)k.triangles, (unsigned long long)k.clears,
                  (unsigned long long)k.unimplemented, impl_->kelvin->unimplemented().size(),
                  (unsigned long long)k.unsupported_features, (unsigned long long)k.texture_failures,
                  (unsigned long long)k.vertex_fetch_failures, (unsigned long long)c.pushed,
                  (unsigned long long)c.dropped, (unsigned long long)c.flip_timeouts,
                  (unsigned long long)impl_->vk.submits(), (unsigned long long)impl_->vk.pipelines(),
                  (unsigned long long)impl_->vk.textures());
    // The most executed methods without a handler (class << 16 | method, count): local triage of what to add next.
    std::vector<std::pair<std::uint64_t, std::uint32_t>> top;
    for (const auto& u : impl_->kelvin->unimplemented()) top.emplace_back(u.second, u.first);
    std::sort(top.rbegin(), top.rend());
    std::string out = s;
    char t[640];
    std::snprintf(t, sizeof t, "\npgraph: render_thread_ms transform=%.1f state=%.1f renderer=%.1f vertices=%llu",
                  k.transform_ns / 1e6, k.state_ns / 1e6, k.renderer_ns / 1e6, (unsigned long long)k.vertices);
    out += t;
    // Where the producer (guest thread in sync mode, pusher thread in async) waited for the render thread.
    std::snprintf(t, sizeof t, "\npgraph: flip spacing in vblanks n1=%llu n2=%llu n3=%llu n4=%llu n5p=%llu", (unsigned long long)c.flip_vbl[0],
                  (unsigned long long)c.flip_vbl[1], (unsigned long long)c.flip_vbl[2], (unsigned long long)c.flip_vbl[3],
                  (unsigned long long)c.flip_vbl[4]);
    out += t;
    std::snprintf(t, sizeof t, "\npgraph: waits flip_waits=%llu flip_wait_ms=%.1f full_waits=%llu full_wait_ms=%.1f busy_ms=%.1f busy_cpu_ms=%.1f",
                  (unsigned long long)c.flip_waits, c.flip_wait_us / 1e3, (unsigned long long)c.full_waits, c.full_wait_us / 1e3,
                  c.busy_us / 1e3, c.busy_cpu_us / 1e3);
    out += t;
    std::snprintf(t, sizeof t, "\npgraph: tex_hash bytes=%llu calls=%llu dup_bytes=%llu ms=%.1f flips=%llu",
                  (unsigned long long)k.tex_hash_bytes, (unsigned long long)k.tex_hash_calls,
                  (unsigned long long)k.tex_hash_dup_bytes, k.tex_hash_ns / 1e6, (unsigned long long)k.flips);
    out += t;
    std::snprintf(t, sizeof t, "\npgraph: tex_decode ms=%.1f calls=%llu movie_frames=%llu movie_copy_ms=%.1f movie_streams=%llu",
                  k.tex_decode_ns / 1e6, (unsigned long long)k.tex_decode_calls, (unsigned long long)k.movie_frames,
                  k.movie_copy_ns / 1e6, (unsigned long long)k.movie_streams);
    out += t;
    // The title's own per-texture anisotropy (LOG_MAX_ANISO) over all decoded stages, and the trilinear ones (preset AF).
    std::snprintf(t, sizeof t, "\npgraph: tex_stages title_aniso 1x=%llu 2x=%llu 4x=%llu 8x=%llu trilinear=%llu",
                  (unsigned long long)k.tex_title_aniso[0], (unsigned long long)k.tex_title_aniso[1],
                  (unsigned long long)k.tex_title_aniso[2], (unsigned long long)k.tex_title_aniso[3],
                  (unsigned long long)k.tex_trilinear);
    out += t;
    std::snprintf(t, sizeof t, "\npgraph: tex_stages minf 0=%llu 1=%llu 2=%llu 3=%llu 4=%llu 5=%llu 6=%llu 7=%llu",
                  (unsigned long long)k.tex_minf[0], (unsigned long long)k.tex_minf[1], (unsigned long long)k.tex_minf[2],
                  (unsigned long long)k.tex_minf[3], (unsigned long long)k.tex_minf[4], (unsigned long long)k.tex_minf[5],
                  (unsigned long long)k.tex_minf[6], (unsigned long long)k.tex_minf[7]);
    out += t;
    std::snprintf(t, sizeof t,
                  "\npgraph: render_thread busy_ms=%.1f cpu_ms=%.1f batches=%llu present_ms=%.1f flips=%llu full_waits=%llu "
                  "full_wait_ms=%.1f%s",
                  c.busy_us / 1e3, c.busy_cpu_us / 1e3, (unsigned long long)c.batches, impl_->present_ns / 1e6,
                  (unsigned long long)impl_->flips, (unsigned long long)c.full_waits, c.full_wait_us / 1e3,
                  impl_->readback_all ? " readback=every-flip" : impl_->gpu_presenter ? " present=zero-copy" : " present=snapshot");
    out += t;
    if (impl_->split) {
        const RenderSplit::Counters sc = impl_->split->counters();
        std::snprintf(t, sizeof t,
                      "\npgraph: split flips=%llu cmds=%llu depth_avg=%.1f depth_max=%llu queued_mb_max=%.1f copy_mb=%.1f "
                      "parse_full_waits=%llu parse_full_ms=%.1f parse_flip_waits=%llu parse_flip_ms=%.1f drains=%llu "
                      "record_busy_ms=%.1f record_cpu_ms=%.1f record_idle_ms=%.1f lag_ms_avg=%.2f lag_ms_max=%.2f lag_queue_ms_max=%.2f "
                      "present_ms_avg=%.2f present_ms_max=%.2f lag_prev_flips=%llu lag_prev_ms_max=%.2f state_mb=%.1f "
                      "ahead_max=%llu fallback=%llu reason=%s ring_mb=%.1f ring_misses=%llu restarts=%llu last_reason=%s inline_ms=%.1f",
                      (unsigned long long)sc.flips, (unsigned long long)sc.cmds,
                      sc.depth_samples ? double(sc.depth_sum) / double(sc.depth_samples) : 0.0,
                      (unsigned long long)sc.depth_max, sc.bytes_max / 1048576.0, sc.copy_bytes / 1048576.0,
                      (unsigned long long)sc.parse_full_waits, sc.parse_full_us / 1e3, (unsigned long long)sc.parse_flip_waits,
                      sc.parse_flip_us / 1e3, (unsigned long long)sc.drains, sc.record_busy_us / 1e3, sc.record_cpu_us / 1e3,
                      sc.record_idle_us / 1e3, sc.flips ? sc.lag_us_sum / 1e3 / double(sc.flips) : 0.0, sc.lag_us_max / 1e3,
                      sc.lag_queue_us_max / 1e3, sc.flips ? sc.flip_exec_us_sum / 1e3 / double(sc.flips) : 0.0,
                      sc.flip_exec_us_max / 1e3, (unsigned long long)sc.lag_prev_flips, sc.lag_prev_us_max / 1e3,
                      sc.state_bytes / 1048576.0, (unsigned long long)sc.ahead_max, (unsigned long long)sc.fallbacks,
                      RenderSplit::fallback_name(sc.fallback), sc.ring_bytes / 1048576.0,
                      (unsigned long long)sc.ring_misses, (unsigned long long)sc.restarts,
                      RenderSplit::fallback_name(sc.last_fallback), sc.inline_us / 1e3);
        out += t;
    }
    std::snprintf(t, sizeof t, "\npgraph: tap batch_max_ms=%.1f slow_batches=%llu first_drop_batch=%llu",
                  c.batch_max_us / 1e3, (unsigned long long)c.slow_batches, (unsigned long long)c.first_drop_batch);
    out += t;
    std::snprintf(t, sizeof t, "\npgraph: overlay chord_frame=%u opened=%llu open_frames=%llu open_written=%llu",
                  impl_->chord_frame, (unsigned long long)impl_->overlay_opened,
                  (unsigned long long)impl_->overlay_open_frames, (unsigned long long)impl_->overlay_open_written);
    out += t;
    std::snprintf(t, sizeof t,
                  "\npgraph: draw_kinds vp=%llu ff=%llu ff_lit=%llu fog=%llu fog_final=%llu fogged_out=%llu bad_attr=%llu "
                  "fog_mode=%llu/%llu/%llu/%llu/%llu/%llu/%llu fog_gen=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu",
                  (unsigned long long)k.draws_vp, (unsigned long long)k.draws_ff, (unsigned long long)k.draws_ff_lit,
                  (unsigned long long)k.draws_fog, (unsigned long long)k.draws_fog_final,
                  (unsigned long long)k.draws_fogged_out, (unsigned long long)k.draws_bad_attr,
                  (unsigned long long)k.fog_mode_draws[0], (unsigned long long)k.fog_mode_draws[1],
                  (unsigned long long)k.fog_mode_draws[2], (unsigned long long)k.fog_mode_draws[3],
                  (unsigned long long)k.fog_mode_draws[4], (unsigned long long)k.fog_mode_draws[5],
                  (unsigned long long)k.fog_mode_draws[6], (unsigned long long)k.fog_gen_draws[0],
                  (unsigned long long)k.fog_gen_draws[1], (unsigned long long)k.fog_gen_draws[2],
                  (unsigned long long)k.fog_gen_draws[3], (unsigned long long)k.fog_gen_draws[4],
                  (unsigned long long)k.fog_gen_draws[5], (unsigned long long)k.fog_gen_draws[6],
                  (unsigned long long)k.fog_gen_draws[7]);
    out += t;
    if (impl_->capture_flip) {   // frame capture (local)
        const std::string r = impl_->capture.result();
        out += "\npgraph: capture " + (r.empty() ? std::string("pending") : r);
    }
    {
        const gfx::VpStats& vp = impl_->kelvin->vp_stats();
        std::snprintf(t, sizeof t, "\npgraph: vp vertices=%llu instructions=%llu const_writes=%llu no_final=%llu "
                      "rel_oob=%llu gpu_draws=%llu gpu_vertices=%llu gpu_vp=%d",
                      (unsigned long long)vp.vertices, (unsigned long long)vp.instructions,
                      (unsigned long long)vp.const_writes, (unsigned long long)vp.no_final,
                      (unsigned long long)vp.rel_oob,
                      (unsigned long long)k.draws_vp_gpu, (unsigned long long)k.vp_gpu_vertices,
                      impl_->gb.gpu_vp() ? 1 : 0);
        out += t;
    }
    if (impl_->s30_on) out += "\npgraph: STABLE30 on " + impl_->s30.diag_fields();
    std::snprintf(t, sizeof t, "\npgraph: rtt hits=%llu cpu_writes=%llu rejects=%llu gpu_samples=%llu",
                  (unsigned long long)k.rtt_hits, (unsigned long long)k.rtt_cpu_writes, (unsigned long long)k.rtt_rejects,
                  (unsigned long long)impl_->vk.rt_samples());
    out += t;
    {
        const auto& w = impl_->gb.work();
        std::snprintf(t, sizeof t,
                      "\npgraph: gpu_work passes=%llu barriers=%llu draws=%llu vertex_mb=%.1f ring_flushes=%llu "
                      "pipeline_ms=%.1f pipeline_max_ms=%.1f fence_wait_max_ms=%.1f gpu_ms=%.1f%s ff_draws=%llu "
                      "ff_state_writes=%llu ff_attr_mb=%.1f vp_draws=%llu vp_prog_writes=%llu vp_state_writes=%llu",
                      (unsigned long long)w.passes, (unsigned long long)w.barriers, (unsigned long long)w.draws,
                      w.vertex_bytes / 1048576.0, (unsigned long long)w.ring_flushes, w.pipeline_ms, w.pipeline_max_ms,
                      w.fence_wait_max_ms, w.gpu_ms, w.gpu_timed ? "" : "(untimed)", (unsigned long long)w.ff_draws,
                      (unsigned long long)w.ff_state_writes, k.ff_gpu_attr_bytes / 1048576.0, (unsigned long long)w.vp_draws,
                      (unsigned long long)w.vp_prog_writes, (unsigned long long)w.vp_state_writes);
        out += t;
        // Render-thread phases inside the renderer (ADR 0041, the console's RENDER_PHASES fields): cumulative ms.
        std::snprintf(t, sizeof t,
                      "\npgraph: phases phase_draw_ms=%.1f phase_tex_ms=%.1f phase_pipe_ms=%.1f phase_desc_ms=%.1f "
                      "phase_fence_ms=%.1f phase_snap_ms=%.1f phase_submits=%llu dset_reuses=%llu",
                      w.ns_draw / 1e6, w.ns_tex / 1e6, w.ns_pipe / 1e6, w.ns_desc / 1e6, w.ns_fence / 1e6, w.ns_snap / 1e6,
                      (unsigned long long)w.submits, (unsigned long long)impl_->vk.descriptor_set_reuses());
        out += t;
        // rc12: frames drawn with the shadow PCF shed (gfx/shadow_pcf_budget.hpp), for the budget's threshold checks.
        std::snprintf(t, sizeof t, "\npgraph: shadow_pcf shed_frames=%llu", (unsigned long long)w.shadow_pcf_shed_frames);
        out += t;
        // G5a (NGB_PGRAPH_SHADOW_PCF_MIN_PX): shadow-map draws taken to one compare, against all shadow-map stages.
        {
            const gfx::KelvinStats& ks = impl_->kelvin->stats();
            std::snprintf(t, sizeof t, " pcf_small_draws=%llu pcf_small_per_flip=%.2f shadow_stages=%llu",
                          (unsigned long long)ks.shadow_pcf_small,
                          ks.flips ? double(ks.shadow_pcf_small) / double(ks.flips) : 0.0, (unsigned long long)ks.shadow_stages);
            out += t;
        }
        // rc11 P5: state commands the draws recorded and skipped; set and sampler lookups the draw path skipped.
        std::snprintf(t, sizeof t,
                      "\npgraph: binds pipeline=%llu set=%llu push=%llu dynamic=%llu skipped=%llu desc_fast=%llu "
                      "sampler_fast=%llu",
                      (unsigned long long)w.bind_pipe, (unsigned long long)w.bind_set, (unsigned long long)w.bind_push,
                      (unsigned long long)w.bind_dyn, (unsigned long long)w.bind_skipped, (unsigned long long)w.desc_fast,
                      (unsigned long long)w.smp_fast);
        out += t;
        // rc9 ping-pong present: flips handed out by swapping images, by copying; owed pixels copied back or skipped.
        std::snprintf(t, sizeof t, "\npgraph: present swaps=%llu copies=%llu fills=%llu fills_skipped=%llu",
                      (unsigned long long)w.present_swaps, (unsigned long long)w.present_copies,
                      (unsigned long long)w.present_fills, (unsigned long long)w.present_fills_skipped);
        out += t;
        if (impl_->flash_log) {
            std::snprintf(t, sizeof t, "\npgraph: flash frames=%llu spikes=%llu stale=%llu",
                          (unsigned long long)impl_->flash_frames, (unsigned long long)impl_->flash_spikes,
                          (unsigned long long)impl_->flash_stale);
            out += t;
        }
        std::snprintf(t, sizeof t, "\npgraph: memory rings_mb=%.1f ring_grows=%llu targets_mb=%.1f target_peak_mb=%.1f evicted=%llu",
                      impl_->gb.ring_bytes() / 1048576.0, (unsigned long long)w.ring_grows,
                      impl_->gb.target_bytes() / 1048576.0, w.target_peak_bytes / 1048576.0,
                      (unsigned long long)w.targets_evicted);
        out += t;
        // MEM-7: texture cache bytes against its cap, evictions, BC uploads; the renderer's device memory.
        std::snprintf(t, sizeof t,
                      " tex_mb=%.1f tex_peak_mb=%.1f tex_budget_mb=%.1f tex_count=%llu tex_evicted=%llu tex_evicted_dead=%llu "
                      "tex_uploads=%llu tex_reuploads=%llu tex_bc=%llu tex_retired_mb=%.1f device_mb=%.1f device_peak_mb=%.1f staging_shrinks=%llu",
                      impl_->gb.texture_bytes() / 1048576.0, w.tex_peak_bytes / 1048576.0,
                      impl_->gb.texture_budget() / 1048576.0, (unsigned long long)impl_->vk.textures(),
                      (unsigned long long)w.textures_evicted, (unsigned long long)w.tex_evicted_dead,
                      (unsigned long long)w.tex_uploads, (unsigned long long)w.tex_reuploads, (unsigned long long)w.tex_bc, impl_->vk.texture_retired_bytes() / 1048576.0,
                      impl_->vk.device_bytes() / 1048576.0, w.device_peak_bytes / 1048576.0,
                      (unsigned long long)w.staging_shrinks);
        out += t;
        // rc11 P3 texture uploads: bytes and time through staging, submits a full staging ring forced, budget deferrals.
        std::snprintf(t, sizeof t,
                      "\npgraph: upload mb=%.1f ms=%.1f staging_flushes=%llu staging_mb=%.1f deferred=%llu pending=%zu "
                      "over_frames=%llu budget_kb=%llu",
                      w.upload_bytes / 1048576.0, w.ns_upload / 1e6, (unsigned long long)w.staging_flushes,
                      impl_->vk.staging_bytes() / 1048576.0, (unsigned long long)w.uploads_deferred,
                      impl_->vk.uploads_pending(), (unsigned long long)w.upload_over_frames,
                      (unsigned long long)(impl_->vk.upload_budget() / 1024u));
        out += t;
        // rc11 movie frames: ring uploads, draws that found the frame in the ring, ring images made, their bytes.
        std::snprintf(t, sizeof t, "\npgraph: movie uploads=%llu hits=%llu images=%llu mb=%.1f fsr=%llu fsr_hits=%llu%s%s",
                      (unsigned long long)w.movie_uploads, (unsigned long long)w.movie_hits,
                      (unsigned long long)w.movie_images, impl_->vk.movie_bytes() / 1048576.0,
                      (unsigned long long)w.movie_fsr, (unsigned long long)w.movie_fsr_hits,
                      impl_->vk.movie_fsr_error().empty() ? "" : " fsr_error=", impl_->vk.movie_fsr_error().c_str());
        out += t;
    }
    {
        const auto ps = impl_->gb.pipeline_stats();
        std::snprintf(t, sizeof t,
                      "\npgraph: pipelines spec_requested=%llu spec_built=%llu spec_failed=%llu prewarmed=%llu "
                      "spec_draws=%llu uber_draws=%llu compile_ms=%.1f compile_max_ms=%.1f cache_hits=%llu "
                      "cache_misses=%llu%s cache_loaded=%llu cache_saved=%llu recipes_loaded=%llu recipes_skipped=%llu "
                      "ondemand_compiles=%llu prewarm_ms=%.1f prewarm_released=%llu prewarm_max_batch=%llu "
                      "fallback_frames=%llu recipes=%s",
                      (unsigned long long)ps.spec_requested, (unsigned long long)ps.spec_built,
                      (unsigned long long)ps.spec_failed, (unsigned long long)ps.prewarmed,
                      (unsigned long long)ps.spec_draws, (unsigned long long)ps.uber_draws, ps.spec_compile_ms,
                      ps.spec_compile_max_ms, (unsigned long long)ps.cache_hits, (unsigned long long)ps.cache_misses,
                      ps.feedback ? "" : "(no feedback)", (unsigned long long)ps.cache_loaded_bytes,
                      (unsigned long long)ps.cache_saved_bytes, (unsigned long long)ps.recipes_loaded,
                      (unsigned long long)ps.recipes_skipped, (unsigned long long)ps.ondemand_compiles, ps.prewarm_ms,
                      (unsigned long long)ps.prewarm_released, (unsigned long long)ps.prewarm_max_batch,
                      (unsigned long long)ps.fallback_frames, ps.recipes_status);
        out += t;
        std::snprintf(t, sizeof t,
                      "\npgraph: compile uber_built=%llu uber_compile_ms=%.1f skipped_draws=%llu draw_waits=%llu "
                      "draw_wait_ms=%.1f draw_wait_max_ms=%.1f draw_wait_timeouts=%llu draw_wait_frame_caps=%llu "
                      "draw_wait_frame_max_ms=%.1f sync_compiles=%llu",
                      (unsigned long long)ps.uber_built, ps.uber_compile_ms, (unsigned long long)ps.skipped_draws,
                      (unsigned long long)ps.draw_waits, ps.draw_wait_ms, ps.draw_wait_max_ms,
                      (unsigned long long)ps.draw_wait_timeouts, (unsigned long long)ps.draw_wait_frame_caps,
                      ps.draw_wait_frame_max_ms, (unsigned long long)ps.sync_compiles);
        out += t;
    }
    if (impl_->gb.gpu_pass_profiling()) {   // NGB_PGRAPH_GPU_PASSES=1: per-pass GPU time (the window, else the whole run)
        const std::string r = !impl_->pass_report.empty() ? impl_->pass_report
                                                          : impl_->vk.gpu_pass_stats().report(impl_->flips);
        std::size_t at = 0;
        while (at < r.size()) {
            const std::size_t nl = r.find('\n', at);
            out += "\npgraph: " + r.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
            if (nl == std::string::npos) break;
            at = nl + 1;
        }
        // rc11 R1: the same table the console writes as GPU_PASSES diag lines (scenes the profiler closed; the whole
        // run as class "all" without --profile)
        const std::string tb = impl_->gb.gpu_pass_table().table("v=2 " + impl_->gb.gpu_timestamp_status() + " host=1");
        for (at = 0; at < tb.size();) {
            const std::size_t nl = tb.find('\n', at);
            out += "\npgraph: GPU_PASSES " + tb.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
            if (nl == std::string::npos) break;
            at = nl + 1;
        }
    }
    {   // rc11 R3: distinct vertex / fragment stages vs pipelines built
        const StageModuleCounts sm = impl_->gb.stage_module_counts();
        char t[160];
        std::snprintf(t, sizeof t, "\npgraph: stage_pipelines=%llu stage_vs=%llu stage_fs=%llu",
                      (unsigned long long)sm.pipelines, (unsigned long long)sm.vs, (unsigned long long)sm.fs);
        out += t;
    }
    out += "\npgraph: features=";
    {
        std::vector<std::pair<std::uint64_t, std::string>> fs;
        for (const auto& f : impl_->kelvin->features()) fs.emplace_back(f.second, f.first);
        std::sort(fs.rbegin(), fs.rend());
        for (std::size_t i = 0; i < fs.size(); ++i) out += (i ? "; " : "") + fs[i].second + "*" + std::to_string(fs[i].first);
    }
    out += "\npgraph: top_unimplemented=";
    for (std::size_t i = 0; i < top.size() && i < 12; ++i) {
        char b[48];
        std::snprintf(b, sizeof b, "%s%02x:%04x*%llu", i ? "," : "", top[i].second >> 16, top[i].second & 0xFFFF,
                      (unsigned long long)top[i].first);
        out += b;
    }
    {
        const GpuPipelineStats ps = impl_->gb.pipeline_stats();
        char t[256];
        std::snprintf(t, sizeof t,
                      "\npgraph: demand twins=%llu promoted=%llu spec_promoted=%llu demand_ms=%.1f demand_max_ms=%.1f bump_fallback_draws=%llu "
                      "bump_prewarmed=%llu",
                      (unsigned long long)ps.demand_twins, (unsigned long long)ps.uber_promoted, (unsigned long long)ps.spec_promoted,
                      ps.demand_ms, ps.demand_max_ms,
                      (unsigned long long)ps.bump_fallback_draws, (unsigned long long)ps.bump_prewarmed);
        out += t;
    }
    // The console diag's UNSUPPORTED census (texture formats, shader modes, shadow and bump stages) for local triage.
    out += "\npgraph: census=" + impl_->kelvin->unsupported_census();
    return out;
}

}  // namespace ngb::pgraph
