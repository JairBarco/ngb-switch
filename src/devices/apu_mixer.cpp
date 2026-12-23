// SPDX-License-Identifier: GPL-3.0-or-later
#include "apu_mixer.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define NGB_APU_NEON 1
#endif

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

void ApuMixer::slots(const ApuVoiceFrame& f, uint8_t bins[8], uint16_t att[8], bool hrtf) {
    const uint32_t vb = f.vbin, fm = f.fmt, a = f.vol[0], b = f.vol[1], c = f.vol[2];
    const unsigned shifts[6] = {0, 5, 10, 16, 21, 26};
    for (int i = 0; i < 6; ++i) bins[i] = static_cast<uint8_t>((vb >> shifts[i]) & 0x1F);
    bins[6] = static_cast<uint8_t>(fm & 0x1F);
    bins[7] = static_cast<uint8_t>((fm >> 5) & 0x1F);
    if (hrtf && f.voice < kMax3dVoices)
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

// ---- kernels: scalar reference and NEON (same operations in the same order, so the same bits) ---------------------
namespace {
// n s16 sample frames (ch = 1 or 2, little-endian bytes) to float / 32768 (exact: a power of two) in L and R.
void s16_to_float_scalar(const uint8_t* p, unsigned ch, uint32_t n, float* L, float* R) {
    for (uint32_t j = 0; j < n; ++j) {
        L[j] = int16_t(uint16_t(p[2 * j * ch] | p[2 * j * ch + 1] << 8)) / 32768.0f;
        R[j] = ch == 2 ? int16_t(uint16_t(p[(2 * j + 1) * 2] | p[(2 * j + 1) * 2 + 1] << 8)) / 32768.0f : L[j];
    }
}
void s16_to_float(const uint8_t* p, unsigned ch, uint32_t n, float* L, float* R, bool simd) {
#ifdef NGB_APU_NEON
    if (simd) {
        uint32_t j = 0;
        const float32x4_t k = vdupq_n_f32(1.0f / 32768.0f);
        for (; j + 8 <= n; j += 8) {
            int16x8_t a, b;
            if (ch == 2) {
                const int16x8x2_t v = vld2q_s16(reinterpret_cast<const int16_t*>(p + j * 4));
                a = v.val[0]; b = v.val[1];
            } else {
                a = b = vld1q_s16(reinterpret_cast<const int16_t*>(p + j * 2));
            }
            vst1q_f32(L + j, vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(a))), k));
            vst1q_f32(L + j + 4, vmulq_f32(vcvtq_f32_s32(vmovl_high_s16(a)), k));
            vst1q_f32(R + j, vmulq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(b))), k));
            vst1q_f32(R + j + 4, vmulq_f32(vcvtq_f32_s32(vmovl_high_s16(b)), k));
        }
        s16_to_float_scalar(p + j * 2 * ch, ch, n - j, L + j, R + j);
        return;
    }
#else
    (void)simd;
#endif
    s16_to_float_scalar(p, ch, n, L, R);
}
}  // namespace

bool ApuMixer::simd_available() {
#ifdef NGB_APU_NEON
    return true;
#else
    return false;
#endif
}

uint32_t ApuMixer::emit_block(const float* acc, int16_t* out, bool simd, uint32_t* clipped) {
    uint32_t loud = 0, k = 0, clip = 0;
#ifdef NGB_APU_NEON
    if (simd) {
        const float32x4_t scale = vdupq_n_f32(32768.0f), lo = vdupq_n_f32(-32768.0f), hi = vdupq_n_f32(32767.0f);
        uint16x4_t cnt = vdup_n_u16(0);
        uint32x4_t clipv = vdupq_n_u32(0);
        for (; k + 4 <= kFrame; k += 4) {
            const float32x4x2_t v = vld2q_f32(acc + 2 * k);
            const float32x4_t sl = vmulq_f32(v.val[0], scale), sr = vmulq_f32(v.val[1], scale);
            const int32x4_t l = vcvtnq_s32_f32(vmaxq_f32(vminq_f32(sl, hi), lo));  // ties to even
            const int32x4_t r = vcvtnq_s32_f32(vmaxq_f32(vminq_f32(sr, hi), lo));
            clipv = vsubq_u32(clipv, vorrq_u32(vcgtq_f32(sl, hi), vcltq_f32(sl, lo)));  // all-ones lanes: -(-1) = +1
            clipv = vsubq_u32(clipv, vorrq_u32(vcgtq_f32(sr, hi), vcltq_f32(sr, lo)));
            int16x4x2_t o;
            o.val[0] = vmovn_s32(l);
            o.val[1] = vmovn_s32(r);
            vst2_s16(out + 2 * k, o);
            cnt = vadd_u16(cnt, vshr_n_u16(vtst_s16(vorr_s16(o.val[0], o.val[1]), vdup_n_s16(-1)), 15));
        }
        loud = vaddv_u16(cnt);
        clip = vaddvq_u32(clipv);
    }
#else
    (void)simd;
#endif
    for (; k < kFrame; ++k) {
        const float sl = acc[2 * k] * 32768.0f, sr = acc[2 * k + 1] * 32768.0f;
        clip += (sl > 32767.0f || sl < -32768.0f) + (sr > 32767.0f || sr < -32768.0f);
        const float l = std::clamp(sl, -32768.0f, 32767.0f);
        const float r = std::clamp(sr, -32768.0f, 32767.0f);
        out[2 * k] = static_cast<int16_t>(std::lrint(l));
        out[2 * k + 1] = static_cast<int16_t>(std::lrint(r));
        loud += (out[2 * k] | out[2 * k + 1]) != 0;
    }
    if (clipped) *clipped += clip;
    return loud;
}

// Resample (linear, 16.16 position), apply the side/channel gains and accumulate into the interleaved stereo acc.
void ApuMixer::accumulate(const ApuVoiceFrame& f, const float g[2][2], uint32_t got, float* acc) const {
    unsigned k = 0;
#ifdef NGB_APU_NEON
    if (simd_) {
        const float32x4_t g00 = vdupq_n_f32(g[0][0]), g01 = vdupq_n_f32(g[0][1]), g10 = vdupq_n_f32(g[1][0]),
                          g11 = vdupq_n_f32(g[1][1]);
        // Four output samples at a time while the last one's look-ahead sample is still inside the fill.
        while (k + 4 <= kFrame) {
            const uint64_t pos3 = uint64_t(f.frac) + uint64_t(k + 3) * f.step;
            if (uint32_t(pos3 >> 16) + 1 >= got) break;
            float li[4], lj[4], ri[4], rj[4], t[4];
            for (unsigned q = 0; q < 4; ++q) {
                const uint64_t pos = uint64_t(f.frac) + uint64_t(k + q) * f.step;
                const uint32_t i = static_cast<uint32_t>(pos >> 16);
                li[q] = fill_l_[i]; lj[q] = fill_l_[i + 1]; ri[q] = fill_r_[i]; rj[q] = fill_r_[i + 1];
                t[q] = static_cast<float>(pos & 0xFFFF) / 65536.0f;
            }
            const float32x4_t tv = vld1q_f32(t), a0 = vld1q_f32(li), b0 = vld1q_f32(ri);
            const float32x4_t a = vaddq_f32(a0, vmulq_f32(vsubq_f32(vld1q_f32(lj), a0), tv));
            const float32x4_t b = vaddq_f32(b0, vmulq_f32(vsubq_f32(vld1q_f32(rj), b0), tv));
            float32x4x2_t o = vld2q_f32(acc + 2 * k);
            o.val[0] = vaddq_f32(o.val[0], vaddq_f32(vmulq_f32(g00, a), vmulq_f32(g01, b)));
            o.val[1] = vaddq_f32(o.val[1], vaddq_f32(vmulq_f32(g10, a), vmulq_f32(g11, b)));
            vst2q_f32(acc + 2 * k, o);
            k += 4;
        }
    }
#endif
    for (; k < kFrame; ++k) {  // the scalar reference (also the head and tail of the NEON path)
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
}

// NGB_APU_SRC kernels (audio_interp.hpp): the same positions and gains as accumulate(), a longer kernel per sample.
void ApuMixer::accumulate_kernel(const ApuVoiceFrame& f, const float g[2][2], uint32_t got, float* acc) const {
    float w[platform::InterpKernel::kMaxTaps];
    const bool right = g[0][1] != 0.0f || g[1][1] != 0.0f;  // a mono voice has no channel-1 gains
    for (unsigned k = 0; k < kFrame; ++k) {
        const uint64_t pos = uint64_t(f.frac) + uint64_t(k) * f.step;
        uint32_t i = static_cast<uint32_t>(pos >> 16);
        float t = static_cast<float>(pos & 0xFFFF) / 65536.0f;
        if (i >= got) {
            if (f.ended || got == 0) break;
            i = got - 1;
            t = 0;
        }
        kern_->weights(t, w);
        const float a = kern_->apply(fill_l_ + i, w);
        const float b = right ? kern_->apply(fill_r_ + i, w) : 0.0f;
        acc[2 * k] += g[0][0] * a + g[0][1] * b;
        acc[2 * k + 1] += g[1][0] * a + g[1][1] * b;
    }
}

float ApuMixer::gain_of(uint32_t att12) {
    float& g = gain_cache_[att12 & 0xFFF];
    if (g < 0) g = slot_gain(att12);
    return g;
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
        const bool same = k.block == block && k.base == r.base && k.stream == r.stream && k.channels == c.channels;
        if (!(same && k.epoch == epoch_)) {  // not yet verified in this mix_voice call
            uint8_t raw[kAdpcmBlockBytes * 2];
            const uint32_t bytes = kAdpcmBlockBytes * c.channels;
            const uint32_t pa0 = data_pa(r, f.sge, block * c.stride);
            const uint8_t* src = (r.stream || pa0 % kPage + bytes <= kPage) ? ram_.map(ram_.user, pa0, bytes) : nullptr;
            if (src) {
                std::memcpy(raw, src, bytes);
            } else {  // a block across a page boundary (or unmapped: zeros): word by word
                for (uint32_t w = 0; w < bytes; w += 4) {
                    const uint32_t v = rd32(data_pa(r, f.sge, block * c.stride + w));
                    raw[w] = uint8_t(v); raw[w + 1] = uint8_t(v >> 8); raw[w + 2] = uint8_t(v >> 16); raw[w + 3] = uint8_t(v >> 24);
                }
            }
            if (same && std::memcmp(k.raw, raw, bytes) == 0) {
                ++adpcm_hits_;
            } else {
                if (same) ++adpcm_rewrites_;  // decoded earlier, the title rewrote it in place
                platform::xadpcm_decode_block(raw, static_cast<int>(c.channels), k.pcm);
                std::memcpy(k.raw, raw, bytes);
                k.block = block; k.base = r.base; k.stream = static_cast<uint8_t>(r.stream);
                k.channels = static_cast<uint8_t>(c.channels);
                ++adpcm_blocks_;
            }
            k.epoch = epoch_;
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
                s16_to_float(reinterpret_cast<const uint8_t*>(k.pcm + p0 * c.channels), c.channels, in_block, L + out, R + out,
                             simd_);
                out += in_block;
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
            } else if (c.size == kSizeS16 && c.container == 2 && c.stride == 2 * c.channels) {
                s16_to_float(p, c.channels, k, L + out, R + out, simd_);
                out += k;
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
    if (f.fade) {
        // A voice held at its guest's write point (ADR 0043): a linear fade over the frame, out when it stops, in
        // when it resumes.
        ApuVoiceFrame plain = f;
        plain.fade = 0;
        float tmp[kFrame * 2] = {};
        float send0[kFrame];
        if (reverb_on_) std::copy(std::begin(send_), std::end(send_), send0);
        const bool ok = mix_voice(plain, tmp);
        if (reverb_on_)
            for (unsigned k = 0; k < kFrame; ++k) {
                const float up = static_cast<float>(k + 1) / static_cast<float>(kFrame);
                send_[k] = send0[k] + (send_[k] - send0[k]) * (f.fade == 1 ? up : 1.0f - up);
            }
        if (f.fade == 2) hist_[f.voice % kMaxVoices].seq = 0;  // held: the next record does not follow on from this one
        for (unsigned k = 0; k < kFrame; ++k) {
            const float up = static_cast<float>(k + 1) / static_cast<float>(kFrame);
            const float w = f.fade == 1 ? up : 1.0f - up;
            acc[2 * k] += tmp[2 * k] * w;
            acc[2 * k + 1] += tmp[2 * k + 1] * w;
        }
        return ok;
    }
    Fetch c;
    c.f = &f;
    float g[2][2];
    const int st = prepare(f, c, g);
    if (st <= 0) return st == 0;
    float out[kFrame * 2] = {};
    VoiceTrack& t = track_[f.voice % kMaxVoices];
    const bool cont = !f.fresh && t.seq != 0 && t.seq + 1 == frame_seq_;
    bool stepped = false;
    if (cont) {
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) {
                const float a = g[i][j], b = t.g[i][j], hi = std::max(a, b);
                if (hi > 1e-3f && std::fabs(a - b) > 0.109f * hi) stepped = true;  // more than 1 dB
            }
        if (stepped) ++gain_steps_;
    }
    static constexpr float kUnityGains[2][2] = {{1, 0}, {0, 1}};
    bool shaped = false;
    if (declick_) {
        // NGB_APU_DECLICK: the gains reached at the end of the voice's last frame (cur) move to g over kRampFrames
        // frames; a voice that starts at a high level fades in over this frame.
        float g0[2][2], g1[2][2];
        bool ramp = false;
        if (cont) {
            bool changed = false;
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j) changed = changed || g[i][j] != t.g[i][j];
            if (changed) t.ramp_left = kRampFrames;
            if (t.ramp_left) {
                ramp = true;
                for (int i = 0; i < 2; ++i)
                    for (int j = 0; j < 2; ++j) {
                        g0[i][j] = t.cur[i][j];
                        g1[i][j] = t.ramp_left == 1 ? g[i][j] : g0[i][j] + (g[i][j] - g0[i][j]) / static_cast<float>(t.ramp_left);
                    }
                --t.ramp_left;
            }
        } else {
            t.ramp_left = 0;
        }
        if (!ramp)
            for (int i = 0; i < 2; ++i)
                for (int j = 0; j < 2; ++j) g0[i][j] = g1[i][j] = g[i][j];
        float src[kFrame * 2] = {};
        bool have_src = false, fade_in = false;
        if (!cont) {
            render(f, c, kUnityGains, src);
            have_src = true;
            const float l = g[0][0] * src[0] + g[0][1] * src[1], r = g[1][0] * src[0] + g[1][1] * src[1];
            fade_in = std::max(std::fabs(l), std::fabs(r)) > kHardLevel;
        }
        if (ramp || fade_in) {
            if (!have_src) render(f, c, kUnityGains, src);
            for (unsigned k = 0; k < kFrame; ++k) {
                const float u = static_cast<float>(k + 1) / static_cast<float>(kFrame), w = fade_in ? u : 1.0f;
                const float a = src[2 * k], b = src[2 * k + 1];
                out[2 * k] = w * ((g0[0][0] + (g1[0][0] - g0[0][0]) * u) * a + (g0[0][1] + (g1[0][1] - g0[0][1]) * u) * b);
                out[2 * k + 1] = w * ((g0[1][0] + (g1[1][0] - g0[1][0]) * u) * a + (g0[1][1] + (g1[1][1] - g0[1][1]) * u) * b);
                if (reverb_on_) send_[k] += gs_[0] * a + gs_[1] * b;
            }
            if (reverb_on_ && gs_[0] + gs_[1] > 0) ++reverb_sends_;
            ++declicks_;
            shaped = true;
        } else if (have_src) {
            // A quiet start: the samples are already fetched (a second render would decode them again).
            for (unsigned k = 0; k < kFrame; ++k) {
                const float a = src[2 * k], b = src[2 * k + 1];
                out[2 * k] = g[0][0] * a + g[0][1] * b;
                out[2 * k + 1] = g[1][0] * a + g[1][1] * b;
                if (reverb_on_) send_[k] += gs_[0] * a + gs_[1] * b;
            }
            if (reverb_on_ && gs_[0] + gs_[1] > 0) ++reverb_sends_;
            shaped = true;
        }
        for (int i = 0; i < 2; ++i)
            for (int j = 0; j < 2; ++j) t.cur[i][j] = g1[i][j];
    }
    if (shaped) {
    } else if (reverb_on_ && gs_[0] + gs_[1] > 0) {
        // Room reverb (ADR 0047): the voice's source samples once (unity gains), then its mix and its I3DL2 send.
        static constexpr float kUnity[2][2] = {{1, 0}, {0, 1}};
        float src[kFrame * 2] = {};
        render(f, c, kUnity, src);
        for (unsigned k = 0; k < kFrame; ++k) {
            const float a = src[2 * k], b = src[2 * k + 1];
            out[2 * k] = g[0][0] * a + g[0][1] * b;
            out[2 * k + 1] = g[1][0] * a + g[1][1] * b;
            send_[k] += gs_[0] * a + gs_[1] * b;
        }
        ++reverb_sends_;
    } else {
        render(f, c, g, out);
    }
    if (!cont && std::max(std::fabs(out[0]), std::fabs(out[1])) > kHardLevel) ++hard_starts_;
    for (int i = 0; i < 2; ++i)
        for (int j = 0; j < 2; ++j) t.g[i][j] = g[i][j];
    t.last[0] = out[2 * kFrame - 2];
    t.last[1] = out[2 * kFrame - 1];
    t.seq = frame_seq_;
    for (unsigned k = 0; k < 2 * kFrame; ++k) acc[k] += out[k];
    return true;
}

void ApuMixer::end_frame(float* acc) {
    // Voices that played in the previous frame and not in this one: a stop at a high level is a hard cut (a click).
    for (VoiceTrack& t : track_) {
        if (t.seq == 0 || t.seq + 1 != frame_seq_) continue;
        if (std::max(std::fabs(t.last[0]), std::fabs(t.last[1])) > kHardLevel) {
            ++hard_stops_;
            if (declick_ && acc) {  // NGB_APU_DECLICK: its last sample decays to zero over this frame
                for (unsigned k = 0; k < kFrame; ++k) {
                    const float w = 1.0f - static_cast<float>(k + 1) / static_cast<float>(kFrame);
                    acc[2 * k] += t.last[0] * w;
                    acc[2 * k + 1] += t.last[1] * w;
                }
                ++declicks_;
            }
        }
        t.seq = 0;
    }
}

int ApuMixer::prepare(const ApuVoiceFrame& f, Fetch& c, float g[2][2]) {
    ++epoch_;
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
            return -1;
        }
        c.stride = c.container * std::max(spb, c.channels);
    }
    for (unsigned i = 0; i < f.nruns; ++i) c.total += f.runs[i].count;

    // Gains: per output side, per source channel.
    uint8_t bins[8];
    uint16_t att[8];
    slots(f, bins, att, !iso_nohrtf_);
    g[0][0] = g[0][1] = g[1][0] = g[1][1] = 0;  // g[side][channel]
    gs_[0] = gs_[1] = 0;
    float loudest = 0;
    for (int b = 0; b < 8; ++b) {
        const float gain = gain_of(att[b]);
        if (gain <= 0) continue;
        loudest = std::max(loudest, gain);
        if (reverb_on_ && bins[b] == kI3dl2Bin) gs_[b % c.channels] += gain;
        if (front_only_ && bins[b] > 2) continue;  // A/B: rear, crosstalk and effect bins do not weigh in
        float wl, wr;
        bin_weights(bins[b], &wl, &wr);
        g[0][b % c.channels] += gain * wl;
        g[1][b % c.channels] += gain * wr;
    }
    if (loudest <= 0) return 0;  // silent: nothing to fetch
    if (iso_flat_) {  // NGB_APU_ISO=flat: one gain, both sides; no send
        g[0][0] = kFlatGain;
        g[1][c.channels - 1] = kFlatGain;
        g[0][1] = g[1][0] = 0;
        if (c.channels == 1) g[1][0] = kFlatGain;
        gs_[0] = gs_[1] = 0;
        return 1;
    }
    if (front_only_) {  // scale to unity: the loudest side keeps the loudest slot's gain
        const float top = std::max(std::max(g[0][0], g[0][1]), std::max(g[1][0], g[1][1]));
        if (top > 0) {
            const float k = loudest / top;
            for (int i = 0; i < 2; ++i) {
                g[i][0] *= k;
                g[i][1] *= k;
            }
        }
    }
    if (g[0][0] + g[0][1] + g[1][0] + g[1][1] <= 0 && !(gs_[0] + gs_[1] > 0)) {
        ++effect_only_;
        // Only effect-send bins: play at the loudest slot's gain on both sides (xemu VP-monitor rule).
        g[0][0] = g[1][c.channels - 1] = loudest;
        if (c.channels == 1) g[0][0] = g[1][0] = loudest;
    }
    if (c.channels == 1) {  // a mono voice feeds both sides from channel 0
        g[0][0] += g[0][1]; g[1][0] += g[1][1];
        g[0][1] = g[1][1] = 0;
        gs_[0] += gs_[1];
        gs_[1] = 0;
    }

    return 1;
}

void ApuMixer::render(const ApuVoiceFrame& f, Fetch& c, const float g[2][2], float* acc) {
    if (c.total <= kMaxFill) {
        // Fast path: decode every source sample of the frame once, page by page, then interpolate.
        const uint32_t got = fill(c, fill_l_, fill_r_);
        if (!kern_) {
            accumulate(f, g, got, acc);
            return;
        }
        History& h = hist_[f.voice % kMaxVoices];
        const bool cont = !f.fresh && h.seq != 0 && h.seq + 1 == frame_seq_ && h.fmt == f.fmt;
        for (uint32_t j = 0; j < kHist; ++j) {
            buf_l_[j] = cont ? h.l[j] : 0.0f;
            buf_r_[j] = cont ? h.r[j] : 0.0f;
        }
        const bool tail = !f.ended && got;  // past the reported samples: hold the last one (as accumulate() does)
        for (uint32_t j = 0; j < kPad; ++j) {
            fill_l_[got + j] = tail ? fill_l_[got - 1] : 0.0f;
            fill_r_[got + j] = tail ? fill_r_[got - 1] : 0.0f;
        }
        if (f.step == 0x10000 && f.frac == 0)
            accumulate(f, g, got, acc);  // at its own rate every kernel is the identity: the two-tap code is exact
        else
            accumulate_kernel(f, g, got, acc);
        // The last kHist samples the VP advanced past become the next record's history.
        const int64_t top = int64_t(got) + kPad - 1;
        for (uint32_t j = 0; j < kHist; ++j) {
            const int64_t at = std::min<int64_t>(int64_t(f.adv) - kHist + j, top);
            h.l[j] = fill_l_[at];
            h.r[j] = fill_r_[at];
        }
        h.seq = frame_seq_;
        h.fmt = f.fmt;
        return;
    }
    if (kern_) hist_[f.voice % kMaxVoices].seq = 0;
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
}

}  // namespace ngb::dev
