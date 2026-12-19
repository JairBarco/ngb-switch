// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: small hashing helpers (SHA-256, CRC-32, FNV-1a 64) written for this project from the public
// algorithm definitions (FIPS 180-4 for SHA-256; the IEEE 802.3 reflected polynomial 0xEDB88320 for CRC-32;
// FNV-1a from http://www.isthe.com/chongo/tech/comp/fnv/). No third-party code.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace ngb::gfx {

using Sha256Digest = std::array<std::uint8_t, 32>;

class Sha256 {
public:
    Sha256();
    void update(const void* data, std::size_t len);
    void update(const std::string& s) { update(s.data(), s.size()); }
    // Length-prefixed field: makes concatenations unambiguous ("ab"+"c" != "a"+"bc").
    void field(const std::string& s);
    void field_u64(std::uint64_t v);
    Sha256Digest finish();

private:
    void block(const std::uint8_t* p);
    std::uint32_t h_[8];
    std::uint8_t buf_[64];
    std::size_t buf_len_ = 0;
    std::uint64_t total_ = 0;
};

Sha256Digest sha256(const void* data, std::size_t len);
std::string to_hex(const std::uint8_t* p, std::size_t n);

std::uint32_t crc32(const void* data, std::size_t len, std::uint32_t seed = 0);
std::uint64_t fnv1a64(const void* data, std::size_t len, std::uint64_t seed = 0xcbf29ce484222325ull);
// Final avalanche for 64-bit hashes used in open-addressing tables (splitmix64 finaliser).
// Fast content hash for large buffers (texture source bytes, checked once per frame per texture): four independent
// 64-bit multiply-rotate lanes over 32-byte blocks, then a full mix. Several times faster than fnv1a64, which works a
// byte at a time. Not cryptographic; 64-bit identity for caches only.
std::uint64_t hash64_fast(const void* data, std::size_t len, std::uint64_t seed = 0);
std::uint64_t mix64(std::uint64_t x);
// Content hash for the per-frame texture re-hash (PERF-17): on AArch64 with the AES extension (Cortex-A57 and Apple
// cores) eight independent 128-bit AES-round lanes over 128-byte blocks (one AESE+AESMC per 16 bytes), folded and
// mixed; elsewhere it is hash64_fast. Each round is a bijection of the lane state for a fixed input block, so any
// change confined to one block always changes its lane; two or more changed blocks collide with probability ~2^-64.
// Values differ between the two paths and between hosts: use it as an in-process identity only, never persist it.
// Not cryptographic.
std::uint64_t hash64_wide(const void* data, std::size_t len, std::uint64_t seed = 0);
// Sampled content hash: the first 32 bytes of every KiB of [data, data + len) (fewer at the end), mixed with len. For
// the render-target check (Kelvin): a CPU upload into a surface changes far more than the sampled bytes. Each sampled
// chunk feeds one of eight independent lanes (AES rounds where hash64_wide has them, multiply-rotate lanes elsewhere),
// so the cost is the memory reads, not a dependent chain of one finaliser per KiB. Any change to one sampled chunk
// changes the value; bytes outside the samples never do. In-process identity only, never persist it.
std::uint64_t hash64_sparse(const void* data, std::size_t len);

// 128-bit persistent key (first 16 bytes of SHA-256). Used for on-disk cache records.
struct Key128 {
    std::uint64_t lo = 0, hi = 0;
    bool operator==(const Key128& o) const { return lo == o.lo && hi == o.hi; }
    bool operator!=(const Key128& o) const { return !(*this == o); }
    bool operator<(const Key128& o) const { return hi != o.hi ? hi < o.hi : lo < o.lo; }
};
Key128 key128(const void* data, std::size_t len);
struct Key128Hash {
    std::size_t operator()(const Key128& k) const { return static_cast<std::size_t>(mix64(k.lo ^ (k.hi * 0x9e3779b97f4a7c15ull))); }
};

// Deterministic PRNG for tests and synthetic traces (xorshift64*; not for security).
class Rng {
public:
    explicit Rng(std::uint64_t seed) : s_(seed ? seed : 0x9e3779b97f4a7c15ull) {}
    std::uint64_t next() {
        s_ ^= s_ >> 12; s_ ^= s_ << 25; s_ ^= s_ >> 27;
        return s_ * 0x2545F4914F6CDD1Dull;
    }
    double uniform() { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }  // [0,1)
    double uniform(double a, double b) { return a + (b - a) * uniform(); }
    int range(int lo, int hi_inclusive) { return lo + static_cast<int>(next() % static_cast<std::uint64_t>(hi_inclusive - lo + 1)); }
    double normal(double mean, double sd);  // Box-Muller

private:
    std::uint64_t s_;
};

}  // namespace ngb::gfx
