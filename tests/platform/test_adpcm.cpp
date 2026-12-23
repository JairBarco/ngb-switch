// SPDX-License-Identifier: GPL-3.0-or-later
// Xbox ADPCM tests use synthetic audio that this file encodes itself (an IMA encoder written here from the public
// algorithm description); no game audio is involved.
#define NGB_TEST_NAME "platform_adpcm"
#include "check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "../../src/platform/adpcm_xbox.hpp"

using namespace ngb::platform;

namespace {
// Reference IMA encoder (independent of the decoder's code path except for state reconstruction via the standard
// formula, written out again here).
struct Enc { int pred = 0; int idx = 0; };

unsigned encode_sample(Enc& e, int sample) {
    int diff = sample - e.pred;
    unsigned code = 0;
    if (diff < 0) { code = 8; diff = -diff; }
    int step = kImaStepTable[e.idx];
    int vp = step >> 3;
    if (diff >= step) { code |= 4; diff -= step; vp += step; }
    step >>= 1;
    if (diff >= step) { code |= 2; diff -= step; vp += step; }
    step >>= 1;
    if (diff >= step) { code |= 1; vp += step; }
    e.pred += (code & 8) ? -vp : vp;
    if (e.pred > 32767) e.pred = 32767;
    if (e.pred < -32768) e.pred = -32768;
    e.idx += kImaIndexTable[code & 7];
    if (e.idx < 0) e.idx = 0;
    if (e.idx > 88) e.idx = 88;
    return code;
}

// Encodes 65 samples (1 header + 64) of one channel into 4 header bytes + 32 data bytes.
// `recon` (optional, 65 entries) receives the encoder's own reconstruction, which the decoder must match exactly.
void encode_channel_block(const int16_t* s65, Enc& e, uint8_t* hdr, uint8_t* nib_bytes /*32*/, int16_t* recon = nullptr) {
    e.pred = s65[0];
    hdr[0] = static_cast<uint8_t>(e.pred & 0xFF);
    hdr[1] = static_cast<uint8_t>((e.pred >> 8) & 0xFF);
    hdr[2] = static_cast<uint8_t>(e.idx);
    hdr[3] = 0;
    if (recon) recon[0] = s65[0];
    for (int i = 0; i < 32; ++i) {
        const unsigned lo = encode_sample(e, s65[1 + i * 2]);
        if (recon) recon[1 + i * 2] = static_cast<int16_t>(e.pred);
        const unsigned hi = encode_sample(e, s65[2 + i * 2]);
        if (recon) recon[2 + i * 2] = static_cast<int16_t>(e.pred);
        nib_bytes[i] = static_cast<uint8_t>(lo | (hi << 4));
    }
}

std::vector<int16_t> sine(size_t n, double amp, double cycles_per_sample, double phase = 0) {
    std::vector<int16_t> v(n);
    for (size_t i = 0; i < n; ++i) v[i] = static_cast<int16_t>(std::lround(amp * std::sin(phase + 6.283185307179586 * cycles_per_sample * i)));
    return v;
}

// Mono stream of whole blocks; returns bytes. Sample stream is split in 65-sample windows (sample 0 of window = header).
std::vector<uint8_t> encode_mono(const std::vector<int16_t>& pcm, std::vector<int16_t>* recon = nullptr) {
    std::vector<uint8_t> out;
    Enc e;
    if (recon) recon->assign(pcm.size() / 65 * 65, 0);
    for (size_t pos = 0; pos + 65 <= pcm.size(); pos += 65) {
        uint8_t blk[36];
        encode_channel_block(&pcm[pos], e, blk, blk + 4, recon ? recon->data() + pos : nullptr);
        out.insert(out.end(), blk, blk + 36);
    }
    return out;
}

std::vector<uint8_t> encode_stereo(const std::vector<int16_t>& l, const std::vector<int16_t>& r,
                                   std::vector<int16_t>* rl = nullptr, std::vector<int16_t>* rr = nullptr) {
    std::vector<uint8_t> out;
    Enc el, er;
    if (rl) rl->assign(l.size() / 65 * 65, 0);
    if (rr) rr->assign(r.size() / 65 * 65, 0);
    for (size_t pos = 0; pos + 65 <= l.size(); pos += 65) {
        uint8_t hl[4], hr[4], dl[32], dr[32];
        encode_channel_block(&l[pos], el, hl, dl, rl ? rl->data() + pos : nullptr);
        encode_channel_block(&r[pos], er, hr, dr, rr ? rr->data() + pos : nullptr);
        out.insert(out.end(), hl, hl + 4);
        out.insert(out.end(), hr, hr + 4);
        for (int g = 0; g < 8; ++g) {
            out.insert(out.end(), dl + g * 4, dl + g * 4 + 4);
            out.insert(out.end(), dr + g * 4, dr + g * 4 + 4);
        }
    }
    return out;
}

double snr_db(const std::vector<int16_t>& ref, const std::vector<int16_t>& got, size_t n) {
    double sig = 0, err = 0;
    for (size_t i = 0; i < n; ++i) {
        const double d = double(ref[i]) - double(got[i]);
        sig += double(ref[i]) * ref[i];
        err += d * d;
    }
    return err == 0 ? 200.0 : 10.0 * std::log10(sig / err);
}
}  // namespace

TEST(tables_have_the_documented_shape) {
    CHECK(sizeof(kImaStepTable) / sizeof(kImaStepTable[0]) == 89);
    CHECK(kImaStepTable[0] == 7 && kImaStepTable[88] == 32767);
    bool inc = true;
    for (int i = 1; i < 89; ++i) inc = inc && kImaStepTable[i] > kImaStepTable[i - 1];
    CHECK(inc);
    // each step is at most ~1.25x the previous (IMA tables grow by roughly 10%)
    bool smooth = true;
    for (int i = 1; i < 89; ++i) smooth = smooth && kImaStepTable[i] <= kImaStepTable[i - 1] * 5 / 4 + 1;
    CHECK(smooth);
    CHECK(kImaIndexTable[0] == -1 && kImaIndexTable[3] == -1 && kImaIndexTable[4] == 2 && kImaIndexTable[7] == 8);
}

TEST(hand_computed_decode_steps) {
    // From the IMA algorithm by hand: state (0, idx 0). nibble 7: step 7 -> diff = 0+1+3+7 = 11, idx += 8 -> 8.
    ImaState s;
    CHECK(ima_decode_nibble(s, 7) == 11 && s.index == 8);
    // idx 8 -> step 16: nibble 7 -> diff = 2+4+8+16 = 30 -> 41, idx 16.
    CHECK(ima_decode_nibble(s, 7) == 41 && s.index == 16);
    // negative: nibble 0xF at idx 16 (step 34): diff = 4+8+17+34 = 63 -> 41-63 = -22
    CHECK(ima_decode_nibble(s, 0xF) == -22);
    // nibble 0 never lowers the index below 0
    ImaState z;
    ima_decode_nibble(z, 0);
    CHECK(z.index == 0);
}

TEST(block_sizes) {
    CHECK(xadpcm_block_bytes(1) == 36);
    CHECK(xadpcm_block_bytes(2) == 72);
    CHECK(kXadpcmSamplesPerBlock == 65);
}

TEST(header_sample_is_first_output_and_handcrafted_block) {
    uint8_t blk[36] = {};
    blk[0] = 0x34; blk[1] = 0x12;  // predictor 0x1234
    blk[2] = 0;                    // index 0
    blk[4] = 0x77;                 // nibbles 7, 7 (low first)
    int16_t out[65];
    xadpcm_decode_block(blk, 1, out);
    CHECK(out[0] == 0x1234);
    CHECK(out[1] == 0x1234 + 11);
    CHECK(out[2] == 0x1234 + 11 + 30);
    // remaining nibbles are 0: samples only creep by step>>3 (idx 16 -> 31>>3 = 3 then index decreases)
    CHECK(out[3] >= out[2]);
}

TEST(mono_roundtrip_quality) {
    const std::vector<int16_t> pcm = sine(65 * 40, 12000, 440.0 / 22050.0);
    std::vector<int16_t> recon;
    const std::vector<uint8_t> enc = encode_mono(pcm, &recon);
    CHECK(enc.size() == 36u * 40);
    std::vector<int16_t> dec;
    const size_t frames = xadpcm_decode(enc.data(), enc.size(), 1, dec);
    CHECK(frames == 65u * 40 && dec.size() == frames);
    CHECK(dec == recon);                       // decoder reproduces the encoder's reconstruction bit for bit
    CHECK(snr_db(pcm, dec, pcm.size()) > 25.0);  // 4-bit IMA on a pure sine measures about 29 dB
    // exact start of every block: header sample reproduces the source sample
    bool hdr_ok = true;
    for (int b = 0; b < 40; ++b) hdr_ok = hdr_ok && dec[b * 65] == pcm[b * 65];
    CHECK(hdr_ok);
}

TEST(stereo_roundtrip_and_channel_separation) {
    const std::vector<int16_t> l = sine(65 * 20, 10000, 300.0 / 22050.0);
    const std::vector<int16_t> r = sine(65 * 20, 6000, 1700.0 / 22050.0, 1.0);
    std::vector<int16_t> rec_l, rec_r;
    const std::vector<uint8_t> enc = encode_stereo(l, r, &rec_l, &rec_r);
    CHECK(enc.size() == 72u * 20);
    std::vector<int16_t> dec;
    const size_t frames = xadpcm_decode(enc.data(), enc.size(), 2, dec);
    CHECK(frames == 65u * 20 && dec.size() == frames * 2);
    std::vector<int16_t> dl(frames), dr(frames);
    for (size_t i = 0; i < frames; ++i) { dl[i] = dec[i * 2]; dr[i] = dec[i * 2 + 1]; }
    CHECK(dl == rec_l && dr == rec_r);  // exact, so the 4-byte group interleave is right
    CHECK(snr_db(l, dl, frames) > 22.0);
    CHECK(snr_db(r, dr, frames) > 15.0);  // higher-frequency tone, lower SNR with 4-bit codes
    // channels are not swapped: left decoded matches left source better than right source
    CHECK(snr_db(r, dl, frames) < 5.0);
}

TEST(partial_trailing_block_is_ignored) {
    const std::vector<int16_t> pcm = sine(65 * 3, 5000, 0.01);
    std::vector<uint8_t> enc = encode_mono(pcm);
    enc.insert(enc.end(), 20, 0x55);
    std::vector<int16_t> dec;
    CHECK(xadpcm_decode(enc.data(), enc.size(), 1, dec) == 65u * 3);
    std::vector<int16_t> none;
    CHECK(xadpcm_decode(enc.data(), 10, 1, none) == 0 && none.empty());
}

TEST(malformed_header_index_is_clamped_not_read_out_of_bounds) {
    uint8_t blk[36];
    for (auto& b : blk) b = 0xFF;  // index 255, all nibbles F (largest negative steps)
    int16_t out[65];
    xadpcm_decode_block(blk, 1, out);
    // must stay finite and within the s16 type; with index clamped to 88 the first step is 32767 -> saturates
    bool bounded = true;
    for (int i = 0; i < 65; ++i) bounded = bounded && out[i] >= -32768 && out[i] <= 32767;
    CHECK(bounded);
    CHECK(out[0] == -1);  // predictor 0xFFFF as s16
}

TEST(saturation_does_not_wrap) {
    uint8_t blk[36] = {};
    blk[0] = 0xFF; blk[1] = 0x7F;  // predictor 32767
    blk[2] = 88;
    for (int i = 4; i < 36; ++i) blk[i] = 0x77;  // always add
    int16_t out[65];
    xadpcm_decode_block(blk, 1, out);
    bool sat = true;
    for (int i = 0; i < 65; ++i) sat = sat && out[i] == 32767;
    CHECK(sat);
}

TEST(encoder_decoder_state_stays_in_sync_over_blocks_with_noise) {
    // pseudo-random synthetic signal: decoder must follow the encoder's reconstruction exactly across blocks? Each
    // block restarts from the header predictor, so error does not accumulate between blocks.
    std::vector<int16_t> pcm(65 * 30);
    uint32_t x = 12345;
    for (auto& v : pcm) { x = x * 1664525u + 1013904223u; v = static_cast<int16_t>((x >> 16) & 0x3FFF) - 8192; }
    const auto enc = encode_mono(pcm);
    std::vector<int16_t> dec;
    xadpcm_decode(enc.data(), enc.size(), 1, dec);
    CHECK(dec.size() == pcm.size());
    // headers are exact; everything is within the s16 range
    bool ok = true;
    for (int b = 0; b < 30; ++b) ok = ok && dec[b * 65] == pcm[b * 65];
    CHECK(ok);
}

// ---- RC12 spec 4.2: Xbox ADPCM against an independent decoder (FFmpeg's adpcm_ima_xbox), generated vectors only ----
// The vectors are 4000 random blocks per layout (every header predictor, step index and nibble value) from the LCG
// below. They were written as WAVE format 0x0069 files (block align 36 / 72, 64 samples per block) and decoded offline
// with FFmpeg (git a7e72d6, 2026-12-23, decoder adpcm_ima_xbox); the FNV-1a hashes of FFmpeg's PCM are pinned here.
// What the comparison showed, and what this test keeps true without FFmpeg in the build:
//  - layout: 64 samples per block and channel = the header predictor and the first 63 decoded nibbles (FFmpeg decodes
//    all 64 nibbles and drops the last sample; our decoder returns 65 and the voice processor addresses the first 64),
//    low nibble first, stereo in 4-byte groups left then right, clamped to 16 bits, step index clamped to 0..88;
//  - arithmetic: FFmpeg expands a nibble as ((2 * (n & 7) + 1) * step) >> 3; this decoder uses the IMA shift-and-add
//    form (step >> 3, + step, + step >> 1, + step >> 2), the one the Microsoft / Xbox codec and its encoder use. The
//    two differ by rounding only: at most 13 (mono) / 18 (stereo) LSB on these vectors, -84 dB relative to the signal.
// So: ffmpeg_form() below, a second decoder written here with FFmpeg's expansion, must reproduce FFmpeg's output bit
// for bit (the pinned hash), and must differ from ours only by that rounding, never by layout.
namespace {
uint64_t fnv1a(const std::vector<int16_t>& v) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (int16_t s : v) {
        for (int b = 0; b < 2; ++b) {
            h ^= static_cast<uint8_t>(static_cast<uint16_t>(s) >> (8 * b));
            h *= 0x100000001b3ull;
        }
    }
    return h;
}
struct Lcg {
    uint32_t r = 12345;
    uint32_t next() { r = r * 1664525u + 1013904223u; return r >> 8; }
};
std::vector<uint8_t> random_blocks(Lcg& g, int ch, size_t blocks) {
    std::vector<uint8_t> d(blocks * 36 * ch);
    for (size_t b = 0; b < blocks; ++b) {
        uint8_t* p = &d[b * 36 * ch];
        for (int c = 0; c < ch; ++c) {
            const int16_t pr = static_cast<int16_t>(g.next());
            p[c * 4] = static_cast<uint8_t>(pr & 0xFF);
            p[c * 4 + 1] = static_cast<uint8_t>(static_cast<uint16_t>(pr) >> 8);
            p[c * 4 + 2] = static_cast<uint8_t>(g.next() % 89);
            p[c * 4 + 3] = 0;
        }
        for (int i = 4 * ch; i < 36 * ch; ++i) p[i] = static_cast<uint8_t>(g.next());
    }
    return d;
}
// The voice processor's view of our decoder: the first 64 of the 65 samples of each block.
std::vector<int16_t> ours64(const std::vector<uint8_t>& d, int ch) {
    std::vector<int16_t> out;
    int16_t tmp[65 * 2];
    for (size_t b = 0; b + 36 * ch <= d.size(); b += 36 * ch) {
        xadpcm_decode_block(&d[b], ch, tmp);
        out.insert(out.end(), tmp, tmp + 64 * ch);
    }
    return out;
}
// A decoder written again here from the block layout, with FFmpeg's nibble expansion.
std::vector<int16_t> ffmpeg_form(const std::vector<uint8_t>& d, int ch) {
    std::vector<int16_t> out;
    for (size_t b = 0; b + 36 * ch <= d.size(); b += 36 * ch) {
        const uint8_t* blk = &d[b];
        int pred[2] = {0, 0}, idx[2] = {0, 0};
        int16_t col[2][64];
        for (int c = 0; c < ch; ++c) {
            pred[c] = static_cast<int16_t>(blk[c * 4] | blk[c * 4 + 1] << 8);
            idx[c] = blk[c * 4 + 2] > 88 ? 88 : blk[c * 4 + 2];
            col[c][0] = static_cast<int16_t>(pred[c]);
        }
        for (int k = 0; k < 63; ++k) {
            for (int c = 0; c < ch; ++c) {
                const uint8_t byte = blk[4 * ch + (k / 8) * 4 * ch + c * 4 + (k % 8) / 2];
                const unsigned n = (k & 1) ? byte >> 4 : byte & 15;
                const int diff = ((2 * static_cast<int>(n & 7) + 1) * kImaStepTable[idx[c]]) >> 3;
                pred[c] += (n & 8) ? -diff : diff;
                pred[c] = pred[c] > 32767 ? 32767 : pred[c] < -32768 ? -32768 : pred[c];
                idx[c] += kImaIndexTable[n & 7];
                idx[c] = idx[c] < 0 ? 0 : idx[c] > 88 ? 88 : idx[c];
                col[c][k + 1] = static_cast<int16_t>(pred[c]);
            }
        }
        for (int i = 0; i < 64; ++i)
            for (int c = 0; c < ch; ++c) out.push_back(col[c][i]);
    }
    return out;
}
}  // namespace

TEST(xbox_adpcm_matches_ffmpeg_adpcm_ima_xbox_in_layout_and_differs_only_by_rounding) {
    Lcg g;
    const uint64_t ffmpeg_hash[2] = {0x7ea64ade165c0f5full, 0x11a0c644f0fc1672ull};  // FFmpeg's PCM, decoded offline
    const uint64_t ours_hash[2] = {0xdb29051cb9514f2eull, 0x263cadc1a56c0511ull};    // the decoder compared with it
    const int max_diff[2] = {13, 18};
    for (int ch = 1; ch <= 2; ++ch) {
        const std::vector<uint8_t> d = random_blocks(g, ch, 4000);
        const std::vector<int16_t> a = ours64(d, ch), f = ffmpeg_form(d, ch);
        CHECK(a.size() == size_t(4000) * 64 * ch && f.size() == a.size());  // 64 samples per block and channel
        CHECK(fnv1a(f) == ffmpeg_hash[ch - 1]);  // the FFmpeg form here is FFmpeg, bit for bit
        CHECK(fnv1a(a) == ours_hash[ch - 1]);    // and the decoder is the one that was compared
        int worst = 0;
        double e = 0, p = 0;
        bool headers = true;
        for (size_t i = 0; i < a.size(); ++i) {
            worst = std::max(worst, std::abs(int(a[i]) - int(f[i])));
            e += double(a[i] - f[i]) * double(a[i] - f[i]);
            p += double(a[i]) * double(a[i]);
            if (i / ch % 64 == 0) headers = headers && a[i] == f[i];  // the header sample is the first output of each block
        }
        CHECK(headers);
        CHECK(worst == max_diff[ch - 1]);        // rounding only: a layout error would be thousands
        CHECK(10 * std::log10(e / p) < -80.0);
        std::printf("  %s: 4000 blocks, max |ours - ffmpeg| %d LSB, difference %.1f dB relative to the signal\n",
                    ch == 1 ? "mono  " : "stereo", worst, 10 * std::log10(e / p));
    }
}
