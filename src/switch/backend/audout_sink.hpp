// SPDX-License-Identifier: GPL-3.0-or-later
// audout output (ADR 0039): four 512-frame buffers (10.7 ms each, at most 42.7 ms queued in the service) refilled from
// the platform AudioPacer, which answers from the AudioRing with a jitter buffer, concealment and drift correction.
// Was three 1024-frame buffers read straight from the ring (ADR 0027). Compiled by ./Makefile only; unverified on
// hardware.
#pragma once
#include <stdint.h>

#include <switch.h>

#include "audio_device_stats.hpp"
#include "audio_pacer.hpp"

namespace ngb::sw {

class AudoutSink {
public:
    static constexpr int kBuffers = 4;
    static constexpr uint32_t kFrames = 512;          // 512 frames * 2 ch * 2 B = 2048 B of data
    static constexpr uint32_t kBufferBytes = 0x1000;  // each buffer in its own page-aligned page
    // Frames the service holds on average (the one playing half done): the device part of the output latency.
    static constexpr uint32_t kQueueFrames = kBuffers * kFrames - kFrames / 2;
    ~AudoutSink() { shutdown(); }
    bool init(platform::AudioPacer* pacer);
    // Refill buffers the device has released. Call at least every ~20 ms. Returns buffers submitted.
    int poll();
    void shutdown();
    Result last_error() const { return rc_; }
    bool running() const { return started_; }
    // Device-queue accounting (RC12 4.1 stage 6): dry queue, poll cadence, played against wall time. Measurement only.
    platform::DeviceQueueMonitor::Stats device_stats() const { return mon_.stats(); }

private:
    bool submit(AudioOutBuffer& b);
    AudioOutBuffer bufs_[kBuffers] = {};
    void* mem_[kBuffers] = {};
    platform::AudioPacer* pacer_ = nullptr;
    platform::DeviceQueueMonitor mon_{kFrames};
    uint32_t polls_ = 0;
    bool inited_ = false, started_ = false;
    Result rc_ = 0;
};

}  // namespace ngb::sw
