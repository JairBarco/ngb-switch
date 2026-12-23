// SPDX-License-Identifier: GPL-3.0-or-later
// Audio quality of the APU output path (ADR 0027, ADR 0039): sine tones through the real voice processor, voice mixer
// and output pacer, measured with a windowed DFT: gain error, pitch error, THD+N and the worst spurious tone (images
// and aliases of the resampler). Also the Xbox ADPCM decoder against an independent decoder written from the IMA
// description, and the mixer cost per NGB_APU_SRC kernel. No game data: every sample is generated here.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../platform/check.hpp"
#include "adpcm_xbox.hpp"
#include "apu.hpp"
#include "apu_audio.hpp"
#include "apu_mixer.hpp"
#include "audio_interp.hpp"
#include "audio_pacer.hpp"
#include "audio_ring.hpp"
#include "audio_sink.hpp"

using namespace ngb;
using dev::Apu;
using platform::Interp;

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr uint32_t kRam = 1u << 21;
uint8_t g_ram[kRam];
constexpr uint32_t kVoices = 0x10000, kSsl = 0x20000, kNotes = 0x30000, kSge = 0x40000, kData = 0x80000;
constexpr uint16_t kMute = 0xFFF;

struct Capture final : platform::AudioSink {
    std::vector<int16_t> s;
    void write(const int16_t* p, size_t n) override { s.insert(s.end(), p, p + n * 2); }
};

// The VP on a fake guest RAM (as in test_apu_audio.cpp): one 2D voice list, buffer voices through the SGE table.
struct Rig {
    Apu apu;
    Capture cap;
    dev::ApuAudio audio;
    static dev::ApuAudio::Options opts(Interp m) {
        dev::ApuAudio::Options o;
        o.interp = m;
        return o;
    }
    explicit Rig(Interp mode) : Rig(opts(mode)) {}
    explicit Rig(const dev::ApuAudio::Options& o) : audio(&cap, o) {
        std::fill(std::begin(g_ram), std::end(g_ram), 0);
        dev::set_apu_voice_tap(&audio);
        apu.reset();
        apu.set_ram(dev::RamView{nullptr, [](void*, uint32_t pa, uint32_t len) -> uint8_t* {
            return pa < kRam && len <= kRam - pa ? g_ram + pa : nullptr;
        }});
        w(Apu::kVpVAddr, kVoices);
        w(Apu::kVpSslAddr, kSsl);
        w(Apu::kFeNAddr, kNotes);
        w(Apu::kVpSgeAddr, kSge);
        for (uint32_t top : {Apu::kTvl2d, Apu::kTvl3d, Apu::kTvlMp}) w(top, Apu::kNoVoice);
        w(Apu::kSeCtl, 0x8);
        for (uint32_t p = 0; p < 256; ++p) {
            m(Apu::kMInbufSge, p);
            m(Apu::kMInbufSgeOffset, kData + p * 4096);
        }
    }
    ~Rig() { dev::set_apu_voice_tap(nullptr); }
    void w(uint32_t off, uint32_t v) { Apu::mmio_write(&apu, off, 4, v); }
    void m(uint32_t method, uint32_t arg) { w(Apu::kVpBase + method, arg); }
    // A looping mono PCM16 buffer voice, front left at 0 dB.
    void voice(uint32_t v, uint32_t ebo, int16_t pitch, bool adpcm = false) {
        m(Apu::kMCurrentVoice, v);
        m(0x300, 0u | 1u << 5 | 2u << 10 | 3u << 16 | 4u << 21 | 5u << 26);
        m(0x304, (adpcm ? 2u : 1u) << 30 | 1u << 28 | Apu::kFmtLoop);
        const uint16_t a[8] = {0, kMute, kMute, kMute, kMute, kMute, kMute, kMute};
        m(0x360, uint32_t(a[0]) << 4 | uint32_t(a[1]) << 20 | (a[6] & 0xF) | (a[7] & 0xF) << 16);
        m(0x364, uint32_t(a[2]) << 4 | uint32_t(a[3]) << 20 | ((a[6] >> 4) & 0xF) | ((a[7] >> 4) & 0xF) << 16);
        m(0x368, uint32_t(a[4]) << 4 | uint32_t(a[5]) << 20 | ((a[6] >> 8) & 0xF) | ((a[7] >> 8) & 0xF) << 16);
        m(Apu::kMBufBase, 0);
        m(Apu::kMBufLbo, 0);
        m(Apu::kMBufEbo, ebo);
        m(Apu::kMPitch, uint32_t(uint16_t(pitch)) << 16);
        m(Apu::kMAntecedent, 1u << 16);
        m(Apu::kMVoiceOn, v);
    }
};

// ---- measurement -----------------------------------------------------------------------------------------------------

void fft(std::vector<std::complex<double>>& a) {
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; ++i) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        const std::complex<double> wl = std::polar(1.0, -2 * kPi / double(len));
        for (size_t i = 0; i < n; i += len) {
            std::complex<double> wv = 1;
            for (size_t k = 0; k < len / 2; ++k, wv *= wl) {
                const auto u = a[i + k], v = a[i + k + len / 2] * wv;
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
            }
        }
    }
}

struct Tone {
    double freq = 0;      // Hz, measured
    double amp = 0;       // full scale 1.0
    double thdn_db = 0;   // everything but the tone, relative to the tone
    double spur_db = 0;   // the largest other spectral line, relative to the tone
    double spur_hz = 0;
};

// Blackman-Harris (4 term, -92 dB sidelobes) over n = 2^k samples at 48 kHz.
Tone measure(const std::vector<float>& x, double fs = 48000.0) {
    const size_t n = x.size();
    std::vector<double> w(n);
    double wsum = 0;
    for (size_t i = 0; i < n; ++i) {
        const double t = 2 * kPi * double(i) / double(n);
        w[i] = 0.35875 - 0.48829 * std::cos(t) + 0.14128 * std::cos(2 * t) - 0.01168 * std::cos(3 * t);
        wsum += w[i];
    }
    std::vector<std::complex<double>> a(n);
    for (size_t i = 0; i < n; ++i) a[i] = x[i] * w[i];
    fft(a);
    std::vector<double> p(n / 2);
    for (size_t k = 0; k < n / 2; ++k) p[k] = std::norm(a[k]);
    size_t pk = 4;
    for (size_t k = 4; k < n / 2; ++k) if (p[k] > p[pk]) pk = k;
    // Fine frequency: maximise the windowed DFT magnitude around the peak bin (golden section).
    auto mag = [&](double f) {
        std::complex<double> s = 0;
        const double wv = 2 * kPi * f / fs;
        for (size_t i = 0; i < n; ++i) s += x[i] * w[i] * std::polar(1.0, -wv * double(i));
        return std::abs(s);
    };
    double lo = (double(pk) - 1) * fs / double(n), hi = (double(pk) + 1) * fs / double(n);
    for (int it = 0; it < 40; ++it) {
        const double m1 = hi - (hi - lo) * 0.618, m2 = lo + (hi - lo) * 0.618;
        if (mag(m1) < mag(m2)) lo = m1; else hi = m2;
    }
    Tone t;
    t.freq = (lo + hi) / 2;
    t.amp = 2 * mag(t.freq) / wsum;
    const size_t guard = 8;  // the window's main lobe is +-4 bins
    double tone = 0, rest = 0, spur = 0;
    size_t sk = 0;
    for (size_t k = 3; k < n / 2; ++k) {
        if (k + guard >= pk && k <= pk + guard) { tone += p[k]; continue; }
        rest += p[k];
        // a spectral line: a local maximum
        if (k > 0 && k + 1 < n / 2 && p[k] >= p[k - 1] && p[k] >= p[k + 1] && p[k] > spur) { spur = p[k]; sk = k; }
    }
    t.thdn_db = 10 * std::log10(std::max(rest, 1e-30) / tone);
    t.spur_db = 10 * std::log10(std::max(spur, 1e-30) / p[pk]);
    t.spur_hz = double(sk) * fs / double(n);
    return t;
}

const char* name(Interp m) { return m == Interp::Linear ? "linear" : m == Interp::Cubic ? "cubic " : "sinc  "; }

constexpr size_t kN = 16384;

// A tone of `hz` at source rate `rate` (one second, looped seamlessly), played at the pitch that brings it to 48 kHz.
Tone vp_tone(Interp m, uint32_t rate, double hz, bool adpcm = false) {
    Rig r(m);
    const int16_t pitch = static_cast<int16_t>(std::lround(4096.0 * std::log2(rate / 48000.0)));
    uint32_t frames = rate;
    if (adpcm) {
        frames = rate / 64 * 64;
        std::vector<int16_t> pcm(frames);
        for (uint32_t i = 0; i < frames; ++i) pcm[i] = int16_t(std::lround(16384 * std::sin(2 * kPi * hz * i / rate)));
        // Encode with the standard IMA encoder (block header = first sample, 64 samples per block as the VP addresses;
        // the step index carries from block to block).
        int carry = 0;
        for (uint32_t b = 0; b < frames / 64; ++b) {
            uint8_t* blk = g_ram + kData + b * 36;
            platform::ImaState st;
            st.predictor = pcm[b * 64];
            st.index = carry;
            blk[0] = uint8_t(st.predictor);
            blk[1] = uint8_t(uint16_t(st.predictor) >> 8);
            blk[2] = uint8_t(st.index);
            blk[3] = 0;
            for (int s = 1; s <= 64; ++s) {
                const int target = b * 64 + s < frames ? pcm[b * 64 + s] : pcm[0];
                const int step = platform::kImaStepTable[st.index];
                int diff = target - st.predictor;
                unsigned nib = 0;
                if (diff < 0) { nib = 8; diff = -diff; }
                if (diff >= step) { nib |= 4; diff -= step; }
                if (diff >= step / 2) { nib |= 2; diff -= step / 2; }
                if (diff >= step / 4) nib |= 1;
                platform::ima_decode_nibble(st, nib);
                uint8_t& byte = blk[4 + (s - 1) / 2];
                byte = uint8_t((s - 1) % 2 == 0 ? (byte & 0xF0) | nib : (byte & 0x0F) | nib << 4);
            }
            carry = st.index;
        }
    } else {
        for (uint32_t i = 0; i < frames; ++i) {
            const int16_t v = int16_t(std::lround(16384 * std::sin(2 * kPi * hz * i / rate)));
            g_ram[kData + 2 * i] = uint8_t(v);
            g_ram[kData + 2 * i + 1] = uint8_t(uint16_t(v) >> 8);
        }
    }
    r.voice(70, frames - 1, pitch, adpcm);
    r.apu.vp_run(800);  // 25600 samples
    r.audio.drain();
    r.audio.flush();
    std::vector<float> x(kN);
    for (size_t i = 0; i < kN; ++i) x[i] = r.cap.s[2 * (8000 + i)] / 32768.0f;
    return measure(x);
}

void print_tone(const char* what, Interp m, uint32_t rate, double hz, const Tone& t) {
    std::printf("  %s %s %5u Hz src, %5.0f Hz tone: gain %+6.2f dB, pitch %+6.2f cents, THD+N %6.1f dB, worst spur %6.1f dBc "
                "at %5.0f Hz\n", what, name(m), rate, hz, 20 * std::log10(t.amp / 0.5), 1200 * std::log2(t.freq / hz),
                t.thdn_db, t.spur_db, t.spur_hz);
}
}  // namespace

TEST(vp_resampler_tones_by_kernel) {
    // The title's music is 44.1 kHz PCM (decoded by the game), its effects 48 kHz; 22.05 and 32 kHz for completeness.
    for (Interp m : {Interp::Linear, Interp::Cubic, Interp::Sinc}) {
        for (uint32_t rate : {48000u, 44100u, 32000u, 22050u}) {
            for (double hz : {1000.0, 5000.0, 10000.0}) {
                if (hz > rate * 0.46) continue;
                const Tone t = vp_tone(m, rate, hz);
                print_tone("vp", m, rate, hz, t);
                CHECK(std::fabs(1200 * std::log2(t.freq / hz)) < 0.5);  // the pitch field is exact to 0.03 cents
                if (rate == 48000) {
                    CHECK(t.thdn_db < -85);  // step 1.0: every kernel passes the samples through
                }
                if (m == Interp::Sinc && hz <= 0.42 * rate) {  // the passband (the kernel's transition band is above)
                    CHECK(t.spur_db < -55);
                    CHECK(std::fabs(20 * std::log10(t.amp / 0.5)) < 0.2);
                }
            }
        }
    }
    // The shipped linear kernel at 44.1 kHz: the image of a 10 kHz tone (folded to 13.9 kHz) at about -22 dBc.
    const Tone lin = vp_tone(Interp::Linear, 44100, 10000);
    CHECK(lin.spur_db > -30 && lin.spur_db < -15);
    CHECK(std::fabs(lin.spur_hz - 13900) < 100);
}

TEST(adpcm_voice_tone) {
    for (Interp m : {Interp::Linear, Interp::Sinc}) {
        const Tone t = vp_tone(m, 48000, 1000, true);
        print_tone("adpcm", m, 48000, 1000, t);
        CHECK(std::fabs(1200 * std::log2(t.freq / 1000)) < 0.5);  // 64 samples per 36-byte block: no pitch shift
        CHECK(t.thdn_db < -25);                                  // 4-bit ADPCM
    }
}

// Reference IMA ADPCM decoder, written separately from adpcm_xbox.cpp (IMA ADPCM recommendation, 1992: the step table
// generated as round(7 * 1.1^i) with the published corrections is not reproducible, so the table is compared below).
namespace {
int ref_nibble(int& pred, int& idx, unsigned nib) {
    static const int kIdx[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
    const int step = platform::kImaStepTable[idx];
    int d = 0;
    if (nib & 4) d += step;
    if (nib & 2) d += step >> 1;
    if (nib & 1) d += step >> 2;
    d += step >> 3;
    pred = nib & 8 ? pred - d : pred + d;
    pred = std::clamp(pred, -32768, 32767);
    idx = std::clamp(idx + kIdx[nib], 0, 88);
    return pred;
}
}  // namespace

TEST(adpcm_decoder_matches_an_independent_reference_on_random_blocks) {
    // Spot values of the standard 89-entry step table.
    CHECK(platform::kImaStepTable[0] == 7 && platform::kImaStepTable[44] == 494 && platform::kImaStepTable[88] == 32767);
    uint32_t seed = 12345;
    auto rnd = [&] { seed = seed * 1664525u + 1013904223u; return seed >> 8; };
    size_t mismatches = 0, samples = 0;
    for (int b = 0; b < 20000; ++b) {
        const int ch = b % 2 ? 2 : 1;
        uint8_t blk[72];
        for (auto& x : blk) x = uint8_t(rnd());
        for (int c = 0; c < ch; ++c) blk[c * 4 + 2] = uint8_t(rnd() % 89);
        int16_t out[65 * 2];
        platform::xadpcm_decode_block(blk, ch, out);
        for (int c = 0; c < ch; ++c) {
            int pred = int16_t(blk[c * 4] | blk[c * 4 + 1] << 8), idx = blk[c * 4 + 2];
            mismatches += out[c] != pred;
            for (int s = 0; s < 64; ++s) {
                // Stereo: 4-byte groups alternate between the channels; low nibble first.
                const int group = s / 8, byte = (s % 8) / 2;
                const uint8_t v = blk[4 * ch + (group * ch + c) * 4 + byte];
                const int r = ref_nibble(pred, idx, s % 2 ? v >> 4 : v & 0xF);
                mismatches += out[(1 + s) * ch + c] != r;
                ++samples;
            }
        }
    }
    std::printf("  adpcm: %zu samples vs reference, %zu mismatches\n", samples, mismatches);
    CHECK(mismatches == 0);
}

namespace {
// A producer that writes a tone into the ring at 48 kHz x (1 + ppm), a device that reads 512 frames at a time: the
// pacer's drift correction then settles at about +ppm.
Tone pacer_tone(Interp m, double hz, double ppm, double* ratio_ppm) {
    platform::AudioRing ring(9600);
    platform::PacerConfig c;
    c.interp = m;
    platform::AudioPacer p(ring, c);
    std::vector<int16_t> buf(4096 * 2), out(512 * 2);
    std::vector<float> x;
    double owed = 0;
    uint64_t t = 0;
    const size_t total = 48000 * 20;
    for (size_t done = 0; done < total; done += 512) {
        owed += 512 * (1 + ppm * 1e-6);
        const size_t k = size_t(owed);
        owed -= double(k);
        for (size_t i = 0; i < k; ++i, ++t) {
            const int16_t v = int16_t(std::lround(16384 * std::sin(2 * kPi * hz * double(t) / 48000.0)));
            buf[2 * i] = buf[2 * i + 1] = v;
        }
        ring.write(buf.data(), k);
        p.read(out.data(), 512);
        if (done >= total - 512 * (kN / 512 + 1))
            for (size_t i = 0; i < 512; ++i) x.push_back(out[2 * i] / 32768.0f);
    }
    x.resize(kN);
    *ratio_ppm = double(p.stats().ratio_ppm);
    return measure(x);
}
}  // namespace

TEST(pacer_drift_resampler_tones_by_kernel) {
    for (Interp m : {Interp::Linear, Interp::Cubic, Interp::Sinc}) {
        for (double ppm : {500.0, 3000.0})  // the host harness (about -500) and the rc6 console log (2.6-3.6 kppm)
        for (double hz : {1000.0, 8000.0, 15000.0}) {
            double r = 0;
            const Tone t = pacer_tone(m, hz, ppm, &r);
            std::printf("  pacer %s %5.0f Hz at %+5.0f ppm: gain %+6.2f dB, THD+N %6.1f dB, worst spur %6.1f dBc at %5.0f Hz\n",
                        name(m), hz, r, 20 * std::log10(t.amp / 0.5), t.thdn_db, t.spur_db, t.spur_hz);
            CHECK(r > ppm / 3);
            if (m == Interp::Sinc) CHECK(t.thdn_db < -60);
        }
    }
}

TEST(kernel_cost_per_5ms_block) {
    // title-like: the music (one stereo 44.1 kHz stream) plus 10 effects at 48 kHz (the title's peak on the host
    // harness is 6-11 voices); worst: 16 voices, all resampled (44.1 kHz), odd ones stereo.
    for (int scene = 0; scene < 2; ++scene) {
        for (Interp m : {Interp::Linear, Interp::Cubic, Interp::Sinc}) {
            dev::ApuMixer mx;
            mx.set_ram(dev::RamView{nullptr, [](void*, uint32_t pa, uint32_t len) -> uint8_t* {
                return pa < kRam && len <= kRam - pa ? g_ram + pa : nullptr;
            }});
            mx.set_interp(m);
            std::vector<dev::ApuVoiceFrame> vs;
            const unsigned nv = scene == 0 ? 11 : 16;
            for (unsigned v = 0; v < nv; ++v) {
                const bool resampled = scene == 1 || v == 0, stereo = scene == 0 ? v < 3 : v % 2 == 1;
                dev::ApuVoiceFrame f;
                f.voice = uint16_t(64 + v);
                f.fmt = 1u << 30 | 1u << 28 | (stereo ? 1u << 27 : 0);  // B16 S16
                f.vbin = 0 | 1u << 5;
                f.vol[0] = 0;  // slots 0 and 1 at 0 dB
                f.vol[1] = f.vol[2] = uint32_t(kMute) << 4 | uint32_t(kMute) << 20;
                f.step = resampled ? 60211 : 0x10000;
                f.adv = resampled ? 30 : 32;
                f.nruns = 1;
                f.runs[0] = {kData + 0x1000 * (v % 8), 0, f.adv + 1u + mx.lookahead(), 1};
                vs.push_back(f);
            }
            const int frames = 15000;
            const auto t0 = std::chrono::steady_clock::now();
            uint32_t sink = 0;
            int16_t out[64];
            for (int n = 0; n < frames; ++n) {
                float acc[64] = {};
                mx.begin_frame();
                for (auto& f : vs) {
                    if (f.step != 0x10000) f.frac = (f.frac + 0x3333) & 0xFFFF;  // a 48 kHz voice stays on its samples
                    mx.mix_voice(f, acc);
                }
                mx.end_frame();
                sink += dev::ApuMixer::emit_block(acc, out, mx.simd());
            }
            const double ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / frames * 7.5;
            std::printf("  mixer cost %s %s: %.4f ms per 5 ms block (host), x10 console proxy %.3f ms (%.1f %% of a core)\n",
                        name(m), scene == 0 ? "title-like (1 x 44.1k stereo + 10 x 48k)" : "worst (16 x 44.1k)", ms,
                        ms * 10, ms * 10 / 5 * 100);
            CHECK(sink > 0);
        }
    }
}

TEST(ab_flag_parses_src) {
    auto parse = [](const char* src) {
        return dev::ApuAbFlags::parse([&](const char* k) -> const char* {
            return std::strcmp(k, "NGB_APU_SRC") == 0 ? src : nullptr;
        });
    };
    // rc10: sinc is the default (unset and "sinc" are the same); linear is the rc9 path, named when chosen.
    CHECK(parse(nullptr).src == Interp::Sinc && !parse(nullptr).any());
    CHECK(parse("sinc").src == Interp::Sinc && !parse("sinc").any() && parse("sinc").warn.empty());
    CHECK(parse("cubic").src == Interp::Cubic && parse("cubic").describe() == "NGB_APU_SRC=cubic");
    CHECK(parse("linear").src == Interp::Linear && parse("linear").any() && parse("linear").describe() == "NGB_APU_SRC=linear");
    CHECK(parse("lanczos").src == Interp::Sinc && parse("lanczos").warn == "NGB_APU_SRC=lanczos");
    dev::ApuAudio::Options o;
    o.apply(parse("sinc"));
    CHECK(o.interp == Interp::Sinc);
}

namespace {
// A constant (DC) 48 kHz voice at half scale; after 10 frames its slot-0 attenuation becomes `att` (or, att < 0,
// the voice is switched off). Returns the left channel and the discontinuity counters.
std::vector<int16_t> step_voice(int att, uint64_t* steps, uint64_t* starts, uint64_t* stops, bool declick = false,
                                uint64_t* declicks = nullptr) {
    dev::ApuAudio::Options o;
    o.interp = Interp::Linear;
    o.declick = declick;
    Rig r(o);
    for (uint32_t i = 0; i < 4800; ++i) { g_ram[kData + 2 * i] = 0x00; g_ram[kData + 2 * i + 1] = 0x40; }  // 16384
    r.voice(71, 4799, 0);
    r.apu.vp_run(10);
    if (att >= 0) {
        r.m(Apu::kMCurrentVoice, 71);
        r.m(0x360, uint32_t(att) << 4 | uint32_t(kMute) << 20 | 0xF | 0xF << 16);
    } else {
        r.m(Apu::kMVoiceOff, 71);
    }
    r.apu.vp_run(10);
    r.audio.drain();
    r.audio.flush();
    const auto st = r.audio.stats();
    *steps = st.gain_steps;
    *starts = st.hard_starts;
    *stops = st.hard_stops;
    if (declicks) *declicks = st.declicks;
    std::vector<int16_t> l;
    for (size_t i = 0; i < r.cap.s.size() / 2; ++i) l.push_back(r.cap.s[2 * i]);
    return l;
}
}  // namespace

TEST(discontinuity_counters_count_gain_steps_and_hard_starts_and_stops) {
    uint64_t steps = 0, starts = 0, stops = 0;
    const auto a = step_voice(768, &steps, &starts, &stops);  // -12 dB after 10 frames
    CHECK(a.size() == 640 && steps == 1 && starts == 1 && stops == 0);
    size_t at = 1;  // the output itself is unchanged: a step in one sample
    while (at < a.size() && a[at] == a[at - 1]) ++at;
    CHECK(at % 32 == 0 && at < a.size() && a[at - 1] == 16384 && a[at] == 4115);
    const auto b = step_voice(0, &steps, &starts, &stops);  // no change
    CHECK(b.size() == 640 && steps == 0 && starts == 1 && stops == 0);
    step_voice(-1, &steps, &starts, &stops);  // switched off at half scale
    CHECK(steps == 0 && stops == 1);
}

// NGB_APU_DECLICK (RC12): the same three events without the one-sample step.
TEST(declick_ramps_gain_changes_and_fades_hard_starts_and_stops) {
    auto max_step = [](const std::vector<int16_t>& v, size_t from, size_t to) {
        int m = 0;
        for (size_t i = from + 1; i < to; ++i) m = std::max(m, std::abs(int(v[i]) - int(v[i - 1])));
        return m;
    };
    uint64_t steps = 0, starts = 0, stops = 0, shaped = 0;
    // Off (the default): one step of 12269 at the frame edge, nothing shaped.
    const auto off = step_voice(768, &steps, &starts, &stops, false, &shaped);
    CHECK(max_step(off, 32, off.size()) == 16384 - 4115 && shaped == 0);
    // On: the hard start fades in over the first frame, the -12 dB change ramps over kRampFrames frames.
    const auto a = step_voice(768, &steps, &starts, &stops, true, &shaped);
    CHECK(a.size() == 640 && steps == 1 && starts == 0 && stops == 0);
    CHECK(shaped == 1 + dev::ApuMixer::kRampFrames);
    CHECK(a[0] == 512 && a[31] == 16384 && max_step(a, 0, 32) <= 513);       // 16384 / 32 per sample
    for (size_t i = 32; i < 320; ++i) CHECK(a[i] == 16384);
    CHECK(max_step(a, 319, 640) <= 97);                                       // 12269 over 128 samples
    for (size_t i = 321; i < 448; ++i) CHECK(a[i] <= a[i - 1]);
    for (size_t i = 320 + 32 * dev::ApuMixer::kRampFrames - 1; i < 640; ++i) CHECK(a[i] == 4115);
    // No change: only the fade-in.
    const auto b = step_voice(0, &steps, &starts, &stops, true, &shaped);
    CHECK(steps == 0 && shaped == 1 && b[639] == 16384);
    // Switched off at half scale: the last sample decays over the next frame instead of a cut to zero.
    const auto c = step_voice(-1, &steps, &starts, &stops, true, &shaped);
    CHECK(stops == 1 && shaped == 2);
    CHECK(c.size() == 640 && c[319] == 16384 && c[320] == 15872 && c[351] == 0 && max_step(c, 319, 640) <= 513);
    // The flag.
    // The flag: on by default since rc12, NGB_APU_DECLICK=0 is the kill switch. Options (the library default) stays off.
    const auto kill = dev::ApuAbFlags::parse([](const char* k) -> const char* { return std::strcmp(k, "NGB_APU_DECLICK") == 0 ? "0" : nullptr; });
    const auto def = dev::ApuAbFlags::parse([](const char*) -> const char* { return nullptr; });
    CHECK(def.declick && !def.any());
    CHECK(!kill.declick && kill.any() && kill.describe() == "NGB_APU_DECLICK=0");
    dev::ApuAudio::Options o;
    CHECK(!o.declick);
    o.apply(def);
    CHECK(o.declick);
    o.apply(kill);
    CHECK(!o.declick);
}

TEST(pacer_kernel_cost) {
    for (Interp m : {Interp::Linear, Interp::Cubic, Interp::Sinc}) {
        platform::AudioRing ring(9600);
        platform::PacerConfig c;
        c.interp = m;
        platform::AudioPacer p(ring, c);
        std::vector<int16_t> in(515 * 2, 1000), out(512 * 2);
        double ns = 0;
        const int reads = 4000;
        for (int i = 0; i < reads; ++i) {
            ring.write(in.data(), i % 3 ? 513 : 514);  // a producer about 3000 ppm fast
            const auto t0 = std::chrono::steady_clock::now();
            p.read(out.data(), 512);
            ns += std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
        }
        const double ms = ns / reads / 1e6 * (240.0 / 512.0);
        std::printf("  pacer cost %s: %.4f ms per 5 ms of output (host), x10 console proxy %.3f ms (%.2f %% of a core)\n",
                    name(m), ms, ms * 10, ms * 10 / 5 * 100);
        CHECK(p.stats().underruns <= 1);
    }
}
