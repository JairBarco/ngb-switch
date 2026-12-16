// SPDX-License-Identifier: GPL-3.0-or-later
// Switch display backend on libnx's software framebuffer over the default NWindow (ADR 0024): two RGBA8888 buffers,
// linear shadow buffer (framebufferMakeLinear), vsync-paced by the buffer queue. Compiled by ./Makefile only.
// Written against libnx 4.12 headers (switch/display/framebuffer.h, native_window.h). Emulator-verified, console unconfirmed.
#pragma once
#include <switch.h>

#include "presenter.hpp"

namespace ngb::sw {

class FbBackend : public present::Backend {
public:
    ~FbBackend() override { close(); }
    const char* name() const override { return "nwindow-fb"; }
    bool open(present::Extent e) override;
    bool resize(present::Extent e) override;
    bool submit(const present::Image& frame) override;
    // The framebuffer's equivalent of the FIFO swap interval (ADR 0031): nwindowSetSwapInterval on the same NWindow,
    // re-applied whenever the buffers are created again.
    bool set_swap_interval(int n) override;
    void close() override;
    Result last_result() const { return rc_; }

private:
    Framebuffer fb_{};
    bool open_ = false;
    present::Extent ext_;
    Result rc_ = 0;
    int interval_ = 1;
};

}  // namespace ngb::sw
