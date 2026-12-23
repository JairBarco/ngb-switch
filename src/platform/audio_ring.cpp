// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_ring.hpp"

#include "event_trace.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ngb::platform {

AudioRing::AudioRing(size_t capacity_frames)
    : cap_(capacity_frames ? capacity_frames : 1), buf_(cap_ * kOutputChannels, 0) {}

size_t AudioRing::available() const {
    return static_cast<size_t>(head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire));
}
size_t AudioRing::space() const { return cap_ - available(); }

size_t AudioRing::write(const int16_t* frames, size_t n) {
    const uint64_t head = head_.load(std::memory_order_relaxed);
    const uint64_t tail = tail_.load(std::memory_order_acquire);
    const size_t free_frames = cap_ - static_cast<size_t>(head - tail);
    const size_t w = std::min(n, free_frames);
    for (size_t i = 0; i < w; ++i) {
        const size_t slot = static_cast<size_t>((head + i) % cap_);
        buf_[slot * 2] = frames[i * 2];
        buf_[slot * 2 + 1] = frames[i * 2 + 1];
    }
    head_.store(head + w, std::memory_order_release);
    if (w < n) overrun_.fetch_add(n - w, std::memory_order_relaxed);
    return w;
}

size_t AudioRing::read(int16_t* out, size_t n) {
    const uint64_t tail = tail_.load(std::memory_order_relaxed);
    const uint64_t head = head_.load(std::memory_order_acquire);
    const size_t avail = static_cast<size_t>(head - tail);
    const size_t r = std::min(n, avail);
    for (size_t i = 0; i < r; ++i) {
        const size_t slot = static_cast<size_t>((tail + i) % cap_);
        out[i * 2] = buf_[slot * 2];
        out[i * 2 + 1] = buf_[slot * 2 + 1];
    }
    tail_.store(tail + r, std::memory_order_release);
    if (r < n) {
        std::memset(out + r * 2, 0, (n - r) * 2 * sizeof(int16_t));
        underrun_frames_.fetch_add(n - r, std::memory_order_relaxed);
        underrun_events_.fetch_add(1, std::memory_order_relaxed);
        if (etrace::on()) {   // RC12 event trace: the underrun (missing / available frames) and the watchdog's trigger
            etrace::g_underruns.fetch_add(1, std::memory_order_relaxed);
            etrace::event(etrace::kAudio, 1, static_cast<uint32_t>(n - r), r);
        }
    }
    return r;
}

size_t AudioRing::peek(int16_t* out, size_t offset, size_t n) const {
    const uint64_t tail = tail_.load(std::memory_order_relaxed);
    const uint64_t head = head_.load(std::memory_order_acquire);
    const size_t avail = static_cast<size_t>(head - tail);
    if (offset >= avail) return 0;
    const size_t r = std::min(n, avail - offset);
    for (size_t i = 0; i < r; ++i) {
        const size_t slot = static_cast<size_t>((tail + offset + i) % cap_);
        out[i * 2] = buf_[slot * 2];
        out[i * 2 + 1] = buf_[slot * 2 + 1];
    }
    return r;
}

size_t AudioRing::consume(size_t n) {
    const uint64_t tail = tail_.load(std::memory_order_relaxed);
    const uint64_t head = head_.load(std::memory_order_acquire);
    const size_t r = std::min(n, static_cast<size_t>(head - tail));
    tail_.store(tail + r, std::memory_order_release);
    return r;
}

void AudioRing::reset_stats() {
    overrun_.store(0);
    underrun_frames_.store(0);
    underrun_events_.store(0);
}

void AudioRing::clear() { tail_.store(head_.load(std::memory_order_acquire), std::memory_order_release); }

void GainRamp::apply(int16_t* frames, size_t n) {
    if (gain_ == target_) {
        if (gain_ == 1.0f) return;
        if (gain_ == 0.0f) { std::memset(frames, 0, n * 2 * sizeof(int16_t)); return; }
    }
    const float step = 1.0f / static_cast<float>(ramp_);
    for (size_t i = 0; i < n; ++i) {
        if (gain_ < target_) gain_ = std::min(target_, gain_ + step);
        else if (gain_ > target_) gain_ = std::max(target_, gain_ - step);
        for (int c = 0; c < 2; ++c) {
            const float v = static_cast<float>(frames[i * 2 + c]) * gain_;
            frames[i * 2 + c] = static_cast<int16_t>(std::lround(v));
        }
    }
}

}  // namespace ngb::platform
