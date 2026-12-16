// SPDX-License-Identifier: GPL-3.0-or-later
// Output side of the audio thread (ADR 0027): 48 kHz stereo s16 frames go to an AudioSink. Sinks here are portable:
// NullSink (counts), WavSink (a RIFF/WAVE file; tests and the local harness), RingSink (the SPSC AudioRing a device
// backend drains: audout on Switch, AudioQueue on the macOS harness) and TeeSink. All are called from one thread.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>

#include "audio_ring.hpp"

namespace ngb::platform {

class AudioSink {
public:
    virtual ~AudioSink() = default;
    virtual void write(const int16_t* stereo, size_t frames) = 0;
    virtual void service() {}  // called by the audio thread every loop (device refill)
    virtual void close() {}
};

class NullSink final : public AudioSink {
public:
    void write(const int16_t*, size_t frames) override { frames_ += frames; }
    uint64_t frames() const { return frames_; }
private:
    uint64_t frames_ = 0;
};

// 16-bit PCM stereo WAV at kOutputRate. The header's sizes are patched on close(); a run that dies first leaves a
// file whose header says 0 data bytes (the samples are still there).
class WavSink final : public AudioSink {
public:
    ~WavSink() override { close(); }
    bool open(const std::string& path);
    void write(const int16_t* stereo, size_t frames) override;
    void close() override;
    uint64_t frames() const { return frames_; }
    bool ok() const { return f_ != nullptr && !error_; }
private:
    std::FILE* f_ = nullptr;
    uint64_t frames_ = 0;
    bool error_ = false;
};

// 44-byte canonical WAV header for `frames` stereo s16 frames at `rate`.
void wav_header(uint8_t out[44], uint64_t frames, uint32_t rate = kOutputRate);

// Writes into an AudioRing; when the ring is full it waits up to max_wait_ms for the device to drain it (the device
// paces the audio thread), then drops what still does not fit (counted). on_service runs in service().
class RingSink final : public AudioSink {
public:
    RingSink(AudioRing& r, int max_wait_ms = 100, std::function<void()> on_service = {})
        : r_(r), max_wait_ms_(max_wait_ms), on_service_(std::move(on_service)) {}
    void write(const int16_t* stereo, size_t frames) override;
    void service() override { if (on_service_) on_service_(); }
    uint64_t dropped() const { return dropped_; }
private:
    AudioRing& r_;
    int max_wait_ms_;
    std::function<void()> on_service_;
    uint64_t dropped_ = 0;
};

class TeeSink final : public AudioSink {
public:
    TeeSink(AudioSink* a, AudioSink* b) : a_(a), b_(b) {}
    void write(const int16_t* s, size_t n) override { if (a_) a_->write(s, n); if (b_) b_->write(s, n); }
    void service() override { if (a_) a_->service(); if (b_) b_->service(); }
    void close() override { if (a_) a_->close(); if (b_) b_->close(); }
private:
    AudioSink* a_;
    AudioSink* b_;
};

// FNV-1a 64 over bytes (golden checksums of synthetic WAVs in tests).
uint64_t fnv1a64(const uint8_t* p, size_t n, uint64_t h = 0xcbf29ce484222325ull);

}  // namespace ngb::platform
