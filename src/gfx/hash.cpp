// SPDX-License-Identifier: GPL-3.0-or-later
#include "hash.hpp"
#if defined(__aarch64__) && defined(__ARM_FEATURE_AES) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include <cmath>
#include <cstring>

namespace ngb::gfx {

namespace {
constexpr std::uint32_t kK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
inline std::uint32_t rotr(std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
}  // namespace

Sha256::Sha256() {
    const std::uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::memcpy(h_, init, sizeof(h_));
}

void Sha256::block(const std::uint8_t* p) {
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = (std::uint32_t(p[4 * i]) << 24) | (std::uint32_t(p[4 * i + 1]) << 16) |
               (std::uint32_t(p[4 * i + 2]) << 8) | std::uint32_t(p[4 * i + 3]);
    for (int i = 16; i < 64; ++i) {
        std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; ++i) {
        std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        std::uint32_t ch = (e & f) ^ (~e & g);
        std::uint32_t t1 = h + S1 + ch + kK[i] + w[i];
        std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        std::uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
        std::uint32_t t2 = S0 + mj;
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
}

void Sha256::update(const void* data, std::size_t len) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    total_ += len;
    while (len > 0) {
        std::size_t n = 64 - buf_len_;
        if (n > len) n = len;
        std::memcpy(buf_ + buf_len_, p, n);
        buf_len_ += n; p += n; len -= n;
        if (buf_len_ == 64) { block(buf_); buf_len_ = 0; }
    }
}

void Sha256::field(const std::string& s) {
    field_u64(s.size());
    update(s);
}

void Sha256::field_u64(std::uint64_t v) {
    std::uint8_t b[8];
    for (int i = 0; i < 8; ++i) b[i] = static_cast<std::uint8_t>(v >> (8 * i));
    update(b, 8);
}

Sha256Digest Sha256::finish() {
    std::uint64_t bits = total_ * 8;
    std::uint8_t pad = 0x80;
    update(&pad, 1);
    std::uint8_t zero = 0;
    while (buf_len_ != 56) update(&zero, 1);
    std::uint8_t len_be[8];
    for (int i = 0; i < 8; ++i) len_be[i] = static_cast<std::uint8_t>(bits >> (56 - 8 * i));
    update(len_be, 8);
    Sha256Digest out{};
    for (int i = 0; i < 8; ++i) {
        out[4 * i] = static_cast<std::uint8_t>(h_[i] >> 24);
        out[4 * i + 1] = static_cast<std::uint8_t>(h_[i] >> 16);
        out[4 * i + 2] = static_cast<std::uint8_t>(h_[i] >> 8);
        out[4 * i + 3] = static_cast<std::uint8_t>(h_[i]);
    }
    return out;
}

Sha256Digest sha256(const void* data, std::size_t len) {
    Sha256 s;
    s.update(data, len);
    return s.finish();
}

std::string to_hex(const std::uint8_t* p, std::size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i) { s.push_back(d[p[i] >> 4]); s.push_back(d[p[i] & 15]); }
    return s;
}

std::uint32_t crc32(const void* data, std::size_t len, std::uint32_t seed) {
    static std::uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    std::uint32_t c = ~seed;
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < len; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}

std::uint64_t fnv1a64(const void* data, std::size_t len, std::uint64_t seed) {
    std::uint64_t h = seed;
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < len; ++i) { h ^= p[i]; h *= 0x100000001b3ull; }
    return h;
}

namespace {
inline std::uint64_t rotl64(std::uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
inline std::uint64_t load64(const std::uint8_t* p) {
    std::uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}
constexpr std::uint64_t kM1 = 0x9e3779b97f4a7c15ull, kM2 = 0xc2b2ae3d27d4eb4full, kM3 = 0x165667b19e3779f9ull;
inline std::uint64_t lane(std::uint64_t acc, std::uint64_t v) { return rotl64(acc + v * kM2, 31) * kM1; }
}  // namespace

std::uint64_t hash64_fast(const void* data, std::size_t len, std::uint64_t seed) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    std::uint64_t a = seed + kM1 + kM2, b = seed + kM2, c = seed, d = seed - kM1;
    std::size_t i = 0;
    for (; i + 32 <= len; i += 32) {
        a = lane(a, load64(p + i));
        b = lane(b, load64(p + i + 8));
        c = lane(c, load64(p + i + 16));
        d = lane(d, load64(p + i + 24));
    }
    std::uint64_t h = rotl64(a, 1) + rotl64(b, 7) + rotl64(c, 12) + rotl64(d, 18) + static_cast<std::uint64_t>(len) * kM3;
    for (; i + 8 <= len; i += 8) h = rotl64(h ^ lane(0, load64(p + i)), 27) * kM1 + kM3;
    for (; i < len; ++i) h = rotl64(h ^ (p[i] * kM3), 11) * kM1;
    return mix64(h);
}

#if defined(__aarch64__) && defined(__ARM_FEATURE_AES) && defined(__ARM_NEON)
std::uint64_t hash64_wide(const void* data, std::size_t len, std::uint64_t seed) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    uint8x16_t acc[8];
    for (int i = 0; i < 8; ++i)
        acc[i] = vreinterpretq_u8_u64(vcombine_u64(vcreate_u64(seed + kM1 * static_cast<std::uint64_t>(2 * i + 1)),
                                                   vcreate_u64(kM2 ^ kM3 * static_cast<std::uint64_t>(i + 1))));
    std::size_t i = 0;
    for (; i + 128 <= len; i += 128) {
        for (int j = 0; j < 8; ++j) acc[j] = vaesmcq_u8(vaeseq_u8(acc[j], vld1q_u8(p + i + 16 * j)));
    }
    for (int j = 0; i + 16 <= len; i += 16, j = (j + 1) & 7) acc[j] = vaesmcq_u8(vaeseq_u8(acc[j], vld1q_u8(p + i)));
    if (i < len) {
        std::uint8_t tail[16] = {0};
        std::memcpy(tail, p + i, len - i);
        acc[7] = vaesmcq_u8(vaeseq_u8(acc[7], vld1q_u8(tail)));
    }
    uint8x16_t f = vreinterpretq_u8_u64(vcombine_u64(vcreate_u64(static_cast<std::uint64_t>(len)), vcreate_u64(kM3)));
    for (int j = 0; j < 8; ++j) f = vaesmcq_u8(vaeseq_u8(f, acc[j]));
    f = vaesmcq_u8(vaeseq_u8(f, vreinterpretq_u8_u64(vdupq_n_u64(kM1))));
    f = vaeseq_u8(f, vreinterpretq_u8_u64(vdupq_n_u64(kM2)));
    const uint64x2_t v = vreinterpretq_u64_u8(f);
    return mix64(vgetq_lane_u64(v, 0) ^ rotl64(vgetq_lane_u64(v, 1), 32));
}
#else
std::uint64_t hash64_wide(const void* data, std::size_t len, std::uint64_t seed) { return hash64_fast(data, len, seed); }
#endif

namespace {
constexpr std::size_t kSparseStride = 1024, kSparseChunk = 32;
// The sampled chunk at offset o, zero-padded to 32 bytes when the buffer ends inside it.
inline const std::uint8_t* sparse_chunk(const std::uint8_t* p, std::size_t len, std::size_t o, std::uint8_t* tail) {
    if (len - o >= kSparseChunk) return p + o;
    std::memset(tail, 0, kSparseChunk);
    std::memcpy(tail, p + o, len - o);
    return tail;
}
}  // namespace

#if defined(__aarch64__) && defined(__ARM_FEATURE_AES) && defined(__ARM_NEON)
std::uint64_t hash64_sparse(const void* data, std::size_t len) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    uint8x16_t acc[8];
    for (int i = 0; i < 8; ++i)
        acc[i] = vreinterpretq_u8_u64(vcombine_u64(vcreate_u64(kM1 * static_cast<std::uint64_t>(2 * i + 1)),
                                                   vcreate_u64(kM3 ^ kM2 * static_cast<std::uint64_t>(i + 1))));
    std::size_t o = 0;
    // Four KiB per round: chunk k of the round feeds lanes 2k and 2k + 1 (no dependency between chunks of one round).
    for (; o + 4 * kSparseStride <= len; o += 4 * kSparseStride)
        for (int k = 0; k < 4; ++k) {
            const std::uint8_t* q = p + o + kSparseStride * static_cast<std::size_t>(k);
            acc[2 * k] = vaesmcq_u8(vaeseq_u8(acc[2 * k], vld1q_u8(q)));
            acc[2 * k + 1] = vaesmcq_u8(vaeseq_u8(acc[2 * k + 1], vld1q_u8(q + 16)));
        }
    std::uint8_t tail[kSparseChunk];
    for (int k = 0; o < len; o += kSparseStride, ++k) {
        const std::uint8_t* q = sparse_chunk(p, len, o, tail);
        acc[2 * k] = vaesmcq_u8(vaeseq_u8(acc[2 * k], vld1q_u8(q)));
        acc[2 * k + 1] = vaesmcq_u8(vaeseq_u8(acc[2 * k + 1], vld1q_u8(q + 16)));
    }
    uint8x16_t f = vreinterpretq_u8_u64(vcombine_u64(vcreate_u64(static_cast<std::uint64_t>(len)), vcreate_u64(kM1)));
    for (int j = 0; j < 8; ++j) f = vaesmcq_u8(vaeseq_u8(f, acc[j]));
    f = vaesmcq_u8(vaeseq_u8(f, vreinterpretq_u8_u64(vdupq_n_u64(kM2))));
    f = vaeseq_u8(f, vreinterpretq_u8_u64(vdupq_n_u64(kM3)));
    const uint64x2_t v = vreinterpretq_u64_u8(f);
    return mix64(vgetq_lane_u64(v, 0) ^ rotl64(vgetq_lane_u64(v, 1), 32));
}
#else
std::uint64_t hash64_sparse(const void* data, std::size_t len) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    std::uint64_t acc[8];
    for (int i = 0; i < 8; ++i) acc[i] = kM1 * static_cast<std::uint64_t>(2 * i + 1) ^ kM3;
    std::uint8_t tail[kSparseChunk];
    // Chunk k feeds lanes 4 (k & 1) .. 4 (k & 1) + 3, one 8-byte word each.
    for (std::size_t o = 0, k = 0; o < len; o += kSparseStride, ++k) {
        const std::uint8_t* q = sparse_chunk(p, len, o, tail);
        std::uint64_t* a = acc + 4 * (k & 1);
        for (int w = 0; w < 4; ++w) a[w] = lane(a[w], load64(q + 8 * w));
    }
    std::uint64_t h = static_cast<std::uint64_t>(len) * kM3;
    for (int i = 0; i < 8; ++i) h = rotl64(h ^ acc[i], 27) * kM1 + kM2;
    return mix64(h);
}
#endif

std::uint64_t mix64(std::uint64_t x) {
    x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27; x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x;
}

Key128 key128(const void* data, std::size_t len) {
    Sha256Digest d = sha256(data, len);
    Key128 k;
    for (int i = 0; i < 8; ++i) k.lo |= std::uint64_t(d[i]) << (8 * i);
    for (int i = 0; i < 8; ++i) k.hi |= std::uint64_t(d[8 + i]) << (8 * i);
    return k;
}

double Rng::normal(double mean, double sd) {
    double u1 = uniform();
    double u2 = uniform();
    if (u1 < 1e-300) u1 = 1e-300;
    return mean + sd * std::sqrt(-2.0 * std::log(u1)) * std::cos(6.283185307179586 * u2);
}

}  // namespace ngb::gfx
