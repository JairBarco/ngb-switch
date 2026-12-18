// SPDX-License-Identifier: GPL-3.0-or-later
// macOS host harness audio output (ADR 0027): an AudioToolbox AudioQueue (48 kHz stereo s16, three 1024-frame
// buffers) that reads the platform AudioRing the audio thread fills through an AudioPacer (ADR 0039). Host harness only.
#pragma once
#include <memory>
#include <string>

#include "audio_pacer.hpp"

namespace ngb::hostaudio {

class CoreAudioOut {
public:
    CoreAudioOut();
    ~CoreAudioOut();
    bool start(platform::AudioPacer* pacer, std::string* err);
    void stop();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ngb::hostaudio
