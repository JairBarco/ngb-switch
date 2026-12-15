// SPDX-License-Identifier: GPL-3.0-or-later
// Software mixer with a DirectSound-style buffer model (create buffer, play/stop/loop, volume, pan, frequency,
// play cursor) feeding the 48 kHz stereo output ring. The game-facing DirectSound shim (a later task) calls this
// interface; units follow the public DirectSound documentation: volume and pan in hundredths of a decibel
// (DSBVOLUME_MIN = -10000), frequency in Hz (https://learn.microsoft.com/en-us/previous-versions/windows/desktop/ee418073(v=vs.85)
// IDirectSoundBuffer8::SetVolume / SetPan / SetFrequency; Xbox DirectSound using the same units is UNVERIFIED).
// Buffers are decoded to s16 when created (Xbox has 64 MB, a game's sound buffers are small); streaming decode is
// a later optimisation. Not thread safe: the caller serialises control calls with mix() (one audio mutex or a
// command queue; the Switch backend uses a mutex held for the duration of mix()).
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "audio_resample.hpp"
#include "audio_ring.hpp"

namespace ngb::platform {

using VoiceId = int;  // 0 is invalid

enum class BufferFormat { Pcm16, XboxAdpcm };

struct BufferDesc {
    BufferFormat format = BufferFormat::Pcm16;
    int channels = 1;           // 1 or 2
    uint32_t sample_rate = 48000;
    const uint8_t* data = nullptr;  // Pcm16: little-endian s16 interleaved
    size_t bytes = 0;
};

constexpr int kVolumeMinMb = -10000;
constexpr uint32_t kFreqMin = 100, kFreqMax = 200000;

class Mixer {
public:
    explicit Mixer(size_t max_buffers = 256);
    ~Mixer();

    VoiceId create(const BufferDesc& d);  // 0 on failure (bad format, empty, table full)
    bool destroy(VoiceId id);
    bool play(VoiceId id, bool loop);
    bool stop(VoiceId id);                 // keeps position (DirectSound Stop)
    bool set_position(VoiceId id, size_t frame);
    bool set_loop_region(VoiceId id, size_t start_frame, size_t length_frames);  // (0,0) = whole buffer
    bool set_volume(VoiceId id, int millibels);
    bool set_pan(VoiceId id, int millibels);          // -10000 (full left) .. 10000 (full right)
    bool set_frequency(VoiceId id, uint32_t hz);      // 0 = native rate

    struct Status { bool valid = false, playing = false, looping = false; size_t position = 0, length = 0; };
    Status status(VoiceId id) const;
    size_t active_voices() const;

    // Mixes `frames` stereo frames into out (always fully written; silence when nothing plays).
    void mix(int16_t* out, size_t frames);

    // Pause/resume gate with a short fade (applet focus loss etc.).
    GainRamp& gate() { return gate_; }

    static float mb_to_gain(int millibels);

private:
    struct Voice;
    Voice* find(VoiceId id);
    const Voice* find(VoiceId id) const;
    void render(Voice& v, float* acc, size_t frames);

    std::vector<std::unique_ptr<Voice>> voices_;
    GainRamp gate_;
};

// Glue between mixer and ring: tops the ring up to a target fill (about 50 ms, per nfsmw-nx's pump notes in
// PLATFORM_LAYER.md) from the audio thread; the device feeder reads the ring with AudioRing::read.
class AudioPump {
public:
    AudioPump(Mixer& m, AudioRing& r, size_t target_fill_frames = 2400) : m_(m), r_(r), target_(target_fill_frames) {}
    size_t pump();  // returns frames mixed this call
    uint64_t total_frames() const { return total_; }
private:
    Mixer& m_;
    AudioRing& r_;
    size_t target_;
    uint64_t total_ = 0;
};

}  // namespace ngb::platform
