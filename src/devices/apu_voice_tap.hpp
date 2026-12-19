// SPDX-License-Identifier: GPL-3.0-or-later
// APU voice tap (ADR 0027): the voice processor (apu.cpp, guest thread) reports, once per 32-sample frame, what each
// active voice consumed (where its samples are, how many, at which pitch, with which volumes and mixbins), so that the
// audio thread (apu_audio.hpp) can fetch, decode, resample and mix them off the guest thread. A record is a few words
// copied from the voice structure the VP already reads; no sample data is touched on the guest thread.
// The callbacks run on the guest thread inside the APU service tick (not inside the MMIO fault handler): no locks, no
// allocation, no blocking.
#pragma once
#include <cstdint>

#include "nv2a.hpp"  // RamView

namespace ngb::dev {

// A contiguous run of source samples (in sample frames, all channels) inside one buffer or stream segment.
struct ApuRun {
    uint32_t base = 0;    // buffer voice: the voice's BA (linear address through the VP SGE table); stream: segment PA
    uint32_t start = 0;   // first sample frame
    uint32_t count = 0;   // sample frames
    uint32_t stream = 0;  // 1: base is a physical address (stream segment); 0: base goes through the SGE table
};

struct ApuVoiceFrame {
    static constexpr unsigned kMaxRuns = 3;
    uint16_t voice = 0;
    uint8_t nruns = 0;
    uint8_t ended = 0;     // the voice reached its end in this frame (samples after the last run are silence)
    uint8_t fade = 0;      // 1: fade in over this frame (a voice resumed after a feed hold), 2: fade out (it is held)
    uint8_t fresh = 0;     // first record since the voice was switched on (no earlier samples to interpolate from)
    uint16_t adv = 0;      // source samples the VP advanced this frame (the first `adv` of the runs; the rest look ahead)
    uint32_t fmt = 0;      // NV_PAVS_VOICE_CFG_FMT (format, stereo, container and sample size, V6/V7 bins)
    uint32_t vbin = 0;     // NV_PAVS_VOICE_CFG_VBIN (V0..V5 bins)
    uint32_t vol[3] = {};  // NV_PAVS_VOICE_TAR_VOLA..C (eight 12-bit attenuations, 1/64 dB steps)
    uint32_t sge = 0;      // NV_PAPU_VPSGEADDR at the time of the frame (buffer voices)
    uint32_t frac = 0;     // sub-sample position of the first output sample, 1/65536 sample
    uint32_t step = 0;     // source samples per output sample, 16.16
    uint8_t hrtf_bins[4] = {};  // 3D voices (voice < 64): bins of slots 0-3 (NV1BA0_PIO_SET_HRTF_SUBMIXES)
    // Source samples in play order: the samples the frame consumed plus one look-ahead sample for interpolation (plus
    // the tap's extra lookahead(), for a longer interpolation kernel).
    ApuRun runs[kMaxRuns];
};

class ApuVoiceTap {
public:
    virtual ~ApuVoiceTap() = default;
    virtual void attach(RamView ram) = 0;  // guest RAM for the sample fetches (once, when the APU gets RAM)
    virtual void frame_begin(int64_t guest_ns) = 0;  // guest clock at the frame (-1: no clock)
    virtual void voice(const ApuVoiceFrame& f) = 0;
    // Extra look-ahead samples per record beyond the one linear interpolation needs (0: the shipped records). Read by
    // the VP once per frame.
    virtual unsigned lookahead() const { return 0; }
    virtual void frame_end() = 0;
};

// Process-wide tap, as nv2a's method tap: installed before the boot, picked up by Apu::set_ram and every VP frame.
void set_apu_voice_tap(ApuVoiceTap* t);
ApuVoiceTap* apu_voice_tap();

}  // namespace ngb::dev
