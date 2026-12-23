// SPDX-License-Identifier: GPL-3.0-or-later
// APU voice mixer (ADR 0027): turns the voice processor's per-frame voice records (apu_voice_tap.hpp) into one
// 32-sample stereo frame at 48 kHz. Runs on the audio thread; reads guest RAM read-only.
//
// Per voice and frame:
//  - fetch: PCM (8-bit unsigned, 16/24/32-bit signed in 8/16/32-bit containers) or Xbox ADPCM, from a buffer (linear
//    address BA + offset through the VP scatter-gather table at NV_PAPU_VPSGEADDR, one 8-byte entry per 4 KiB page whose
//    first word is the page's physical address) or a stream segment (physical address). Facts from xemu
//    hw/xbox/mcpx/apu/vp/vp.c voice_get_samples and get_data_ptr, apu_regs.h (read 2026-12-16 for facts only,
//    LGPL-2.1+; no code copied). ADPCM blocks: 36 bytes per channel, decoded by platform::xadpcm_decode_block (public
//    IMA description, adpcm_xbox.hpp); a VP sample offset addresses 64 samples per block, the block's header sample
//    first (xemu ADPCM_SAMPLES_PER_BLOCK = 64, marked FIXME there; unverified, OPEN_QUESTIONS AUD-2).
//  - pitch: source samples per output sample = 2^(pitch / 4096) (the VP's own position advance), linear
//    interpolation between neighbouring source samples (16.16 phase carried by the VP, so the mix follows the play
//    cursor the title polls exactly). NGB_APU_SRC (default off) swaps in a cubic or 24-tap windowed-sinc kernel
//    (audio_interp.hpp, set_interp).
//  - volume: eight (mixbin, attenuation) slots per voice; an attenuation is 12 bits in 1/64 dB (0xFFF = silent, xemu
//    attenuate()), converted to millibels (hundredths of a dB, the DirectSound unit, PC-2) and to a gain with
//    platform::Mixer::mb_to_gain. Slot b plays channel b % channels.
//  - mixbins to stereo (no GP/EP DSP, ADR 0027): bins 0/1 front L/R, 2 centre (both at -3 dB), 3 LFE (dropped),
//    4/5 rear L/R, 6/7 and 8/9 crosstalk L/R pairs; other bins are effect sends and are dropped. A voice audible only
//    on dropped bins plays at its loudest slot's gain on both sides (xemu's VP-monitor rule), so nothing routed only
//    through the effects DSP goes silent. Bin numbering per the XDK DirectSound DSMIXBIN order: unverified.
// Envelopes, filters, HRTF and submix headroom are not applied (ADR 0027). Room reverb (ADR 0047, default off): with
// set_reverb(true) the I3DL2 send (bin 10) feeds I3dl2Reverb (apu_reverb.hpp) instead of being dropped, and a voice heard
// only through that send is no longer played dry by the monitor rule.
#pragma once
#include <cstddef>
#include <cstdint>

#include "apu_voice_tap.hpp"
#include "apu_reverb.hpp"
#include "audio_interp.hpp"

namespace ngb::dev {

class ApuMixer {
public:
    static constexpr unsigned kFrame = 32;  // output samples per VP frame
    static constexpr unsigned kMaxVoices = 256;

    void set_ram(RamView ram) { ram_ = ram; }
    // Adds one voice's frame into acc (kFrame interleaved stereo floats, full scale 1.0). Returns false when nothing
    // could be read (no RAM, unsupported format).
    ApuMixer() { for (float& g : gain_cache_) g = -1.0f; }
    ApuMixer(const ApuMixer&) = delete;
    ApuMixer& operator=(const ApuMixer&) = delete;
    bool mix_voice(const ApuVoiceFrame& f, float* acc);

    // 12-bit attenuation (1/64 dB) -> millibels (<= 0); 0xFFF -> platform::kVolumeMinMb (silent).
    static int attenuation_to_mb(uint32_t att12);
    static float slot_gain(uint32_t att12);
    // The eight (bin, attenuation) slots of a record.
    // hrtf = false: a 3D voice keeps its own mixbins for slots 0-3 (NGB_APU_ISO=nohrtf).
    static void slots(const ApuVoiceFrame& f, uint8_t bins[8], uint16_t att[8], bool hrtf = true);
    // Stereo weights of a mixbin (see the header comment).
    static void bin_weights(unsigned bin, float* l, float* r);

    // A/B (apu_ab.hpp, default off): only mixbins 0-2 weigh in, scaled so the loudest side keeps the loudest slot's gain.
    void set_front_bins_only(bool on) { front_only_ = on; }
    // Isolation switches (NGB_APU_ISO, apu_ab.hpp; default off): nohrtf routes 3D voices by their own mixbins; flat
    // plays every audible voice at kFlatGain on both sides.
    static constexpr float kFlatGain = 0.25f;  // -12 dB
    void set_iso(bool nohrtf, bool flat) { iso_nohrtf_ = nohrtf; iso_flat_ = flat; }

    // Room reverb (ADR 0047; NGB_APU_REVERB / the Settings toggle, default off). Off: the mix is bit for bit the one
    // before it. Audio thread only (ApuAudio applies a live change between frames).
    static constexpr unsigned kI3dl2Bin = 10;
    void set_reverb(bool on) {
        if (on && !reverb_on_) {
            reverb_.reset_state();
            for (float& v : send_) v = 0.0f;
        }
        reverb_on_ = on;
    }
    bool reverb() const { return reverb_on_; }
    void set_reverb_params(const I3dl2Params& p) { reverb_.set(p); }
    const I3dl2Params& reverb_params() const { return reverb_.params(); }
    // Takes a reverb prepared on another thread (ApuAudio, per-scene parameters) and leaves the old one in `r`: no
    // allocation and no impulse-response measurement on the audio thread. The new one starts silent (the old tail ends).
    void swap_reverb(I3dl2Reverb& r) { std::swap(reverb_, r); }
    // After a frame's voices: the frame's send through the reverb, added to acc (kFrame interleaved stereo floats).
    void apply_reverb(float* acc) {
        if (!reverb_on_) return;
        reverb_.process(send_, acc, kFrame);
        for (float& v : send_) v = 0.0f;
    }
    uint64_t reverb_sends() const { return reverb_sends_; }  // voice frames that fed the reverb
    // A/B NGB_APU_SRC (apu_ab.hpp, default linear): the pitch interpolation kernel (audio_interp.hpp). A longer kernel
    // reads samples before the frame (kept per voice from its previous record, while the voice plays on without a gap)
    // and lookahead() extra samples after it (the VP adds them to each record). Linear is the shipped path, bit for bit.
    void set_interp(platform::Interp m) { kern_ = platform::InterpKernel::get(m); }
    unsigned lookahead() const { return kern_ ? kern_->after() - 1 : 0; }
    // One per VP frame, before its voices (ApuAudio::drain): a voice's history is used only by the very next frame.
    void begin_frame() { ++frame_seq_; }
    // After the frame's voices: counts the voices that stopped at a high level since the previous frame (hard_stops).
    // With set_declick, a voice that stopped at a high level decays to zero over this frame in acc (kFrame interleaved
    // stereo floats) instead of cutting; acc may be null (counters only).
    void end_frame(float* acc = nullptr);
    // NGB_APU_DECLICK (apu_ab.hpp, default off): a voice's gains move to a new value over kRampFrames frames (linear, per
    // sample) instead of stepping at the frame edge; a voice that starts above kHardLevel fades in over its first frame;
    // one that stops above it decays over the next frame. Off: the mix is the shipped one, bit for bit.
    static constexpr unsigned kRampFrames = 4;  // 4 x 32 samples = 2.67 ms
    void set_declick(bool on) { declick_ = on; }
    uint64_t declicks() const { return declicks_; }  // frames a ramp, fade-in or decay was applied to
    // Discontinuity counters (always on; they do not change the output): gain changes of more than 1 dB between two
    // frames of a voice, voice starts and stops with an output sample above kHardLevel.
    static constexpr float kHardLevel = 0.03f;  // about -30 dBFS
    uint64_t gain_steps() const { return gain_steps_; }
    uint64_t hard_starts() const { return hard_starts_; }
    uint64_t hard_stops() const { return hard_stops_; }
    uint64_t effect_only() const { return effect_only_; }  // voices heard only through effect-send bins (monitor rule)
    uint64_t unsupported() const { return unsupported_; }
    uint64_t adpcm_blocks() const { return adpcm_blocks_; }    // blocks decoded
    uint64_t adpcm_hits() const { return adpcm_hits_; }        // block fetches served from the per-voice cache
    uint64_t adpcm_rewrites() const { return adpcm_rewrites_; }  // cached block found rewritten in place (re-decoded)

    // SIMD (AArch64 NEON) kernels: resample + volume + accumulate, s16 to float, clamp + stereo interleave. The scalar
    // kernels are the reference; the NEON ones give the same bits (same operations, same order, no fused multiply-add).
    // simd_available() is false on other hosts; set_simd(true) is then ignored. Default: on where available.
    static bool simd_available();
    void set_simd(bool on) { simd_ = on && simd_available(); }
    bool simd() const { return simd_; }
    // acc (kFrame interleaved stereo floats, full scale 1.0) -> 16-bit stereo, round to nearest even; returns the number
    // of output sample frames with a non-zero sample.
    // clipped (optional): adds the number of samples (L and R each) that fell outside the 16-bit range and were clamped.
    static uint32_t emit_block(const float* acc, int16_t* out, bool simd, uint32_t* clipped = nullptr);

private:
    struct Fetch;  // per-call source cursor (apu_mixer.cpp)
    uint32_t rd32(uint32_t pa) const;
    uint32_t data_pa(const ApuRun& r, uint32_t sge, uint32_t byte_off) const;
    bool sample(Fetch& c, uint32_t idx, float out[2]);
    uint32_t fill(Fetch& c, float* l, float* r);  // all source samples of a record, in play order; returns the count
    int prepare(const ApuVoiceFrame& f, Fetch& c, float g[2][2]);  // format and gains: -1 unsupported, 0 silent, 1 ok
    float gs_[2] = {0, 0};  // prepare(): the I3DL2 send's gain per source channel (reverb on only)
    void render(const ApuVoiceFrame& f, Fetch& c, const float g[2][2], float* acc);  // fetch, resample, add with g

    // Decoded block per voice. Kept valid by content: the raw block bytes are re-read once per mix_voice call (one
    // mapped copy of 36 or 72 bytes) and compared with the bytes that were decoded, so a title that rewrites the block
    // in place (streaming ring buffers) gets it re-decoded; an unchanged block costs a compare, not a decode.
    struct AdpcmCache {
        uint32_t base = 0, block = ~0u, epoch = 0;
        uint8_t stream = 0xFF, channels = 0;
        uint8_t raw[72] = {};
        int16_t pcm[65 * 2] = {};
    };

    static constexpr uint32_t kMaxFill = 2048;  // up to 64x pitch takes the fill path
    static constexpr uint32_t kHist = platform::InterpKernel::kMaxBefore, kPad = platform::InterpKernel::kMaxAfter + 1;
    RamView ram_;
    // Source samples of a record at [0, got); [-kHist, 0) holds the voice's previous samples (kernel history) and the
    // samples past `got` are padding for the kernel's look-ahead.
    float buf_l_[kHist + kMaxFill + kPad] = {}, buf_r_[kHist + kMaxFill + kPad] = {};
    float* const fill_l_ = buf_l_ + kHist;
    float* const fill_r_ = buf_r_ + kHist;
    void accumulate(const ApuVoiceFrame& f, const float g[2][2], uint32_t got, float* acc) const;
    void accumulate_kernel(const ApuVoiceFrame& f, const float g[2][2], uint32_t got, float* acc) const;
    struct History {  // the last kHist source samples a voice consumed (NGB_APU_SRC kernels)
        float l[kHist] = {}, r[kHist] = {};
        uint64_t seq = 0;  // frame_seq_ of the record they came from (0: none)
        uint32_t fmt = 0;
    };
    const platform::InterpKernel* kern_ = nullptr;
    History hist_[kMaxVoices];
    uint64_t frame_seq_ = 0;
    struct VoiceTrack {  // per voice, its previous frame (discontinuity counters)
        uint64_t seq = 0;  // frame_seq_ of its last record (0: none)
        float g[2][2] = {};
        float last[2] = {};  // its last output sample
        float cur[2][2] = {};  // set_declick: the gains reached at the end of its last frame
        unsigned ramp_left = 0;  // set_declick: frames left of the ramp from cur to g
    };
    VoiceTrack track_[kMaxVoices];
    uint64_t gain_steps_ = 0, hard_starts_ = 0, hard_stops_ = 0, declicks_ = 0;
    bool declick_ = false;
    AdpcmCache adpcm_[kMaxVoices];
    bool front_only_ = false;
    bool iso_nohrtf_ = false, iso_flat_ = false;
    bool reverb_on_ = false;
    I3dl2Reverb reverb_;
    float send_[kFrame] = {};
    uint64_t reverb_sends_ = 0;
    uint64_t effect_only_ = 0;
    uint64_t unsupported_ = 0, adpcm_blocks_ = 0, adpcm_hits_ = 0, adpcm_rewrites_ = 0;
    uint32_t epoch_ = 0;  // one per mix_voice call: a cached block is verified once per call
    bool simd_ = simd_available();
    float gain_cache_[4096];  // slot_gain by 12-bit attenuation, filled on demand (negative: not yet)
    float gain_of(uint32_t att12);
};

}  // namespace ngb::dev
