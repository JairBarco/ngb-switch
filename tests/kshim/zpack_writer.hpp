// SPDX-License-Identifier: GPL-3.0-or-later
// Test-only zpack container writer (the real one is tools/ngbtool/zpack.py) and synthetic data generators for the
// ZpackVfs tests and the decode microbench. Same format: docs/adr/0020-install-size.md "Container format".
#pragma once
#include <zstd.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "zpack_vfs.hpp"

namespace zt {

inline void put16(std::string& s, size_t at, uint16_t v) { s[at] = char(v), s[at + 1] = char(v >> 8); }
inline void put32(std::string& s, size_t at, uint32_t v) {
    for (int i = 0; i < 4; ++i) s[at + i] = char(v >> (8 * i));
}
inline void put64(std::string& s, size_t at, uint64_t v) {
    for (int i = 0; i < 8; ++i) s[at + i] = char(v >> (8 * i));
}

// Builds a container for `data`. level <= 0 stores every block raw. Identical blocks are not deduplicated here.
inline std::string pack(const std::string& data, int level = 3, uint8_t shift = 17) {
    using namespace ngb::kshim::zpack;
    const size_t bs = size_t(1) << shift;
    const uint32_t count = uint32_t((data.size() + bs - 1) / bs);
    std::string out(kHeaderSize + size_t(count) * kEntrySize, '\0');
    std::string body;
    std::vector<char> tmp(ZSTD_compressBound(bs));
    for (uint32_t i = 0; i < count; ++i) {
        const size_t len = std::min(bs, data.size() - size_t(i) * bs);
        const char* src = data.data() + size_t(i) * bs;
        size_t n = level > 0 ? ZSTD_compress(tmp.data(), tmp.size(), src, len, level) : 0;
        const bool raw = level <= 0 || ZSTD_isError(n) || n * 100 > len * 97;
        const size_t e = kHeaderSize + size_t(i) * kEntrySize;
        put64(out, e, out.size() + body.size());
        put32(out, e + 8, uint32_t(raw ? len : n) | (raw ? kRawFlag : 0));
        put32(out, e + 12, crc32(src, len));
        body.append(raw ? src : tmp.data(), raw ? len : n);
    }
    const size_t data_off = out.size();
    std::memcpy(&out[0], "NGBZ", 4);
    put16(out, 4, kVersion);
    put16(out, 6, kHeaderSize);
    out[8] = char(kCodecZstd);
    out[9] = char(shift);
    put32(out, 12, count);
    put64(out, 16, data.size());
    put64(out, 24, data_off);
    // bytes 32..63 (SHA-256 of the original) are informational for the runtime; left zero here
    put32(out, 64, crc32(out.data() + kHeaderSize, size_t(count) * kEntrySize));
    put32(out, 92, crc32(out.data(), 92));
    return out + body;
}

// Recomputes the table and header CRCs after a test edits fields, so the edit itself is what gets rejected.
inline void reseal(std::string& c) {
    using namespace ngb::kshim::zpack;
    uint32_t count = 0;
    std::memcpy(&count, c.data() + 12, 4);
    if (c.size() >= kHeaderSize + size_t(count) * kEntrySize)
        put32(c, 64, crc32(c.data() + kHeaderSize, size_t(count) * kEntrySize));
    put32(c, 92, crc32(c.data(), 92));
}

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 1) {}
    uint64_t next() {
        s ^= s << 13, s ^= s >> 7, s ^= s << 17;
        return s;
    }
};

// kind: 'z' zeros, 'r' random (incompressible), 't' compressible records, 'm' a mix of 4 KiB chunks of all three
// plus low-entropy bytes, tuned to land near the 0.6 to 0.9 ratios ADR 0020 measured (synthetic, not game data).
inline std::string synth(size_t n, char kind, uint64_t seed = 1) {
    Rng r(seed);
    std::string s(n, '\0');
    if (kind == 'z') return s;
    for (size_t i = 0; i < n;) {
        const size_t chunk = std::min<size_t>(4096, n - i);
        char k = kind;
        if (kind == 'm') {
            const uint64_t pick = r.next() % 10;
            k = pick < 3 ? 'r' : pick < 6 ? 'l' : pick < 9 ? 't' : 'z';
        }
        for (size_t j = 0; j < chunk; ++j) {
            switch (k) {
                case 'r': s[i + j] = char(r.next()); break;
                case 'l': s[i + j] = char("ABCDEFGHIJKLMNOP"[r.next() & 15]); break;
                case 't': s[i + j] = char("record "[j % 7] + ((j / 64) % 3)) ^ char(j % 251 == 0 ? r.next() : 0);
                          break;
                default: s[i + j] = 0; break;
            }
        }
        i += chunk;
    }
    return s;
}

}  // namespace zt
