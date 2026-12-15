// SPDX-License-Identifier: GPL-3.0-or-later
#include "presenter.hpp"

#include <cstdio>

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
    mode_ = m;
    if (e == extent_) return true;
    extent_ = e;
    if (!b_.resize(e)) {
        state_ = PresenterState::Failed;
        return false;
    }
    ++stats_.recreations;
    return true;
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
    events.push_back("resize " + ext_str(e) + (fail_resize ? " FAIL" : ""));
    if (fail_resize || !opened) return false;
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

void NullBackend::close() {
    events.push_back("close");
    opened = false;
}

}  // namespace ngb::present
