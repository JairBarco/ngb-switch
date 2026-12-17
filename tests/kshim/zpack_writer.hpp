// SPDX-License-Identifier: GPL-3.0-or-later
// Test-only zpack container writer (the real one is tools/ngbtool/zpack.py) and synthetic data generators for the
// ZpackVfs tests and the decode microbench. Same format: docs/adr/0020-install-size.md "Container format".
#pragma once
#include <zstd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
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

// ---- zpack v2 (ADR 0034): test writer mirroring tools/ngbtool/zpack.py's packer rules, single thread ---------------

struct V2File {
    std::string path;  // below the game root
    std::string data;
};

// SHA-256 (the base table carries the base file's hash; a test writer needs it to match the container header).
inline std::string sha256(const std::string& msg) {
    static const uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
        0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
        0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
        0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
        0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
        0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
        0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::string m = msg;
    m += char(0x80);
    while (m.size() % 64 != 56) m += char(0);
    const uint64_t bits = uint64_t(msg.size()) * 8;
    for (int i = 7; i >= 0; --i) m += char(bits >> (8 * i));
    auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = uint32_t(uint8_t(m[off + 4 * i])) << 24 | uint32_t(uint8_t(m[off + 4 * i + 1])) << 16 |
                   uint32_t(uint8_t(m[off + 4 * i + 2])) << 8 | uint8_t(m[off + 4 * i + 3]);
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
            const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += hh;
    }
    std::string out;
    for (uint32_t v : h)
        for (int i = 3; i >= 0; --i) out += char(v >> (8 * i));
    return out;
}

// One decoded view of a v2 container for the editing helpers below (no validation).
struct V2Parts {
    std::string head;  // 96 bytes
    struct Ent {
        uint64_t off;
        uint32_t stored, crc;
        uint8_t kind, span;
        uint16_t slot;
        uint32_t blk;
    };
    std::vector<Ent> ents;
    struct Base {
        std::string path, sha;
        uint64_t size;
        uint8_t shift;
    };
    std::vector<Base> bases;
    std::string data;
    uint64_t data_off = 0;
};

inline uint64_t get_le(const std::string& s, size_t at, int n) {
    uint64_t v = 0;
    for (int i = n - 1; i >= 0; --i) v = v << 8 | uint8_t(s[at + i]);
    return v;
}

inline V2Parts parts_v2(const std::string& c) {
    V2Parts p;
    p.head = c.substr(0, 96);
    const uint32_t count = uint32_t(get_le(c, 12, 4));
    p.data_off = get_le(c, 24, 8);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t e = 96 + size_t(i) * 24;
        p.ents.push_back({get_le(c, e, 8), uint32_t(get_le(c, e + 8, 4)), uint32_t(get_le(c, e + 12, 4)),
                          uint8_t(c[e + 16]), uint8_t(c[e + 17]), uint16_t(get_le(c, e + 18, 2)),
                          uint32_t(get_le(c, e + 20, 4))});
    }
    size_t pos = 96 + size_t(count) * 24;
    for (uint32_t i = 0, n = uint32_t(get_le(c, 76, 2)); i < n; ++i) {
        V2Parts::Base b;
        b.size = get_le(c, pos, 8);
        b.sha = c.substr(pos + 8, 32);
        b.shift = uint8_t(c[pos + 40]);
        const size_t len = size_t(get_le(c, pos + 42, 2));
        b.path = c.substr(pos + 44, len);
        p.bases.push_back(b);
        pos += (44 + len + 7) & ~size_t(7);
    }
    p.data = c.substr(size_t(p.data_off));
    return p;
}

// Serialises parts back (offsets of stored blocks follow the new data offset), with every checksum recomputed.
inline std::string build_v2(V2Parts p) {
    using namespace ngb::kshim::zpack;
    std::string bt;
    for (const auto& b : p.bases) {
        std::string row(44, '\0');
        put64(row, 0, b.size);
        std::memcpy(&row[8], b.sha.data(), 32);
        row[40] = char(b.shift);
        put16(row, 42, uint16_t(b.path.size()));
        row += b.path;
        while (row.size() % 8) row += '\0';
        bt += row;
    }
    const uint64_t new_off = 96 + p.ents.size() * 24 + bt.size();
    std::string tbl(p.ents.size() * 24, '\0');
    for (size_t i = 0; i < p.ents.size(); ++i) {
        const auto& e = p.ents[i];
        const size_t at = i * 24;
        put64(tbl, at, e.kind == 3 ? e.off : e.off - p.data_off + new_off);
        put32(tbl, at + 8, e.stored);
        put32(tbl, at + 12, e.crc);
        tbl[at + 16] = char(e.kind);
        tbl[at + 17] = char(e.span);
        put16(tbl, at + 18, e.slot);
        put32(tbl, at + 20, e.blk);
    }
    std::string h = p.head;
    put64(h, 24, new_off);
    put32(h, 64, crc32(tbl.data(), tbl.size()));
    put32(h, 68, uint32_t(bt.size()));
    put32(h, 72, bt.empty() ? 0 : crc32(bt.data(), bt.size()));
    put16(h, 76, uint16_t(p.bases.size()));
    put32(h, 92, crc32(h.data(), 92));
    return h + tbl + bt + p.data;
}

// Recomputes the table, base table and header CRCs after a test edits fields in place.
inline void reseal_v2(std::string& c) {
    using namespace ngb::kshim::zpack;
    const uint32_t count = uint32_t(get_le(c, 12, 4)), bt_len = uint32_t(get_le(c, 68, 4));
    put32(c, 64, crc32(c.data() + 96, size_t(count) * 24));
    put32(c, 72, bt_len ? crc32(c.data() + 96 + size_t(count) * 24, bt_len) : 0);
    put32(c, 92, crc32(c.data(), 92));
}

// Rewrites one base-table row: `path`, and size, SHA-256 and shift of `base_container` (its header's). Reseals.
inline void retarget_base_v2(std::string& c, uint16_t slot, const std::string& path, const std::string& base_container) {
    V2Parts p = parts_v2(c);
    p.bases.at(slot).path = path;
    p.bases[slot].size = get_le(base_container, 16, 8);
    p.bases[slot].sha = base_container.substr(32, 32);
    p.bases[slot].shift = uint8_t(base_container[9]);
    c = build_v2(p);
}

// Packs `files` (in the given order, which is the order later files may use earlier ones as bases) as v2 containers
// at `level`. Same rules as tools/ngbtool/zpack.py (ADR 0034 section 5), single thread, FNV-1a chunk fingerprints.
inline std::map<std::string, std::string> pack_v2(const std::vector<V2File>& files, int level = 3, uint8_t shift = 17) {
    using namespace ngb::kshim::zpack;
    constexpr size_t kChunk = 2048;
    const size_t bs = size_t(1) << shift;
    struct Blk {
        size_t file, idx;
    };
    std::vector<Blk> blocks;                                           // id -> where
    std::unordered_map<uint64_t, size_t> chunk_index;                  // fingerprint -> first plain block id
    std::map<std::string, std::pair<size_t, size_t>> blk_index;        // block bytes -> (file, block)
    struct Info {
        std::string sha;
        uint64_t size;
    };
    std::vector<Info> info;
    std::map<std::string, std::string> out;
    auto fnv = [](const char* p, size_t n) {
        uint64_t h = 1469598103934665603ull;
        for (size_t i = 0; i < n; ++i) h = (h ^ uint8_t(p[i])) * 1099511628211ull;
        return h;
    };
    auto plain_encode = [&](const char* src, size_t len, std::string& stored, bool& raw) {
        std::vector<char> tmp(ZSTD_compressBound(len));
        const size_t n = level > 0 ? ZSTD_compress(tmp.data(), tmp.size(), src, len, level) : 0;
        raw = level <= 0 || ZSTD_isError(n) || n * 100 > len * 97;
        stored.assign(raw ? src : tmp.data(), raw ? len : n);
    };
    for (size_t fi = 0; fi < files.size(); ++fi) {
        const std::string& data = files[fi].data;
        const uint32_t count = uint32_t((data.size() + bs - 1) / bs);
        V2Parts p;
        std::map<std::string, int> seen;                               // block bytes -> first block here
        std::vector<std::string> row_base(count);                      // base path of a ref/dup row ("" none)
        std::vector<std::pair<std::string, size_t>> own_plain;
        for (uint32_t i = 0; i < count; ++i) {
            const size_t len = std::min(bs, data.size() - size_t(i) * bs);
            const std::string blk = data.substr(size_t(i) * bs, len);
            V2Parts::Ent e{};
            e.crc = crc32(blk.data(), len);
            auto sm = seen.find(blk);
            if (sm != seen.end()) {
                e = p.ents[size_t(sm->second)];
                row_base[i] = row_base[size_t(sm->second)];
                p.ents.push_back(e);
                continue;
            }
            seen[blk] = int(i);
            auto gd = blk_index.find(blk);
            if (gd != blk_index.end()) {
                e.kind = 3;
                e.blk = uint32_t(gd->second.second);
                row_base[i] = files[gd->second.first].path;
                p.ents.push_back(e);
                continue;
            }
            std::string stored;
            bool raw = false;
            plain_encode(blk.data(), len, stored, raw);
            const size_t id = blocks.size();
            blocks.push_back({fi, i});
            std::map<size_t, int> votes;
            std::vector<uint64_t> fps;
            for (size_t o = 0; o + kChunk <= len; o += kChunk) {
                const char* c = blk.data() + o;
                if (std::count(c, c + kChunk, c[0]) == long(kChunk)) continue;
                fps.push_back(fnv(c, kChunk));
            }
            for (uint64_t fp : fps) {
                auto it = chunk_index.find(fp);
                if (it != chunk_index.end()) ++votes[it->second];
            }
            size_t cand = size_t(-1);
            int best = 0;
            for (const auto& v : votes)
                if (v.second > best) best = v.second, cand = v.first;  // ids ascend: the lowest wins ties
            bool made_ref = false;
            if (best >= 2) {
                const Blk& cb = blocks[cand];
                const std::string& cd = files[cb.file].data;
                const size_t clen = std::min(bs, cd.size() - cb.idx * bs);
                std::vector<char> tmp(ZSTD_compressBound(len));
                ZSTD_CCtx* cc = ZSTD_createCCtx();
                ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, level > 0 ? level : 1);
                ZSTD_CCtx_refPrefix(cc, cd.data() + cb.idx * bs, clen);
                const size_t n = ZSTD_compress2(cc, tmp.data(), tmp.size(), blk.data(), len);
                ZSTD_freeCCtx(cc);
                if (!ZSTD_isError(n) && n < len && stored.size() - std::min(stored.size(), n) >= (bs >> 5) &&
                    stored.size() > n) {
                    e.kind = 2, e.span = 1, e.blk = uint32_t(cb.idx);
                    row_base[i] = files[cb.file].path;
                    stored.assign(tmp.data(), n);
                    made_ref = true;
                }
            }
            e.off = p.data.size();
            e.stored = uint32_t(stored.size());
            if (!made_ref) e.kind = raw ? 0 : 1;
            p.data += stored;
            p.ents.push_back(e);
            if (!made_ref) {
                blk_index.emplace(blk, std::make_pair(fi, size_t(i)));
                for (uint64_t fp : fps) chunk_index.emplace(fp, id);
            }
        }
        // base table: other files, sorted by path; own path = self reference
        std::set<std::string> others;
        for (uint32_t i = 0; i < count; ++i)
            if (p.ents[i].kind >= 2 && row_base[i] != files[fi].path) others.insert(row_base[i]);
        for (const std::string& bp : others) {
            size_t bi = 0;
            while (files[bi].path != bp) ++bi;
            p.bases.push_back({bp, info[bi].sha, info[bi].size, shift});
        }
        bool any = false;
        for (uint32_t i = 0; i < count; ++i) {
            if (p.ents[i].kind < 2) continue;
            any = true;
            p.ents[i].slot = row_base[i] == files[fi].path
                                 ? kSelfSlot
                                 : uint16_t(std::distance(others.begin(), others.find(row_base[i])));
        }
        std::string h(96, '\0');
        std::memcpy(&h[0], "NGBZ", 4);
        put16(h, 4, kVersion2);
        put16(h, 6, kHeaderSize);
        h[8] = char(kCodecZstd);
        h[9] = char(shift);
        put16(h, 10, any ? 1 : 0);
        put32(h, 12, count);
        put64(h, 16, data.size());
        const std::string sha = sha256(data);
        std::memcpy(&h[32], sha.data(), 32);
        put16(h, 78, kEntrySize2);
        p.head = h;
        p.data_off = 0;
        // entry offsets are relative to the data start here (data_off 0); build_v2 adds the real data offset
        out[files[fi].path] = build_v2(p);
        info.push_back({sha, data.size()});
    }
    return out;
}

}  // namespace zt
