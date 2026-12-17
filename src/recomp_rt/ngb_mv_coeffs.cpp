// SPDX-License-Identifier: GPL-3.0-or-later
// Movie kernel: MPEG-1 block coefficient decode with dequantisation and prescale (ADR 0037), and its hooks.
//
// The variable-length codes are those of ISO/IEC 11172-2 Annex B (dct_coeff_first / dct_coeff_next, escape,
// end of block; dct_dc_size through the caller's own table). The arithmetic is described in ngb_mv_kernels.h.
//
// The hooked intra-block function's contract (cdecl, two pointer arguments; local behaviour notes, our own words):
//   a0  decoder: +0 bit window (consumed bits shifted out), +4 next word, +8 bits of the current word consumed,
//       +0xC next word to load (big-endian), +0x2C zigzag-to-natural scan table (int8), +0x34 prescale floats
//   a1  block: +0..+0xC run, level, sign flag and code length (with sign) of the last long code or escape;
//       +0x10 cleared; +0x14 last natural index; +0x1C float block; +0x20 quantiser matrix (u8); +0x24 scale;
//       +0x28 pointer to the DC predictor; +0x2C dct_dc_size lookup (u8 by the window's top 10 bits:
//       size in the high nibble, code length in the low one)
// It decodes one intra block (DC differential, then AC codes to end of block), stores the dequantised, prescaled
// coefficients as floats at their natural positions (the block is not cleared here), writes the bit reader back,
// and returns minus the last natural index written (0 for a DC-only block), also left in a1+0x14. The DC uses a
// scale the game keeps in a variable (data.json name "mv_intra_dc_scale"). Its own argument slot a1 is scratch:
// it is left holding the DC predictor (DC-only block), the last signed dequantised value (last code short), or
// the last natural index (last code long or escape). One function entry, no calls.
#include "ngb_mv.hpp"
#include "ngb_mv_kernels.h"

#include <cstring>

namespace {

// ---- Annex B dct_coeff_next: code bits (without sign) as a string, run, level ----
struct Code {
    const char* bits;
    uint8_t run, level;
};
constexpr Code kCodes[] = {
    {"11", 0, 1},           {"011", 1, 1},          {"0100", 0, 2},         {"0101", 2, 1},
    {"00101", 0, 3},        {"00111", 3, 1},        {"00110", 4, 1},        {"000110", 1, 2},
    {"000111", 5, 1},       {"000101", 6, 1},       {"000100", 7, 1},       {"0000110", 0, 4},
    {"0000100", 2, 2},      {"0000111", 8, 1},      {"0000101", 9, 1},      {"00100110", 0, 5},
    {"00100001", 0, 6},     {"00100101", 1, 3},     {"00100100", 3, 2},     {"00100111", 10, 1},
    {"00100011", 11, 1},    {"00100010", 12, 1},    {"00100000", 13, 1},    {"0000001010", 0, 7},
    {"0000001100", 1, 4},   {"0000001011", 2, 3},   {"0000001111", 4, 2},   {"0000001001", 5, 2},
    {"0000001110", 14, 1},  {"0000001101", 15, 1},  {"0000001000", 16, 1},  {"000000011101", 0, 8},
    {"000000011000", 0, 9}, {"000000010011", 0, 10}, {"000000010000", 0, 11}, {"000000011011", 1, 5},
    {"000000010100", 2, 4}, {"000000011100", 3, 3}, {"000000010010", 4, 3}, {"000000011110", 6, 2},
    {"000000010101", 7, 2}, {"000000010001", 8, 2}, {"000000011111", 17, 1}, {"000000011010", 18, 1},
    {"000000011001", 19, 1}, {"000000010111", 20, 1}, {"000000010110", 21, 1},
    {"0000000011010", 0, 12}, {"0000000011001", 0, 13}, {"0000000011000", 0, 14}, {"0000000010111", 0, 15},
    {"0000000010110", 1, 6}, {"0000000010101", 1, 7}, {"0000000010100", 2, 5}, {"0000000010011", 3, 4},
    {"0000000010010", 5, 3}, {"0000000010001", 9, 2}, {"0000000010000", 10, 2}, {"0000000011111", 22, 1},
    {"0000000011110", 23, 1}, {"0000000011101", 24, 1}, {"0000000011100", 25, 1}, {"0000000011011", 26, 1},
    {"00000000011111", 0, 16}, {"00000000011110", 0, 17}, {"00000000011101", 0, 18}, {"00000000011100", 0, 19},
    {"00000000011011", 0, 20}, {"00000000011010", 0, 21}, {"00000000011001", 0, 22}, {"00000000011000", 0, 23},
    {"00000000010111", 0, 24}, {"00000000010110", 0, 25}, {"00000000010101", 0, 26}, {"00000000010100", 0, 27},
    {"00000000010011", 0, 28}, {"00000000010010", 0, 29}, {"00000000010001", 0, 30}, {"00000000010000", 0, 31},
    {"000000000011000", 0, 32}, {"000000000010111", 0, 33}, {"000000000010110", 0, 34},
    {"000000000010101", 0, 35}, {"000000000010100", 0, 36}, {"000000000010011", 0, 37},
    {"000000000010010", 0, 38}, {"000000000010001", 0, 39}, {"000000000010000", 0, 40},
    {"000000000011111", 1, 8}, {"000000000011110", 1, 9}, {"000000000011101", 1, 10}, {"000000000011100", 1, 11},
    {"000000000011011", 1, 12}, {"000000000011010", 1, 13}, {"000000000011001", 1, 14},
    {"0000000000010011", 1, 15}, {"0000000000010010", 1, 16}, {"0000000000010001", 1, 17},
    {"0000000000010000", 1, 18}, {"0000000000010100", 6, 3}, {"0000000000011010", 11, 2},
    {"0000000000011001", 12, 2}, {"0000000000011000", 13, 2}, {"0000000000010111", 14, 2},
    {"0000000000010110", 15, 2}, {"0000000000010101", 16, 2}, {"0000000000011111", 27, 1},
    {"0000000000011110", 28, 1}, {"0000000000011101", 29, 1}, {"0000000000011100", 30, 1},
    {"0000000000011011", 31, 1},
};

// Decoding tables, built once from kCodes. An entry packs run (6 bits), level (6 bits) and the code length
// without sign (5 bits); 0 = no code. Short codes (at most 8 bits, at most 4 leading zeros) by the window's top
// 8 bits; long codes (6 to 11 leading zeros) by the leading-zero count and the 4 bits after the first one.
inline uint32_t pack(unsigned run, unsigned level, unsigned len) { return run | level << 6 | len << 12; }
// The fast table: every code of at most 9 bits with its sign, and the end of block, by the window's top 10 bits:
// run (bits 0-5), level (6-11), bits taken with the sign (12-15), sign (16), kind (17: coefficient, 18: end of
// block); 0 sends the decoder to the slower path (long codes, escapes, invalid).
constexpr uint32_t kFastCoef = 1u << 17, kFastEob = 1u << 18;
// The two-symbol table: up to two short codes, each 12 bits (run 0-3, level 4-6, sign 7, bits with the sign 8-11),
// then the number of codes (24-25), an end of block after them (26) and the bits the entry takes (27-31); 0 sends
// the decoder to the one-code path (long codes, escapes, invalid).
constexpr uint32_t kTwoEob = 1u << 26;
struct Tables {
    uint32_t shrt[256] = {};
    uint32_t lng[12][16] = {};
    uint32_t fast[1024] = {};
    uint32_t two[4096] = {};
    Tables() {
        for (const Code& c : kCodes) {
            const unsigned len = unsigned(std::strlen(c.bits));
            uint32_t v = 0;
            for (unsigned i = 0; i < len; ++i) v = v << 1 | uint32_t(c.bits[i] == '1');
            if (len <= 8) {
                const unsigned lo = v << (8 - len), n = 1u << (8 - len);
                for (unsigned i = 0; i < n; ++i) shrt[lo + i] = pack(c.run, c.level, len);
            } else {
                unsigned lz = 0;
                while (c.bits[lz] == '0') ++lz;
                const unsigned tail = len - lz - 1;  // bits after the first one: 3 (10-bit codes) or 4
                const unsigned low = v & ((1u << tail) - 1);
                const unsigned lo = low << (4 - tail), n = 1u << (4 - tail);
                for (unsigned i = 0; i < n; ++i) lng[lz][lo + i] = pack(c.run, c.level, len);
            }
            if (len + 1 <= 10) {
                for (unsigned sign = 0; sign < 2; ++sign) {
                    const unsigned code = (v << 1 | sign) << (10 - len - 1), n = 1u << (10 - len - 1);
                    for (unsigned i = 0; i < n; ++i)
                        fast[code + i] = c.run | c.level << 6 | (len + 1) << 12 | sign << 16 | kFastCoef;
                }
            }
        }
        for (unsigned i = 0; i < 256; ++i) fast[(2u << 8) | i] = 2u << 12 | kFastEob;  // '10'
        // The two-symbol table, by the window's top 12 bits: the short codes (at most 9 bits with sign) and the end
        // of block that lie whole in those bits, at most two coefficients, an end of block only last.
        for (uint32_t x = 0; x < 4096; ++x) {
            uint32_t e = 0, at = 0, nc = 0;
            for (;;) {
                const uint32_t left = 12 - at;
                const uint32_t f = fast[((x << at) & 0xFFFu) >> 2];
                const uint32_t nb = (f >> 12) & 15u;
                if (!(f & (kFastCoef | kFastEob)) || nb > left) break;
                if (f & kFastEob) {
                    e |= kTwoEob;
                    at += 2;
                    break;
                }
                e |= ((f & 63u) | ((f >> 6) & 7u) << 4 | ((f >> 16) & 1u) << 7 | nb << 8) << (12 * nc);
                at += nb;
                if (++nc == 2) break;
            }
            two[x] = (e || nc) ? e | nc << 24 | at << 27 : 0;
        }
    }
};
const Tables& tables() {
    static const Tables t;
    return t;
}

}  // namespace

namespace {

// One coefficient code at the reader (not end of block): run, magnitude, sign and the bits it takes (with sign).
// `first` selects dct_coeff_first ('1s' is run 0, level 1). Returns false on a code outside the table.
struct Sym {
    unsigned run, level, bits;
    bool neg, lng;  // lng: a long code (more than 9 bits with sign) or an escape
};
bool code(const Tables& t, uint32_t x, bool first, Sym& s) {
    if (first && (x >> 31)) {
        s = Sym{0, 1, 2, ((x >> 30) & 1u) != 0, false};
        return true;
    }
    const unsigned lz = x ? unsigned(__builtin_clz(x)) : 32u;
    uint32_t e;
    if (lz <= 4) {
        e = t.shrt[x >> 24];
    } else if (lz == 5) {  // escape: 6-bit run, 8- or 16-bit level
        const int32_t b1 = int8_t(uint8_t(x >> 12));
        int32_t lv;
        if (b1 & 0x7F) {
            lv = b1;
            s.bits = 20;
        } else {
            lv = int32_t(((x >> 4) & 0xFFu) | uint32_t(2 * b1));
            s.bits = 28;
        }
        s.run = (x >> 20) & 63u;
        s.neg = lv < 0;
        s.level = unsigned(s.neg ? -lv : lv);
        s.lng = true;
        return true;
    } else if (lz <= 11) {
        e = t.lng[lz][(x << (lz + 1)) >> 28];
    } else {
        return false;
    }
    if (!e) return false;
    const unsigned clen = e >> 12;
    s.run = e & 63u;
    s.level = (e >> 6) & 63u;
    s.neg = ((x >> (31 - clen)) & 1u) != 0;
    s.bits = clen + 1;
    s.lng = s.bits > 9;
    return true;
}

// Lambdas inlined whatever the compiler's budget: a closure left out of line keeps every captured local in memory.
#if defined(__GNUC__) || defined(__clang__)
#define NGB_MV_INLINE __attribute__((always_inline))
#else
#define NGB_MV_INLINE
#endif

inline uint32_t be32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

// The bit reader. The guest's reader (ngb_mv_kernels.h) is a function of the bits consumed: the stream is the
// current word's unconsumed bits, the next word, then the words in memory. This one keeps a 64-bit window over that
// stream, refilled a word at a time, and rebuilds the guest's state (cur, next, pos, ptr) where it
// is needed. Words past the end of the given memory read as the last word: a decode that ends inside the memory never
// looked at them (a peek of 32 bits never reaches past the word after the current one, which the guest has loaded),
// and one that ends past it is rejected, as the guest's reader would have read past `end`.
struct Reader {
    uint64_t buf;    // left-aligned; the bits past nb are zero
    uint32_t nb;     // valid bits in buf
    uint32_t used;   // bits consumed
    uint32_t load;   // the next memory word to load
    uint32_t last;   // the last memory word that may be loaded (words - 1, or 0 with no memory)
    const uint8_t* mem;
    uint32_t cur0, next0, pos0;

    // A word when 32 bits or fewer are left. A branch: the branch-free form measured slower on the M1 E-core (the
    // console proxy).
    void refill() {
        if (nb <= 32) {
            const uint32_t j = load < last ? load : last;
            buf |= uint64_t(be32(mem + 4 * size_t(j))) << (32 - nb);
            ++load;
            nb += 32;
        }
    }
    void skip(uint32_t n) {
        buf <<= n;
        nb -= n;
        used += n;
    }
    // Word k of the stream (k >= 1: the next word, then memory) and the guest's bit window after u bits.
    uint32_t word(uint32_t k) const { return k == 1 ? next0 : be32(mem + 4 * size_t(k - 2)); }
    uint32_t cur_at(uint32_t u) const {
        const uint32_t a = pos0 + u;
        return a >> 5 ? word(a >> 5) << (a & 31u) : cur0 << u;
    }
};

inline int32_t sar(uint32_t v, unsigned n) { return int32_t(v) >> n; }  // arithmetic, as the guest's sar

// The block decode both hooks share. Intra: the DC first, AC from dct_coeff_next, factor 2 * level. Inter (non-intra):
// the first code from dct_coeff_first at zigzag position run, factor 2 * level + 1.
template <bool kInter>
int decode_block(ngb_mv_bits* bits, const ngb_mv_block_in* in, ngb_mv_block_out* out) {
    const Tables& t = tables();
    const uint32_t pos0 = bits->pos, cur0 = bits->cur;
    if (pos0 >= 32) return 0;
    // Bits below the window: not a state the guest's own reader leaves (it only shifts zeros in).
    if (pos0 && (cur0 << (32 - pos0))) return 0;
    static const uint8_t kNoMemory[4] = {};
    const size_t avail = bits->end > bits->ptr ? size_t(bits->end - bits->ptr) : 0;
    const uint32_t words = avail / 4 > 0xFFFFu ? 0xFFFFu : uint32_t(avail / 4);
    Reader r;
    r.buf = uint64_t(cur0) << 32 | uint64_t(bits->next) << pos0;
    r.nb = 64 - pos0;
    r.used = 0;
    r.load = 0;
    r.last = words ? words - 1 : 0;
    r.mem = words ? bits->ptr : kNoMemory;
    r.cur0 = cur0;
    r.next0 = bits->next;
    r.pos0 = pos0;

    uint32_t count = 0;
    out->has_long = 0;
    const int8_t* scan = in->scan;
    const uint8_t* qmat = in->qmat;
    const uint32_t q = uint32_t(in->qscale);
    const uint8_t* pres = in->prescale;
    unsigned zz = 0;
    int32_t last = 0, last_v = 0;
    uint8_t* __restrict kn = out->n;
    float* __restrict kv = out->v;
    // One coefficient at zigzag position zz: dequantise, prescale, keep (stream order).
    auto apply = [&](uint32_t level, uint32_t neg) NGB_MV_INLINE -> bool {
        if (zz > 63) return false;
        const int32_t n = scan[zz];
        if (uint32_t(n) > 63u) return false;
        const uint32_t f = kInter ? 2u * level + 1u : 2u * level;
        const uint32_t v = (uint32_t(sar(f * qmat[n] * q, 4)) - 1u) | 1u;
        const int32_t sv = int32_t((v ^ (0u - neg)) + neg);
        float s;
        std::memcpy(&s, pres + 4 * n, 4);
        kn[count & 63u] = uint8_t(n);
        kv[count & 63u] = float(sv) * s;  // |sv| < 2^24: exact as a float; one rounding, as the x87's double product
        ++count;
        last = n;
        last_v = sv;
        return true;
    };
    auto record = [&](const Sym& s) NGB_MV_INLINE {
        out->has_long = 1;
        out->long_run = s.run;
        out->long_level = s.level;
        out->long_sign = s.neg ? 1u : 0u;
        out->long_len = s.bits;
    };
    if (!kInter) {
        // DC differential: the caller's dct_dc_size lookup, then the size bits (2.4.3.7). At most 30 bits, and the
        // window holds 64 - pos0 >= 33.
        const unsigned tdc = in->dc_size[r.buf >> 54], size = tdc >> 4, len = tdc & 15u;
        int32_t diff = 0;
        if (size) {
            const uint32_t d = uint32_t((r.buf << len) >> (64 - size));
            diff = (d >> (size - 1)) ? int32_t(d) : int32_t(d) - int32_t((1u << size) - 1);
        }
        r.skip(len + size);
        out->pred = int32_t(uint32_t(in->pred) + uint32_t(diff));
        out->scratch = out->pred;
        out->dc = float(double(out->pred) * double(in->dc_scale));
    } else {
        Sym s;
        if (!code(t, uint32_t(r.buf >> 32), true, s)) return 0;
        r.skip(s.bits);
        zz = s.run;
        if (!apply(s.level, s.neg)) return 0;
        record(s);  // the first code's fields are recorded whatever its length
        out->first_n = uint32_t(last);
    }
    // AC codes to end of block. Inter only: the guest's 9-bit windows (a window decodes every code with sign and
    // an end of block that fit whole in its 9 bits; a longer code or an escape takes a window of its own); `win` is
    // where the last window started, in bits consumed.
    uint32_t win = r.used;
    unsigned in_win = 0;
    bool last_long = false;
    for (;;) {
        r.refill();  // at least 33 bits: a whole code of up to 28 bits, or the 12 bits of a two-symbol lookup
        const uint32_t e = t.two[r.buf >> 52];
        if (__builtin_expect(e != 0, 1)) {
            // One or two short codes (bits 0-11, 12-23), then possibly the end of block.
            const uint32_t nc = (e >> 24) & 3u;
            uint32_t u = r.used, bad = 0;
            auto slot = [&](uint32_t sym) NGB_MV_INLINE {
                const uint32_t nb = (sym >> 8) & 15u;
                if (kInter) {
                    if (in_win && u + nb - win > 9) {
                        win = u;
                        in_win = 0;
                    }
                    ++in_win;
                }
                u += nb;
                zz += (sym & 15u) + 1;
                bad |= uint32_t(zz > 63);
                const uint32_t n = uint8_t(scan[zz & 63u]);
                bad |= uint32_t(n > 63);
                const uint32_t level = (sym >> 4) & 7u, neg = (sym >> 7) & 1u;
                const uint32_t f = kInter ? 2u * level + 1u : 2u * level;
                const uint32_t v = (uint32_t(sar(f * qmat[n & 63u] * q, 4)) - 1u) | 1u;
                const int32_t sv = int32_t((v ^ (0u - neg)) + neg);
                float sc;
                std::memcpy(&sc, pres + 4 * (n & 63u), 4);
                kn[count & 63u] = uint8_t(n);
                kv[count & 63u] = float(sv) * sc;  // as in apply
                ++count;
                last = int32_t(n);
                last_v = sv;
            };
            if (nc) {
                slot(e & 0xFFFu);
                if (nc == 2) slot((e >> 12) & 0xFFFu);
                if (bad) return 0;
                last_long = false;
            }
            r.skip(e >> 27);
            if (e & kTwoEob) {
                if (kInter && u + 2 - win > 9) {
                    win = u;
                    in_win = 0;
                }
                break;
            }
            continue;
        }
        Sym s;
        if (!code(t, uint32_t(r.buf >> 32), false, s)) return 0;
        r.skip(s.bits);
        zz += s.run + 1;
        if (!apply(s.level, s.neg)) return 0;
        record(s);
        last_long = true;
        if (kInter) {
            win = r.used;
            in_win = 0;
        }
    }
    // The guest loaded one word per 32 bits crossed: all of them must lie in the given memory.
    const uint32_t a = pos0 + r.used, k = a >> 5;
    if (k > words) return 0;
    if (kInter) out->scratch = in_win == 1 ? last_v : int32_t(r.cur_at(win));
    else if (count) out->scratch = last_long ? last : last_v;
    out->count = count;
    out->last = last;
    out->last_v = last_v;
    bits->cur = r.cur_at(r.used);
    bits->next = r.word(k + 1);
    bits->pos = a & 31u;
    bits->ptr += 4 * size_t(k);
    return 1;
}

}  // namespace

extern "C" int ngb_mv_intra_block(ngb_mv_bits* bits, const ngb_mv_block_in* in, ngb_mv_block_out* out) {
    return decode_block<false>(bits, in, out);
}

extern "C" int ngb_mv_inter_block(ngb_mv_bits* bits, const ngb_mv_block_in* in, ngb_mv_block_out* out) {
    return decode_block<true>(bits, in, out);
}

#ifndef NGB_MV_KERNEL_ONLY  // unit tests (tests/recomp_rt/test_mv.cpp) build the stage alone
namespace {

using ngb::mv::Call;

int s_intra_reentry = 0;

struct Span {
    uint32_t lo, hi;
};
bool meets(const Span& a, const Span& b) { return a.lo < b.hi && b.lo < a.hi; }

// Buffers checked once per set of pointers (the player cycles through a handful: six block buffers, three DC
// predictors): a direct-mapped memo of sets whose ranges and overlaps passed. Only the stream moves on every call;
// it is checked every time.
template <unsigned kWords>
struct Memo {
    struct Entry {
        uint32_t key[kWords];
        bool ok;
    };
    Entry e[16] = {};
    bool hit(const uint32_t* key) const {
        const Entry& x = e[(key[0] >> 8 ^ key[0]) & 15u];
        return x.ok && std::memcmp(x.key, key, sizeof x.key) == 0;
    }
    void put(const uint32_t* key) {
        Entry& x = e[(key[0] >> 8 ^ key[0]) & 15u];
        std::memcpy(x.key, key, sizeof x.key);
        x.ok = true;
    }
};

bool intra_try(Call& c) {
    uint32_t d, b;
    if (!c.arg(0, d) || !c.arg(1, b)) return c.no("args");
    uint32_t dc_scale_va;
    if (!Call::data("mv_intra_dc_scale", dc_scale_va) || !c.ptr(dc_scale_va, 4)) return c.no("binding");
    if (!c.ptr(d, 0x38) || !c.ptr(b, 0x30)) return c.no("args");
    const uint32_t pos = c.rd32(d + 8), wptr = c.rd32(d + 0xC), scan = c.rd32(d + 0x2C), pres = c.rd32(d + 0x34);
    const uint32_t blk = c.rd32(b + 0x1C), qm = c.rd32(b + 0x20), predp = c.rd32(b + 0x28), dct = c.rd32(b + 0x2C);
    if (pos >= 32) return c.no("state");
    // The stream: up to 64 words ahead (an intra block can take at most about 1.8 kbit); fewer near the end of RAM.
    uint32_t words = 64;
    while (words && !c.ptr(wptr, 4 * words)) words /= 2;
    if (!words) return c.no("range");
    constexpr unsigned kN = 13;
    const uint32_t va[kN] = {blk, predp, d, b, c.gpr[Call::ESP] + 8, scan, pres, qm, dct, dc_scale_va,
                             d + 0x10, b + 0x18, wptr};
    const uint32_t len[kN] = {256, 4, 0x10, 0x18, 4, 64, 256, 64, 1024, 4, 0x28, 0x18, 4 * words};
    // Outputs (block, predictor, reader state, block fields, the argument slot) must not meet one another or any
    // input the guest reads after writing them (its tables, the stream, the other fields of both structures).
    static Memo<10> memo;
    const uint32_t key[10] = {blk, predp, d, b, c.gpr[Call::ESP], scan, pres, qm, dct, dc_scale_va};
    uint32_t o[kN];
    const bool known = memo.hit(key);
    for (unsigned i = known ? kN - 1 : 0; i < kN; ++i)
        if (!c.canon(va[i], len[i], o[i])) return c.no("range");
    if (known) {
        for (unsigned i = 0; i < 5; ++i) c.canon(va[i], len[i], o[i]);
        for (unsigned i = 0; i < 5; ++i)
            if (meets(Span{o[i], o[i] + len[i]}, Span{o[kN - 1], o[kN - 1] + len[kN - 1]})) return c.no("overlap");
    } else {
        for (unsigned i = 0; i < 5; ++i)
            for (unsigned j = 0; j < kN; ++j)
                if (i != j && meets(Span{o[i], o[i] + len[i]}, Span{o[j], o[j] + len[j]})) return c.no("overlap");
        memo.put(key);
    }

    ngb_mv_bits bits{c.rd32(d), c.rd32(d + 4), pos, c.ptr(wptr, 4 * words), c.ptr(wptr, 4 * words) + 4 * words};
    const uint8_t* wbase = bits.ptr;
    ngb_mv_block_in in;
    in.dc_size = c.ptr(dct, 1024);
    in.scan = reinterpret_cast<const int8_t*>(c.ptr(scan, 64));
    in.qmat = c.ptr(qm, 64);
    in.qscale = int32_t(c.rd32(b + 0x24));
    in.prescale = c.ptr(pres, 256);
    in.pred = int32_t(c.rd32(predp));
    std::memcpy(&in.dc_scale, c.ptr(dc_scale_va, 4), 4);
    ngb_mv_block_out out;
    if (!ngb_mv_intra_block(&bits, &in, &out)) return c.no("stream");

    c.charge(1);
    c.will_write(predp, 4);
    c.will_write(blk, 256);
    c.will_write(b, 0x18);
    c.will_write(d, 0x10);
    c.will_write(c.gpr[Call::ESP] + 8, 4);
    uint8_t* blockp = c.ptr(blk, 256);
    std::memcpy(c.ptr(predp, 4), &out.pred, 4);
    std::memcpy(blockp, &out.dc, 4);
    for (uint32_t i = 0; i < out.count; ++i) std::memcpy(blockp + 4 * out.n[i], &out.v[i], 4);
    uint8_t* bf = c.ptr(b, 0x18);
    if (out.has_long) {
        const uint32_t l[4] = {out.long_run, out.long_level, out.long_sign, out.long_len};
        std::memcpy(bf, l, 16);
    }
    const uint32_t ret = uint32_t(-out.last);
    const uint32_t zero = 0;
    std::memcpy(bf + 0x10, &zero, 4);
    std::memcpy(bf + 0x14, &ret, 4);
    const uint32_t wnew = wptr + uint32_t(bits.ptr - wbase);
    const uint32_t st[4] = {bits.cur, bits.next, bits.pos, wnew};
    std::memcpy(c.ptr(d, 0x10), st, 16);
    std::memcpy(c.ptr(c.gpr[Call::ESP] + 8, 4), &out.scratch, 4);
    c.gpr[Call::EAX] = ret;
    c.gpr[Call::ECX] = d;
    c.gpr[Call::EDX] = bits.pos;
    c.gpr[Call::ESP] += 4;
    return true;
}

// The non-intra function: a0 decoder, a1 block as for intra. It clears the float block first, records the first
// code's run, level, sign and length in a1+0..+0xC and its natural index in a1+0x10, and returns the last natural
// index (negated unless it is the first one's), also left in a1+0x14. Its argument slots are scratch: a0's holds
// the bit window as the loop goes (or a value decoded in the window that ended the block), a1's the next word.
// eax the return value, ecx the next word, edx a1. One function entry, no calls.
int s_inter_reentry = 0;

bool inter_try(Call& c) {
    uint32_t d, b;
    if (!c.arg(0, d) || !c.arg(1, b)) return c.no("args");
    if (!c.ptr(d, 0x38) || !c.ptr(b, 0x28) || !c.ptr(c.gpr[Call::ESP] + 4, 8)) return c.no("args");
    const uint32_t pos = c.rd32(d + 8), wptr = c.rd32(d + 0xC), scan = c.rd32(d + 0x2C), pres = c.rd32(d + 0x34);
    const uint32_t blk = c.rd32(b + 0x1C), qm = c.rd32(b + 0x20);
    if (pos >= 32) return c.no("state");
    uint32_t words = 64;
    while (words && !c.ptr(wptr, 4 * words)) words /= 2;
    if (!words) return c.no("range");
    constexpr unsigned kN = 10;
    const uint32_t va[kN] = {blk, d, b, c.gpr[Call::ESP] + 4, scan, pres, qm, d + 0x10, b + 0x18, wptr};
    const uint32_t len[kN] = {256, 0x10, 0x18, 8, 64, 256, 64, 0x28, 0x10, 4 * words};
    static Memo<7> memo;
    const uint32_t key[7] = {blk, d, b, c.gpr[Call::ESP], scan, pres, qm};
    uint32_t o[kN];
    const bool known = memo.hit(key);
    for (unsigned i = known ? kN - 1 : 0; i < kN; ++i)
        if (!c.canon(va[i], len[i], o[i])) return c.no("range");
    if (known) {
        for (unsigned i = 0; i < 4; ++i) c.canon(va[i], len[i], o[i]);
        for (unsigned i = 0; i < 4; ++i)
            if (meets(Span{o[i], o[i] + len[i]}, Span{o[kN - 1], o[kN - 1] + len[kN - 1]})) return c.no("overlap");
    } else {
        for (unsigned i = 0; i < 4; ++i)
            for (unsigned j = 0; j < kN; ++j)
                if (i != j && meets(Span{o[i], o[i] + len[i]}, Span{o[j], o[j] + len[j]})) return c.no("overlap");
        memo.put(key);
    }

    ngb_mv_bits bits{c.rd32(d), c.rd32(d + 4), pos, c.ptr(wptr, 4 * words), c.ptr(wptr, 4 * words) + 4 * words};
    const uint8_t* wbase = bits.ptr;
    ngb_mv_block_in in{};
    in.scan = reinterpret_cast<const int8_t*>(c.ptr(scan, 64));
    in.qmat = c.ptr(qm, 64);
    in.qscale = int32_t(c.rd32(b + 0x24));
    in.prescale = c.ptr(pres, 256);
    ngb_mv_block_out out;
    if (!ngb_mv_inter_block(&bits, &in, &out)) return c.no("stream");

    c.charge(1);
    c.will_write(blk, 256);
    c.will_write(b, 0x18);
    c.will_write(d, 0x10);
    c.will_write(c.gpr[Call::ESP] + 4, 8);
    uint8_t* blockp = c.ptr(blk, 256);
    std::memset(blockp, 0, 256);
    for (uint32_t i = 0; i < out.count; ++i) std::memcpy(blockp + 4 * out.n[i], &out.v[i], 4);
    const uint32_t ret = uint32_t(out.last) == out.first_n ? uint32_t(out.last) : uint32_t(-out.last);
    const uint32_t f[6] = {out.long_run, out.long_level, out.long_sign, out.long_len, out.first_n, ret};
    std::memcpy(c.ptr(b, 0x18), f, 0x18);
    const uint32_t wnew = wptr + uint32_t(bits.ptr - wbase);
    const uint32_t st[4] = {bits.cur, bits.next, bits.pos, wnew};
    std::memcpy(c.ptr(d, 0x10), st, 16);
    const uint32_t slots[2] = {uint32_t(out.scratch), bits.next};
    std::memcpy(c.ptr(c.gpr[Call::ESP] + 4, 8), slots, 8);
    c.gpr[Call::EAX] = ret;
    c.gpr[Call::ECX] = bits.next;
    c.gpr[Call::EDX] = b;
    c.gpr[Call::ESP] += 4;
    return true;
}

}  // namespace

extern "C" int ngb_mv_intra_hook(void) {
    return ngb::mv::run<intra_try>(ngb::mv::kCoeffIntra, "MovieIntraBlock", &s_intra_reentry);
}

extern "C" int ngb_mv_inter_hook(void) {
    return ngb::mv::run<inter_try>(ngb::mv::kCoeffInter, "MovieInterBlock", &s_inter_reentry);
}
#endif
