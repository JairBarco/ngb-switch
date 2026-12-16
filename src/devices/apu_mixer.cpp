// SPDX-License-Identifier: GPL-3.0-or-later
#include "apu_mixer.hpp"

#include <algorithm>
#include <cstring>

#include "adpcm_xbox.hpp"
#include "audio_mixer.hpp"

// No fused multiply-add: the mix must give the same bits on every host (golden checksums in tests).
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC optimize("fp-contract=off")
#endif

namespace ngb::dev {

namespace {
// NV_PAVS_VOICE_CFG_FMT fields (xemu apu_regs.h).
constexpr uint32_t kFmtSpbShift = 16, kFmtSpbMask = 0x1F, kFmtStereo = 1u << 27, kFmtSizeShift = 28,
                   kFmtContainerShift = 30;
enum : uint32_t { kSizeU8 = 0, kSizeS16 = 1, kSizeS24 = 2, kSizeS32 = 3 };
enum : uint32_t { kContB8 = 0, kContB16 = 1, kContAdpcm = 2, kContB32 = 3 };
constexpr uint32_t kContainerBytes[4] = {1, 2, 0, 4};
constexpr uint32_t kAdpcmBlockBytes = 36, kAdpcmSamples = 64, kPage = 4096, kMax3dVoices = 64;
}  // namespace

struct ApuMixer::Fetch {
    const ApuVoiceFrame* f = nullptr;
    unsigned channels = 1;
    uint32_t size = 0, container = 0, stride = 0;  // stride: bytes per sample frame (PCM) or per block (ADPCM)
    bool adpcm = false;
    uint32_t total = 0;  // sample frames available over all runs
};

uint32_t ApuMixer::rd32(uint32_t pa) const {
    const uint8_t* p = ram_.map(ram_.user, pa, 4);
    return p ? uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24 : 0;
}

uint32_t ApuMixer::data_pa(const ApuRun& r, uint32_t sge, uint32_t byte_off) const {
    if (r.stream) return r.base + byte_off;
    const uint32_t lin = r.base + byte_off;  // through the VP SGE table (xemu get_data_ptr)
    return rd32(sge + (lin / kPage) * 8) + lin % kPage;
}

int ApuMixer::attenuation_to_mb(uint32_t att12) {
    att12 &= 0xFFF;
    if (att12 == 0xFFF) return platform::kVolumeMinMb;
    return -static_cast<int>((att12 * 100 + 32) / 64);  // 1/64 dB -> 1/100 dB, rounded
}

float ApuMixer::slot_gain(uint32_t att12) { return platform::Mixer::mb_to_gain(attenuation_to_mb(att12)); }

void ApuMixer::slots(const ApuVoiceFrame& f, uint8_t bins[8], uint16_t att[8]) {
    const uint32_t vb = f.vbin, fm = f.fmt, a = f.vol[0], b = f.vol[1], c = f.vol[2];
    const unsigned shifts[6] = {0, 5, 10, 16, 21, 26};
    for (int i = 0; i < 6; ++i) bins[i] = static_cast<uint8_t>((vb >> shifts[i]) & 0x1F);
    bins[6] = static_cast<uint8_t>(fm & 0x1F);
    bins[7] = static_cast<uint8_t>((fm >> 5) & 0x1F);
    if (f.voice < kMax3dVoices)
        for (int i = 0; i < 4; ++i) bins[i] = f.hrtf_bins[i];  // 3D voices: HRTF submixes (xemu voice_process)
    att[0] = static_cast<uint16_t>((a >> 4) & 0xFFF);
    att[1] = static_cast<uint16_t>(a >> 20);
    att[2] = static_cast<uint16_t>((b >> 4) & 0xFFF);
    att[3] = static_cast<uint16_t>(b >> 20);
    att[4] = static_cast<uint16_t>((c >> 4) & 0xFFF);
    att[5] = static_cast<uint16_t>(c >> 20);
    att[6] = static_cast<uint16_t>((c & 0xF) << 8 | (b & 0xF) << 4 | (a & 0xF));
    att[7] = static_cast<uint16_t>(((c >> 16) & 0xF) << 8 | ((b >> 16) & 0xF) << 4 | ((a >> 16) & 0xF));
}

void ApuMixer::bin_weights(unsigned bin, float* l, float* r) {
    constexpr float kC = 0.70710678f;
    switch (bin) {
        case 0: case 4: case 6: case 8: *l = 1; *r = 0; return;
        case 1: case 5: case 7: case 9: *l = 0; *r = 1; return;
        case 2: *l = kC; *r = kC; return;
        default: *l = 0; *r = 0; return;  // 3 LFE, 10+ effect sends
    }
}

bool ApuMixer::sample(Fetch& c, uint32_t idx, float out[2]) {
    const ApuVoiceFrame& f = *c.f;
    unsigned ri = 0;
    while (ri < f.nruns && idx >= f.runs[ri].count) idx -= f.runs[ri++].count;
    if (ri >= f.nruns) return false;
    const ApuRun& r = f.runs[ri];
    const uint32_t pos = r.start + idx;
    if (c.adpcm) {
        AdpcmCache& k = adpcm_[f.voice % kMaxVoices];
        const uint32_t block = pos / kAdpcmSamples;
        if (k.block != block || k.base != r.base || k.stream != r.stream || k.channels != c.channels) {
            uint8_t raw[kAdpcmBlockBytes * 2];
            const uint32_t bytes = kAdpcmBlockBytes * c.channels;
            for (uint32_t w = 0; w < bytes; w += 4) {
                const uint32_t v = rd32(data_pa(r, f.sge, block * c.stride + w));
                raw[w] = uint8_t(v); raw[w + 1] = uint8_t(v >> 8); raw[w + 2] = uint8_t(v >> 16); raw[w + 3] = uint8_t(v >> 24);
            }
            platform::xadpcm_decode_block(raw, static_cast<int>(c.channels), k.pcm);
            k.block = block; k.base = r.base; k.stream = static_cast<uint8_t>(r.stream);
            k.channels = static_cast<uint8_t>(c.channels);
            ++adpcm_blocks_;
        }
        const uint32_t p = pos % kAdpcmSamples;
        out[0] = k.pcm[p * c.channels] / 32768.0f;
        out[1] = c.channels == 2 ? k.pcm[p * 2 + 1] / 32768.0f : out[0];
        return true;
    }
    for (unsigned ch = 0; ch < c.channels; ++ch) {
        const uint32_t pa = data_pa(r, f.sge, pos * c.stride + ch * c.container);
        const uint8_t* p = ram_.map(ram_.user, pa, c.container);
        float v = 0.0f;
        if (p) {
            switch (c.size) {
                case kSizeU8: v = (int(p[0]) - 128) / 128.0f; break;
                case kSizeS16: v = int16_t(uint16_t(p[0] | p[1] << 8)) / 32768.0f; break;
                case kSizeS24: {
                    const uint32_t u = uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16;
                    v = static_cast<int32_t>(u << 8) / 2147483648.0f;  // sign-extend the low 24 bits
                    break;
                }
                default: {
                    const uint32_t u = uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
                    v = static_cast<int32_t>(u) / 2147483648.0f;
                    break;
                }
            }
        }
        out[ch] = v;
    }
    if (c.channels == 1) out[1] = out[0];
    return true;
}

namespace {
inline float pcm_at(const uint8_t* p, uint32_t size) {
    switch (size) {
        case 0: return (int(p[0]) - 128) / 128.0f;
        case 1: return int16_t(uint16_t(p[0] | p[1] << 8)) / 32768.0f;
        case 2: return static_cast<int32_t>((uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16) << 8) / 2147483648.0f;
        default:
            return static_cast<int32_t>(uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24) /
                   2147483648.0f;
    }
}
}  // namespace

uint32_t ApuMixer::fill(Fetch& c, float* L, float* R) {
    const ApuVoiceFrame& f = *c.f;
    uint32_t out = 0, before = 0;  // before: samples in the runs ahead of this one
    for (unsigned ri = 0; ri < f.nruns; before += f.runs[ri].count, ++ri) {
        const ApuRun& r = f.runs[ri];
        uint32_t i = 0;
        if (c.adpcm) {
            while (i < r.count) {
                // One decoded block (cached per voice), copied out sample by sample.
                float s[2];
                const uint32_t pos = r.start + i;
                const uint32_t in_block = std::min<uint32_t>(r.count - i, kAdpcmSamples - pos % kAdpcmSamples);
                if (!sample(c, before + i, s)) return out;  // decodes (or finds) the block
                const AdpcmCache& k = adpcm_[f.voice % kMaxVoices];
                const uint32_t p0 = pos % kAdpcmSamples;
                for (uint32_t j = 0; j < in_block; ++j) {
                    L[out] = k.pcm[(p0 + j) * c.channels] / 32768.0f;
                    R[out] = c.channels == 2 ? k.pcm[(p0 + j) * 2 + 1] / 32768.0f : L[out];
                    ++out;
                }
                i += in_block;
            }
            continue;
        }
        while (i < r.count) {
            const uint32_t off = (r.start + i) * c.stride;
            const uint32_t lin = r.base + off;
            uint32_t pa, avail;
            if (r.stream) {
                pa = lin;
                avail = (r.count - i) * c.stride;
            } else {
                pa = rd32(f.sge + (lin / kPage) * 8) + lin % kPage;
                avail = kPage - lin % kPage;
            }
            const uint32_t k = std::min(r.count - i, avail / c.stride);
            if (k == 0) {  // a sample frame straddles a page: the slow path
                float s[2] = {0, 0};
                sample(c, before + i, s);
                L[out] = s[0]; R[out] = s[1]; ++out; ++i;
                continue;
            }
            const uint8_t* p = ram_.map(ram_.user, pa, k * c.stride);
            if (!p) {
                for (uint32_t j = 0; j < k; ++j) { L[out] = R[out] = 0; ++out; }
            } else if (c.channels == 1) {
                for (uint32_t j = 0; j < k; ++j, p += c.stride) { L[out] = R[out] = pcm_at(p, c.size); ++out; }
            } else {
                for (uint32_t j = 0; j < k; ++j, p += c.stride) {
                    L[out] = pcm_at(p, c.size);
                    R[out] = pcm_at(p + c.container, c.size);
                    ++out;
                }
            }
            i += k;
        }
    }
    return out;
}

bool ApuMixer::mix_voice(const ApuVoiceFrame& f, float* acc) {
    if (!ram_ || f.nruns == 0) return false;
    Fetch c;
    c.f = &f;
    c.channels = (f.fmt & kFmtStereo) ? 2 : 1;
    const uint32_t container = f.fmt >> kFmtContainerShift, spb = 1 + ((f.fmt >> kFmtSpbShift) & kFmtSpbMask);
    c.adpcm = container == kContAdpcm;
    c.size = (f.fmt >> kFmtSizeShift) & 3;
    c.container = kContainerBytes[container];
    if (c.adpcm) {
        c.stride = kAdpcmBlockBytes * std::max(spb, c.channels);  // xemu: 36 * samples-per-block
    } else {
        if ((c.size == kSizeS16 && c.container < 2) || (c.size >= kSizeS24 && c.container < 4)) {
            ++unsupported_;
            return false;
        }
        c.stride = c.container * std::max(spb, c.channels);
    }
    for (unsigned i = 0; i < f.nruns; ++i) c.total += f.runs[i].count;

    // Gains: per output side, per source channel.
    uint8_t bins[8];
    uint16_t att[8];
    slots(f, bins, att);
    float g[2][2] = {{0, 0}, {0, 0}};  // g[side][channel]
    float loudest = 0;
    for (int b = 0; b < 8; ++b) {
        const float gain = slot_gain(att[b]);
        if (gain <= 0) continue;
        loudest = std::max(loudest, gain);
        float wl, wr;
        bin_weights(bins[b], &wl, &wr);
        g[0][b % c.channels] += gain * wl;
        g[1][b % c.channels] += gain * wr;
    }
    if (loudest <= 0) return true;  // silent: nothing to fetch
    if (g[0][0] + g[0][1] + g[1][0] + g[1][1] <= 0) {
        // Only effect-send bins: play at the loudest slot's gain on both sides (xemu VP-monitor rule).
        g[0][0] = g[1][c.channels - 1] = loudest;
        if (c.channels == 1) g[0][0] = g[1][0] = loudest;
    }
    if (c.channels == 1) {  // a mono voice feeds both sides from channel 0
        g[0][0] += g[0][1]; g[1][0] += g[1][1];
        g[0][1] = g[1][1] = 0;
    }

    if (c.total <= kMaxFill) {
        // Fast path: decode every source sample of the frame once, page by page, then interpolate.
        const uint32_t got = fill(c, fill_l_, fill_r_);
        for (unsigned k = 0; k < kFrame; ++k) {
            const uint64_t pos = uint64_t(f.frac) + uint64_t(k) * f.step;
            uint32_t i = static_cast<uint32_t>(pos >> 16);
            float t = static_cast<float>(pos & 0xFFFF) / 65536.0f;
            if (i >= got) {
                if (f.ended || got == 0) break;  // the voice ended in this frame: the rest is silence
                i = got - 1;                     // past the reported samples: hold the last one
                t = 0;
            }
            const uint32_t j = i + 1 < got ? i + 1 : i;
            const float a = fill_l_[i] + (fill_l_[j] - fill_l_[i]) * t;
            const float b = fill_r_[i] + (fill_r_[j] - fill_r_[i]) * t;
            acc[2 * k] += g[0][0] * a + g[0][1] * b;
            acc[2 * k + 1] += g[1][0] * a + g[1][1] * b;
        }
        return true;
    }
    // Very high pitch: fetch only the samples the output points at.
    float prev[2] = {0, 0}, s0[2], s1[2];
    uint32_t have = ~0u;
    for (unsigned k = 0; k < kFrame; ++k) {
        const uint64_t pos = uint64_t(f.frac) + uint64_t(k) * f.step;
        const uint32_t i = static_cast<uint32_t>(pos >> 16);
        const float t = static_cast<float>(pos & 0xFFFF) / 65536.0f;
        if (i >= c.total) {
            if (f.ended) break;
            s0[0] = prev[0]; s0[1] = prev[1];
            s1[0] = s0[0]; s1[1] = s0[1];
        } else {
            if (have != i) {
                if (!sample(c, i, s0)) { s0[0] = prev[0]; s0[1] = prev[1]; }
                if (i + 1 >= c.total || !sample(c, i + 1, s1)) { s1[0] = s0[0]; s1[1] = s0[1]; }
                have = i;
            }
            prev[0] = s1[0]; prev[1] = s1[1];
        }
        const float a = s0[0] + (s1[0] - s0[0]) * t, b = s0[1] + (s1[1] - s0[1]) * t;
        acc[2 * k] += g[0][0] * a + g[0][1] * b;
        acc[2 * k + 1] += g[1][0] * a + g[1][1] * b;
    }
    return true;
}

}  // namespace ngb::dev
