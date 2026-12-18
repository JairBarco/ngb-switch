// SPDX-License-Identifier: GPL-3.0-or-later
#include "coreaudio_sink.hpp"

#include <AudioToolbox/AudioToolbox.h>

#include <cstring>

namespace ngb::hostaudio {

struct CoreAudioOut::Impl {
    static constexpr int kBuffers = 3;
    static constexpr UInt32 kFrames = 1024;
    AudioQueueRef q = nullptr;
    AudioQueueBufferRef bufs[kBuffers] = {};
    platform::AudioPacer* pacer = nullptr;

    static void refill(void* user, AudioQueueRef q, AudioQueueBufferRef b) {
        auto* self = static_cast<Impl*>(user);
        self->pacer->read(static_cast<int16_t*>(b->mAudioData), kFrames);  // ADR 0039: jitter buffer, fades
        b->mAudioDataByteSize = kFrames * 4;
        AudioQueueEnqueueBuffer(q, b, 0, nullptr);
    }
};

CoreAudioOut::CoreAudioOut() = default;
CoreAudioOut::~CoreAudioOut() { stop(); }

bool CoreAudioOut::start(platform::AudioPacer* pacer, std::string* err) {
    stop();
    impl_.reset(new Impl());
    impl_->pacer = pacer;
    AudioStreamBasicDescription f;
    std::memset(&f, 0, sizeof f);
    f.mSampleRate = platform::kOutputRate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked;
    f.mFramesPerPacket = 1;
    f.mChannelsPerFrame = 2;
    f.mBitsPerChannel = 16;
    f.mBytesPerFrame = 4;
    f.mBytesPerPacket = 4;
    // A null run loop: the queue calls back on its own thread.
    OSStatus st = AudioQueueNewOutput(&f, &Impl::refill, impl_.get(), nullptr, nullptr, 0, &impl_->q);
    for (int i = 0; st == noErr && i < Impl::kBuffers; ++i) {
        st = AudioQueueAllocateBuffer(impl_->q, Impl::kFrames * 4, &impl_->bufs[i]);
        if (st == noErr) {
            std::memset(impl_->bufs[i]->mAudioData, 0, Impl::kFrames * 4);
            impl_->bufs[i]->mAudioDataByteSize = Impl::kFrames * 4;
            st = AudioQueueEnqueueBuffer(impl_->q, impl_->bufs[i], 0, nullptr);
        }
    }
    if (st == noErr) st = AudioQueueStart(impl_->q, nullptr);
    if (st != noErr) {
        if (err) *err = "AudioQueue error " + std::to_string(static_cast<long>(st));
        stop();
        return false;
    }
    return true;
}

void CoreAudioOut::stop() {
    if (impl_ && impl_->q) {
        AudioQueueStop(impl_->q, true);
        AudioQueueDispose(impl_->q, true);
        impl_->q = nullptr;
    }
    impl_.reset();
}

}  // namespace ngb::hostaudio
