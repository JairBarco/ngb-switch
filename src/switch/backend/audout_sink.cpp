// SPDX-License-Identifier: GPL-3.0-or-later
#include "audout_sink.hpp"

#include <stdlib.h>
#include <string.h>

namespace ngb::sw {

bool AudoutSink::init(platform::AudioPacer* pacer) {
    pacer_ = pacer;
    rc_ = audoutInitialize();
    if (R_FAILED(rc_)) return false;
    inited_ = true;
    const size_t bytes = kFrames * 2 * sizeof(int16_t);
    static_assert(kFrames * 2 * sizeof(int16_t) <= kBufferBytes, "an audout buffer is one page");
    for (int i = 0; i < kBuffers; ++i) {
        mem_[i] = aligned_alloc(0x1000, kBufferBytes);
        if (!mem_[i]) return false;
        memset(mem_[i], 0, kBufferBytes);
        bufs_[i].next = nullptr;
        bufs_[i].buffer = mem_[i];
        bufs_[i].buffer_size = kBufferBytes;
        bufs_[i].data_size = bytes;
        bufs_[i].data_offset = 0;
    }
    rc_ = audoutStartAudioOut();
    if (R_FAILED(rc_)) return false;
    started_ = true;
    for (int i = 0; i < kBuffers; ++i) audoutAppendAudioOutBuffer(&bufs_[i]);  // silence primes the queue
    mon_.poll(static_cast<int64_t>(armTicksToNs(armGetSystemTick())), 0, kBuffers);
    return true;
}

bool AudoutSink::submit(AudioOutBuffer& b) {
    pacer_->read(static_cast<int16_t*>(b.buffer), kFrames);  // always kFrames: concealment covers a short ring
    b.data_size = kFrames * 2 * sizeof(int16_t);
    rc_ = audoutAppendAudioOutBuffer(&b);
    return R_SUCCEEDED(rc_);
}

int AudoutSink::poll() {
    if (!started_) return 0;
    int n = 0;
    // Drain the released-buffer queue (we do not rely on its contents), then refill every buffer the service no
    // longer holds. Robust against several buffers being released between two polls.
    AudioOutBuffer* released = nullptr;
    u32 count = 0;
    audoutGetReleasedAudioOutBuffer(&released, &count);
    unsigned held_before = 0;
    for (int i = 0; i < kBuffers; ++i) {
        bool held = true;
        if (R_FAILED(audoutContainsAudioOutBuffer(&bufs_[i], &held))) {
            ++held_before;  // unknown: not counted as an empty queue
            continue;
        }
        if (held) ++held_before;
        else if (submit(bufs_[i])) ++n;
    }
    const int64_t now = static_cast<int64_t>(armTicksToNs(armGetSystemTick()));
    mon_.poll(now, held_before, static_cast<unsigned>(n));
    if ((polls_++ & 0xFF) == 0) {  // the device's own played-sample counter, about four times a second
        u64 played = 0;
        if (R_SUCCEEDED(audoutGetAudioOutPlayedSampleCount(&played))) mon_.played(now, played);
    }
    return n;
}

void AudoutSink::shutdown() {
    if (started_) audoutStopAudioOut();
    if (inited_) audoutExit();
    for (auto& m : mem_) { free(m); m = nullptr; }
    started_ = inited_ = false;
}

}  // namespace ngb::sw
