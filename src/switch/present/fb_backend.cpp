// SPDX-License-Identifier: GPL-3.0-or-later
#include "fb_backend.hpp"

#include <string.h>

namespace ngb::sw {

bool FbBackend::open(present::Extent e) {
    close();
    NWindow* win = nwindowGetDefault();
    if (!win) {  // no default window (e.g. applet without a layer): fail cleanly instead of dereferencing null in libnx
        rc_ = MAKERESULT(Module_Libnx, LibnxError_BadInput);
        return false;
    }
    // framebufferCreate sets the window's buffer dimensions; the compositor scales the layer to the panel or TV.
    rc_ = framebufferCreate(&fb_, win, static_cast<u32>(e.w), static_cast<u32>(e.h), PIXEL_FORMAT_RGBA_8888, 2);
    if (R_FAILED(rc_)) return false;
    rc_ = framebufferMakeLinear(&fb_);
    if (R_FAILED(rc_)) {
        framebufferClose(&fb_);
        return false;
    }
    open_ = true;
    ext_ = e;
    nwindowSetSwapInterval(win, static_cast<u32>(interval_));   // a failure leaves the default 1 (pacer measures it)
    return true;
}

bool FbBackend::set_swap_interval(int n) {
    interval_ = n < 1 ? 1 : n;
    NWindow* win = nwindowGetDefault();
    return win && R_SUCCEEDED(nwindowSetSwapInterval(win, static_cast<u32>(interval_)));
}

// Swapchain recreation on a dock/undock: the buffers are tied to their size, so close and create again on the same
// window (unverified on hardware: whether the compositor shows one stale frame in between).
bool FbBackend::resize(present::Extent e) { return open(e); }

bool FbBackend::submit(const present::Image& frame) {
    if (!open_ || frame.w != ext_.w || frame.h != ext_.h) return false;
    u32 stride = 0;
    u8* dst = static_cast<u8*>(framebufferBegin(&fb_, &stride));  // blocks until a buffer is free (vsync pacing)
    if (!dst) return false;
    const size_t row = static_cast<size_t>(frame.w) * 4;
    const u8* src = frame.rgba.data();
    if (stride == row) {
        memcpy(dst, src, row * static_cast<size_t>(frame.h));
    } else {
        for (int y = 0; y < frame.h; ++y) memcpy(dst + static_cast<size_t>(y) * stride, src + y * row, row);
    }
    framebufferEnd(&fb_);  // swizzles the linear shadow buffer into the block-linear one and queues it
    return true;
}

void FbBackend::close() {
    if (!open_) return;
    framebufferClose(&fb_);
    open_ = false;
}

}  // namespace ngb::sw
