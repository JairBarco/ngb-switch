// SPDX-License-Identifier: GPL-3.0-or-later
// Single-producer / single-consumer ring of stereo s16 frames between the mixer thread (producer) and the
// device feeder (consumer, e.g. the audout queue refill). Design: PLATFORM_LAYER.md section 2.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ngb::platform {

constexpr int kOutputRate = 48000;     // audout native rate on Switch (unverified; nfsmw-nx also runs 48 kHz)
constexpr int kOutputChannels = 2;

class AudioRing {
public:
    explicit AudioRing(size_t capacity_frames);

    // Producer. Writes up to n frames; frames that do not fit are dropped (newest dropped) and counted as overrun.
    size_t write(const int16_t* frames, size_t n);
    // Consumer. Always fills n frames: missing ones are silence and counted as underrun (one event per call that
    // came up short).
    size_t read(int16_t* out, size_t n);
    // Consumer, for a reader that resamples or crossfades (AudioPacer): copies up to n frames starting `offset` frames
    // past the read position without consuming them, and consumes n frames. Neither counts an underrun.
    size_t peek(int16_t* out, size_t offset, size_t n) const;
    size_t consume(size_t n);

    size_t capacity() const { return cap_; }
    size_t available() const;  // frames ready to read
    size_t space() const;      // frames that can be written

    uint64_t overrun_frames() const { return overrun_.load(std::memory_order_relaxed); }
    uint64_t underrun_frames() const { return underrun_frames_.load(std::memory_order_relaxed); }
    uint64_t underrun_events() const { return underrun_events_.load(std::memory_order_relaxed); }
    void reset_stats();
    void clear();  // consumer side only, call while the producer is quiet

private:
    size_t cap_;
    std::vector<int16_t> buf_;  // cap_ * 2
    std::atomic<uint64_t> head_{0};  // total frames written
    std::atomic<uint64_t> tail_{0};  // total frames read
    std::atomic<uint64_t> overrun_{0}, underrun_frames_{0}, underrun_events_{0};
};

// Click-free gate for pause / resume / focus loss (5-10 ms fades, PLATFORM_LAYER.md section 2).
class GainRamp {
public:
    explicit GainRamp(int ramp_frames = 384 /* 8 ms at 48 kHz */) : ramp_(ramp_frames < 1 ? 1 : ramp_frames) {}
    void set_open(bool open) { target_ = open ? 1.0f : 0.0f; }
    bool target_open() const { return target_ > 0.5f; }
    bool fully_closed() const { return gain_ == 0.0f && target_ == 0.0f; }
    void jump_to_target() { gain_ = target_; }
    // Applies in place to interleaved stereo frames.
    void apply(int16_t* frames, size_t n);
private:
    int ramp_;
    float gain_ = 1.0f, target_ = 1.0f;
};

}  // namespace ngb::platform
