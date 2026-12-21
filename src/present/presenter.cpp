// SPDX-License-Identifier: GPL-3.0-or-later
#include "presenter.hpp"

#include <algorithm>
#include <cstdio>
#include <string>

#include "../overlay/png.hpp"

namespace ngb::present {

Extent extent_for(OutputMode m) { return m == OutputMode::Docked ? Extent{1920, 1080} : Extent{1280, 720}; }

const char* mode_name(OutputMode m) { return m == OutputMode::Docked ? "docked" : "handheld"; }

bool Presenter::open(OutputMode m) {
    if (state_ == PresenterState::Open) close();
    mode_ = m;
    extent_ = extent_for(m);
    mode_pending_ = false;
    if (!b_.open(extent_)) {
        state_ = PresenterState::Failed;
        return false;
    }
    state_ = PresenterState::Open;
    return true;
}

bool Presenter::apply_mode(OutputMode m) {
    const Extent e = extent_for(m);
    const Extent before = extent_;
    mode_ = m;
    if (e == extent_) return true;
    // A recreation can fail transiently (memory, a display race around a dock change): once more, then back to the size that
    // was working. The mode stays the requested one (the caller's mode handling then proceeds once), the swapchain keeps the
    // previous size and the display scales it, instead of ending the process.
    bool ok = b_.resize(e);
    if (!ok) {
        ++stats_.recreate_retries;
        ok = b_.resize(e);
    }
    if (ok) {
        extent_ = e;
        ++stats_.recreations;
        return true;
    }
    if (before.w > 0 && before.h > 0 && b_.resize(before)) {
        ++stats_.recreate_fallbacks;
        return true;   // extent_ unchanged
    }
    extent_ = e;
    state_ = PresenterState::Failed;
    return false;
}

bool Presenter::set_mode(OutputMode m) {
    if (state_ != PresenterState::Open) {   // remembered; open() decides the extent
        mode_ = m;
        return state_ != PresenterState::Failed;
    }
    if (in_frame_) {
        mode_pending_ = true;
        pending_ = m;
        return true;
    }
    return apply_mode(m);
}

Image& Presenter::begin_frame(Color clear) {
    in_frame_ = true;
    if (frame_.w != extent_.w || frame_.h != extent_.h)
        frame_ = Image(extent_.w, extent_.h);
    const std::size_t n = frame_.rgba.size();
    for (std::size_t i = 0; i < n; i += 4) {
        frame_.rgba[i] = clear.r;
        frame_.rgba[i + 1] = clear.g;
        frame_.rgba[i + 2] = clear.b;
        frame_.rgba[i + 3] = 255;
    }
    return frame_;
}

bool Presenter::end_frame() {
    if (!in_frame_) return false;
    in_frame_ = false;
    bool ok = false;
    if (state_ == PresenterState::Open) {
        ok = b_.submit(frame_);
        if (ok) ++stats_.frames;
        else ++stats_.submit_failures;
    }
    if (mode_pending_) {
        mode_pending_ = false;
        if (state_ == PresenterState::Open && !apply_mode(pending_)) ok = false;
    }
    return ok;
}

bool Presenter::present(const DrawList& dl, Color clear) {
    Image& img = begin_frame(clear);
    overlay::render(dl, img);
    return end_frame();
}

void scale_nearest(const Image& src, Image& dst) {
    if (src.w <= 0 || src.h <= 0 || dst.w <= 0 || dst.h <= 0) return;
    if (src.w == dst.w && src.h == dst.h) {
        dst.rgba = src.rgba;
        return;
    }
    for (int y = 0; y < dst.h; ++y) {
        const std::size_t sy = static_cast<std::size_t>((static_cast<long long>(y) * src.h) / dst.h);
        for (int x = 0; x < dst.w; ++x) {
            const std::size_t sx = static_cast<std::size_t>((static_cast<long long>(x) * src.w) / dst.w);
            const std::uint8_t* sp = &src.rgba[(sy * static_cast<std::size_t>(src.w) + sx) * 4];
            std::uint8_t* dp = &dst.rgba[(static_cast<std::size_t>(y) * static_cast<std::size_t>(dst.w) + static_cast<std::size_t>(x)) * 4];
            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255;
        }
    }
}

bool Presenter::present_over(const Image* base, const DrawList& dl, Color clear) {
    Image& img = begin_frame(clear);
    if (base) scale_nearest(*base, img);
    overlay::render(dl, img);
    return end_frame();
}

bool Presenter::present_over(const Image* base, const DrawList& dl, Color clear, const Picture& pic) {
    const bool partial = pic.x1 > pic.x0 && pic.y1 > pic.y0 &&
                         (pic.x0 > 0 || pic.y0 > 0 || pic.x1 < extent_.w || pic.y1 < extent_.h);
    if (!partial || !base) return present_over(base, dl, clear);
    Image& img = begin_frame(clear);
    const int x0 = pic.x0 < 0 ? 0 : pic.x0, y0 = pic.y0 < 0 ? 0 : pic.y0;
    const int x1 = pic.x1 > img.w ? img.w : pic.x1, y1 = pic.y1 > img.h ? img.h : pic.y1;
    if (x1 > x0 && y1 > y0) {
        Image box(x1 - x0, y1 - y0);
        scale_nearest(*base, box);
        for (int y = 0; y < box.h; ++y)
            std::copy_n(&box.rgba[static_cast<std::size_t>(y) * static_cast<std::size_t>(box.w) * 4],
                        static_cast<std::size_t>(box.w) * 4,
                        &img.rgba[(static_cast<std::size_t>(y0 + y) * static_cast<std::size_t>(img.w) + static_cast<std::size_t>(x0)) * 4]);
    }
    overlay::render(dl, img);
    return end_frame();
}

bool Presenter::present_gpu(const GpuRecorder& rec) {
    if (in_frame_ || state_ != PresenterState::Open || !b_.gpu_capable()) return false;
    if (!b_.submit_gpu(rec)) {
        ++stats_.submit_failures;
        return false;
    }
    ++stats_.frames;
    ++stats_.gpu_frames;
    return true;
}

bool Presenter::clear(Color c) {
    if (in_frame_ || state_ != PresenterState::Open) return false;
    if (b_.clear_present(Color{c.r, c.g, c.b, 255})) {
        ++stats_.frames;
        ++stats_.gpu_clears;
        return true;
    }
    begin_frame(c);
    return end_frame();
}

bool Presenter::set_swap_interval(int n) {
    interval_ = n < 1 ? 1 : n;
    interval_hw_ = b_.set_swap_interval(interval_);
    return interval_hw_;
}

void Presenter::close() {
    in_frame_ = false;
    mode_pending_ = false;
    if (state_ != PresenterState::Closed) b_.close();
    state_ = PresenterState::Closed;
}

// ---- NullBackend

static std::string ext_str(Extent e) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%dx%d", e.w, e.h);
    return buf;
}

bool NullBackend::open(Extent e) {
    events.push_back("open " + ext_str(e) + (fail_open ? " FAIL" : ""));
    if (fail_open) return false;
    opened = true;
    extent = e;
    return true;
}

bool NullBackend::resize(Extent e) {
    const bool transient = fail_resizes > 0;
    if (transient) --fail_resizes;
    events.push_back("resize " + ext_str(e) + (fail_resize || transient ? " FAIL" : ""));
    if (fail_resize || transient || !opened) return false;
    extent = e;
    return true;
}

bool NullBackend::submit(const Image& frame) {
    const long idx = submits++;
    const bool size_ok = opened && frame.w == extent.w && frame.h == extent.h;
    const bool ok = size_ok && idx != fail_submit_at;
    char buf[96];
    std::snprintf(buf, sizeof buf, "submit %dx%d crc=%08x%s", frame.w, frame.h,
                  static_cast<unsigned>(overlay::crc32(frame.rgba.data(), frame.rgba.size())), ok ? "" : " FAIL");
    events.push_back(buf);
    if (ok) last = frame;
    return ok;
}

bool NullBackend::clear_present(Color c) {
    if (!gpu_clear) return false;
    char buf[64];
    std::snprintf(buf, sizeof buf, "clear %dx%d rgb=%02x%02x%02x%s", extent.w, extent.h, c.r, c.g, c.b,
                  opened ? "" : " FAIL");
    events.push_back(buf);
    return opened;
}

bool NullBackend::submit_gpu(const GpuRecorder& rec) {
    if (!gpu) return false;
    const long k = gpu_submits++;
    GpuTarget t;
    t.extent = extent;
    t.slot = static_cast<std::uint32_t>(k % 2);
    t.generation = 0;
    char buf[64];
    std::snprintf(buf, sizeof buf, "gpu %dx%d slot=%u", extent.w, extent.h, t.slot);
    if (!opened || k == fail_gpu_at || !rec(t, &last_gpu_state)) {
        events.push_back(std::string(buf) + " FAIL");
        return false;
    }
    events.push_back(buf);
    return true;
}

bool NullBackend::set_swap_interval(int n) {
    events.push_back("interval " + std::to_string(n) + (no_swap_interval ? " SOFT" : ""));
    if (no_swap_interval) return false;
    swap_interval = n;
    return true;
}

void NullBackend::close() {
    events.push_back("close");
    opened = false;
}

}  // namespace ngb::present
