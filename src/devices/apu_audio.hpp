// SPDX-License-Identifier: GPL-3.0-or-later
// APU audio output (ADR 0027): the ApuVoiceTap the voice processor reports to (guest thread, producer) and the audio
// thread that mixes those records (ApuMixer) into 48 kHz stereo s16 for an AudioSink (consumer).
//
// Guest thread -> audio thread: a lock-free single-producer/single-consumer ring of fixed-size slots. One VP frame is
// a header slot (voice count, guest time) and one slot per voice; the producer fills them past the published head and
// publishes the whole frame at frame_end with one release store, so the consumer only ever sees whole frames. A frame
// that does not fit is dropped (counted): the guest never waits for audio.
// Audio thread: wakes every 1 ms when idle, mixes every published frame (32 samples), hands the sink blocks of
// block_frames (default 240 = 5 ms), calls the sink's service() (device refill) each loop. A RingSink paces it to the
// device; a WavSink or NullSink lets it run as fast as frames arrive (tests, the harness recording).
// Guest RAM is read on the audio thread, a little after the guest frame: a title that rewrites a stream packet within
// that lag would be heard with the new data (ADR 0027, consequences).
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include "apu_ab.hpp"
#include "apu_mixer.hpp"
#include "apu_voice_tap.hpp"
#include "audio_sink.hpp"

namespace ngb::dev {

class ApuAudio final : public ApuVoiceTap {
public:
    struct Options {
        size_t ring_slots = 8192;        // power of two; ~ 0.8 s of 10 voices
        unsigned block_frames = 240;     // 5 ms at 48 kHz
        std::function<void()> on_thread_start;  // pin / prioritise the audio thread (Switch: core and priority)
        unsigned timeline_seconds = 4096;       // per-guest-second counters kept (0: none)
        // Mix on the producer (the guest thread) at frame_end and start no thread: the mixer then reads guest RAM at a
        // fixed guest point, so a capture (--audio-wav) is a function of the guest alone (host harness A/B and
        // equality runs). Off by default: the live path keeps the mix off the guest thread.
        bool synchronous = false;
        // A/B (apu_ab.hpp; all default off): the scalar mixer kernels, front mixbins only.
        bool scalar_mixer = false;
        bool front_bins_only = false;
        platform::Interp interp = platform::Interp::Linear;  // NGB_APU_SRC: the voice pitch interpolation kernel
        bool reverb = false;  // NGB_APU_REVERB / Settings "Room reverb" (ADR 0047): the I3DL2 send through I3dl2Reverb
        void apply(const ApuAbFlags& f) {
            scalar_mixer = f.scalar;
            front_bins_only = f.bins_front;
            interp = f.src;
            reverb = f.reverb;
        }
    };

    explicit ApuAudio(platform::AudioSink* sink) : ApuAudio(sink, Options()) {}
    ApuAudio(platform::AudioSink* sink, Options o);
    ~ApuAudio() override;
    ApuAudio(const ApuAudio&) = delete;
    ApuAudio& operator=(const ApuAudio&) = delete;

    bool start();  // starts the audio thread
    void stop();   // drains what is published, flushes the last partial block, closes nothing (the owner does)

    // ApuVoiceTap (guest thread).
    void attach(RamView ram) override;
    void frame_begin(int64_t guest_ns) override;
    void voice(const ApuVoiceFrame& f) override;
    void frame_end() override;
    unsigned lookahead() const override { return lookahead_; }

    // Consumer step (the audio thread's loop body; tests call it directly without start()). Mixes every published
    // frame; returns the 32-sample frames mixed.
    size_t drain();
    // Room reverb on or off while playing (any thread; the audio thread applies it before its next frame).
    void set_reverb(bool on) { reverb_req_.store(on ? 1 : 0, std::memory_order_release); }
    void flush();  // hands a partial block to the sink

    struct Stats {
        uint64_t frames_in = 0, frames_dropped = 0;   // VP frames published / dropped (ring full)
        uint64_t frames_mixed = 0, voice_records = 0;
        uint64_t out_frames = 0, nonsilent_frames = 0;  // output sample frames; frames with a nonzero sample
        uint64_t blocks = 0, mix_ns = 0, max_block_ns = 0;  // mixing time of whole blocks (not the sink)
        uint64_t max_voices = 0;
        // Mixer counters (audio thread): voices heard only through effect bins, ADPCM blocks rewritten in place,
        // unsupported formats; clipped_samples: samples clamped to 16 bits in the s16 conversion (L and R each),
        // clipped_blocks: 32-sample frames with at least one.
        uint64_t effect_only = 0, adpcm_rewrites = 0, unsupported = 0, clipped_samples = 0, clipped_blocks = 0;
        // Discontinuities (ApuMixer): voice gain steps over 1 dB between frames, starts and stops at a high level.
        uint64_t gain_steps = 0, hard_starts = 0, hard_stops = 0;
    };
    Stats stats() const;
    // Per guest second (from the VP frames' clock): output frames and non-silent frames. Read after stop().
    struct Second { uint32_t frames = 0, nonsilent = 0; };
    const std::vector<Second>& timeline() const { return timeline_; }
    const ApuMixer& mixer() const { return *mixer_; }

private:
    struct Slot {
        uint32_t header = 0;  // 1: frame header (count = voices that follow)
        uint32_t count = 0;
        int64_t guest_ns = -1;
        ApuVoiceFrame f;
    };
    void run();
    void emit(const float* acc, int64_t guest_ns);

    platform::AudioSink* sink_;
    Options opt_;
    std::vector<Slot> ring_;
    size_t mask_;
    std::atomic<uint64_t> head_{0}, tail_{0};
    // Producer-only state.
    uint64_t w_ = 0;
    uint32_t pending_ = 0;
    bool overflow_ = false, in_frame_ = false;
    // RAM view published once by attach().
    RamView ram_;
    std::atomic<bool> ram_ready_{false};
    // Consumer-only state.
    std::unique_ptr<ApuMixer> mixer_;
    unsigned lookahead_ = 0;  // the mixer kernel's extra look-ahead (NGB_APU_SRC), read by the VP on the guest thread
    std::vector<int16_t> block_;
    size_t block_fill_ = 0;
    uint64_t block_ns_ = 0;
    std::vector<Second> timeline_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<int> reverb_req_{-1};  // set_reverb: -1 none pending
    std::atomic<uint64_t> frames_in_{0}, frames_dropped_{0}, frames_mixed_{0}, voice_records_{0}, out_frames_{0},
        nonsilent_{0}, blocks_{0}, mix_ns_{0}, max_block_ns_{0}, max_voices_{0}, effect_only_{0}, adpcm_rewrites_{0},
        unsupported_{0}, clipped_samples_{0}, clipped_blocks_{0}, gain_steps_{0}, hard_starts_{0}, hard_stops_{0};
};

}  // namespace ngb::dev
