// SPDX-License-Identifier: GPL-3.0-or-later
// audout output: three 1024-frame buffers (the layout nfsmw-nx runs, PLATFORM_LAYER.md section 2) refilled from the
// platform AudioRing. Compiled by ./Makefile only; unverified on hardware.
#pragma once
#include <stdint.h>

#include <switch.h>

#include "audio_ring.hpp"

namespace ngb::sw {

class AudoutSink {
public:
    static constexpr int kBuffers = 3;
    static constexpr uint32_t kFrames = 1024;  // 1024 frames * 2 ch * 2 B = 4096 B, already page aligned
    ~AudoutSink() { shutdown(); }
    bool init(platform::AudioRing* ring);
    // Refill buffers the device has released. Call at least every ~20 ms. Returns buffers submitted.
    int poll();
    void shutdown();
    Result last_error() const { return rc_; }
    bool running() const { return started_; }

private:
    bool submit(AudioOutBuffer& b);
    AudioOutBuffer bufs_[kBuffers] = {};
    void* mem_[kBuffers] = {};
    platform::AudioRing* ring_ = nullptr;
    bool inited_ = false, started_ = false;
    Result rc_ = 0;
};

}  // namespace ngb::sw
