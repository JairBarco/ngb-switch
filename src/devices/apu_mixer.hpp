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
//    cursor the title polls exactly).
//  - volume: eight (mixbin, attenuation) slots per voice; an attenuation is 12 bits in 1/64 dB (0xFFF = silent, xemu
//    attenuate()), converted to millibels (hundredths of a dB, the DirectSound unit, PC-2) and to a gain with
//    platform::Mixer::mb_to_gain. Slot b plays channel b % channels.
//  - mixbins to stereo (no GP/EP DSP, ADR 0027): bins 0/1 front L/R, 2 centre (both at -3 dB), 3 LFE (dropped),
//    4/5 rear L/R, 6/7 and 8/9 crosstalk L/R pairs; other bins are effect sends and are dropped. A voice audible only
//    on dropped bins plays at its loudest slot's gain on both sides (xemu's VP-monitor rule), so nothing routed only
//    through the effects DSP goes silent. Bin numbering per the XDK DirectSound DSMIXBIN order: unverified.
// Envelopes, filters, HRTF and submix headroom are not applied (ADR 0027).
#pragma once
#include <cstddef>
#include <cstdint>

#include "apu_voice_tap.hpp"

namespace ngb::dev {

class ApuMixer {
public:
    static constexpr unsigned kFrame = 32;  // output samples per VP frame
    static constexpr unsigned kMaxVoices = 256;

    void set_ram(RamView ram) { ram_ = ram; }
    // Adds one voice's frame into acc (kFrame interleaved stereo floats, full scale 1.0). Returns false when nothing
    // could be read (no RAM, unsupported format).
    ApuMixer() { for (float& g : gain_cache_) g = -1.0f; }
    bool mix_voice(const ApuVoiceFrame& f, float* acc);

    // 12-bit attenuation (1/64 dB) -> millibels (<= 0); 0xFFF -> platform::kVolumeMinMb (silent).
    static int attenuation_to_mb(uint32_t att12);
    static float slot_gain(uint32_t att12);
    // The eight (bin, attenuation) slots of a record.
    static void slots(const ApuVoiceFrame& f, uint8_t bins[8], uint16_t att[8]);
    // Stereo weights of a mixbin (see the header comment).
    static void bin_weights(unsigned bin, float* l, float* r);

    // A/B (apu_ab.hpp, default off): only mixbins 0-2 weigh in, scaled so the loudest side keeps the loudest slot's gain.
    void set_front_bins_only(bool on) { front_only_ = on; }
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
    RamView ram_;
    float fill_l_[kMaxFill], fill_r_[kMaxFill];
    void accumulate(const ApuVoiceFrame& f, const float g[2][2], uint32_t got, float* acc) const;
    AdpcmCache adpcm_[kMaxVoices];
    bool front_only_ = false;
    uint64_t effect_only_ = 0;
    uint64_t unsupported_ = 0, adpcm_blocks_ = 0, adpcm_hits_ = 0, adpcm_rewrites_ = 0;
    uint32_t epoch_ = 0;  // one per mix_voice call: a cached block is verified once per call
    bool simd_ = simd_available();
    float gain_cache_[4096];  // slot_gain by 12-bit attenuation, filled on demand (negative: not yet)
    float gain_of(uint32_t att12);
};

}  // namespace ngb::dev
