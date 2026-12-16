// SPDX-License-Identifier: GPL-3.0-or-later
// macOS host harness audio output (ADR 0027): an AudioToolbox AudioQueue (48 kHz stereo s16, three 1024-frame
// buffers, the audout layout) that drains the platform AudioRing the audio thread fills. Host harness only.
#pragma once
#include <memory>
#include <string>

#include "audio_ring.hpp"

namespace ngb::hostaudio {

class CoreAudioOut {
public:
    CoreAudioOut();
    ~CoreAudioOut();
    bool start(platform::AudioRing* ring, std::string* err);
    void stop();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ngb::hostaudio
