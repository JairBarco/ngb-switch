// SPDX-License-Identifier: GPL-3.0-or-later
// Gate G1 of ADR 0037: the movie kernels (src/recomp_rt/ngb_mv_kernels.h) against independent references written
// from the description of each stage, on synthetic inputs only (random tables and planes, edge values). The NEON
// bodies are checked on AArch64 hosts, the portable bodies elsewhere.
#include "ngb_mv_kernels.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

int g_fail = 0;
uint64_t g_checks = 0;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        ++g_checks;                                                            \
        if (!(cond)) {                                                         \
            if (g_fail++ < 20) {                                               \
                std::fprintf(stderr, "%s:%d: ", __FILE__, __LINE__);           \
                std::fprintf(stderr, __VA_ARGS__);                             \
                std::fputc('\n', stderr);                                      \
            }                                                                  \
        }                                                                      \
    } while (0)

uint64_t g_rng = 0x9E3779B97F4A7C15ull;
uint32_t rnd() {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return uint32_t(g_rng >> 16);
}

// ---------------------------------------------------------------- colour conversion
// Reference: one pixel at a time, lane by lane, in plain integer arithmetic.
int16_t entry_lane(const uint8_t* tab, unsigned table, unsigned index, unsigned lane) {
    const uint8_t* e = tab + table * 0x800 + index * 8 + lane * 2;
    return int16_t(uint16_t(e[0] | (e[1] << 8)));
}

void colour_reference(const uint8_t* tab, const uint8_t* luma, long ls, const uint8_t* ca, long cas,
                      const uint8_t* cb, long cbs, uint8_t* dst, long row1, long adv, unsigned groups,
                      unsigned pairs) {
    for (unsigned p = 0; p < pairs; ++p)
        for (unsigned r = 0; r < 2; ++r)
            for (unsigned x = 0; x < groups * 16; ++x) {
                const unsigned c = x / 2;
                const uint8_t l = luma[long(2 * p + r) * ls + x];
                const uint8_t a = ca[long(p) * cas + c], b = cb[long(p) * cbs + c];
                for (unsigned i = 0; i < 4; ++i) {
                    int sum = entry_lane(tab, 1, a, i) + entry_lane(tab, 2, b, i) + entry_lane(tab, 0, l, i);
                    sum = int16_t(uint16_t(sum & 0xFFFF));  // 16-bit lanes wrap
                    int v = sum >> 6;                       // arithmetic shift
                    v = v < 0 ? 0 : v > 255 ? 255 : v;
                    dst[long(p) * adv + long(r) * row1 + 4 * x + i] = uint8_t(v);
                }
            }
}

void test_colour_case(unsigned groups, unsigned pairs, int table_kind) {
    std::vector<uint8_t> tab(0x1800);
    for (size_t i = 0; i < tab.size(); i += 2) {
        int16_t v;
        switch (table_kind) {
            case 0: v = int16_t(rnd()); break;                          // full range: wrap and saturation
            case 1: v = int16_t(int(rnd() % 24000) - 12000); break;     // no wrap, both saturation ends
            default: v = int16_t(int(rnd() % 4096) - 1024); break;      // mostly in range
        }
        tab[i] = uint8_t(v);
        tab[i + 1] = uint8_t(uint16_t(v) >> 8);
    }
    const long ls = long(groups * 16 + (rnd() % 3) * 16);
    const long cas = long(groups * 8 + (rnd() % 3) * 8), cbs = long(groups * 8 + (rnd() % 2) * 8);
    const long row1 = long(groups * 64 + (rnd() % 2) * 32), adv = row1 + long(groups * 64 + (rnd() % 2) * 64);
    std::vector<uint8_t> luma(size_t(ls) * 2 * pairs), ca(size_t(cas) * pairs), cb(size_t(cbs) * pairs);
    for (auto& v : luma) v = uint8_t(rnd());
    for (auto& v : ca) v = uint8_t(rnd());
    for (auto& v : cb) v = uint8_t(rnd());
    if (pairs > 1) {  // the edge indices
        luma[0] = 0;
        luma[1] = 255;
        ca[0] = 0;
        cb[0] = 255;
    }
    const size_t out_len = size_t(adv) * pairs + 64;
    std::vector<uint8_t> got(out_len, 0xA5), want(out_len, 0xA5);
    colour_reference(tab.data(), luma.data(), ls, ca.data(), cas, cb.data(), cbs, want.data(), row1, adv, groups,
                     pairs);
    ngb_mv_colour_job j;
    j.tab = tab.data();
    j.luma = luma.data();
    j.luma_stride = ls;
    j.ca = ca.data();
    j.ca_adv = cas;
    j.cb = cb.data();
    j.cb_adv = cbs;
    j.dst = got.data();
    j.dst_row1 = row1;
    j.dst_adv = adv;
    j.groups = groups;
    j.pairs = pairs;
    ngb_mv_colour(&j);
    size_t first = out_len;
    for (size_t i = 0; i < out_len; ++i)
        if (got[i] != want[i]) {
            first = i;
            break;
        }
    CHECK(first == out_len, "colour groups=%u pairs=%u tables=%d: byte %zu is %u, want %u (padding untouched)",
          groups, pairs, table_kind, first, first < out_len ? got[first] : 0, first < out_len ? want[first] : 0);
}

void test_colour() {
    for (int kind = 0; kind < 3; ++kind)
        for (unsigned groups : {1u, 2u, 5u, 40u})
            for (unsigned pairs : {1u, 2u, 7u}) test_colour_case(groups, pairs, kind);
    for (int i = 0; i < 40; ++i) test_colour_case(1 + rnd() % 48, 1 + rnd() % 12, int(rnd() % 3));
}

// ---------------------------------------------------------------- coefficient decode
// The test builds each stream from a list of symbols it chose, so the expected outputs come from the symbols, not
// from decoding: (run, level) pairs coded with the standard's table (written here as code -> (run, level), in the
// standard's order), the escape for anything else, end of block.
struct Vlc {
    const char* code;
    int run, level;
};
const Vlc kVlc[] = {
    {"11", 0, 1}, {"011", 1, 1}, {"0100", 0, 2}, {"0101", 2, 1}, {"00101", 0, 3}, {"00111", 3, 1}, {"00110", 4, 1},
    {"000110", 1, 2}, {"000111", 5, 1}, {"000101", 6, 1}, {"000100", 7, 1}, {"0000110", 0, 4}, {"0000100", 2, 2},
    {"0000111", 8, 1}, {"0000101", 9, 1}, {"00100110", 0, 5}, {"00100001", 0, 6}, {"00100101", 1, 3},
    {"00100100", 3, 2}, {"00100111", 10, 1}, {"00100011", 11, 1}, {"00100010", 12, 1}, {"00100000", 13, 1},
    {"0000001010", 0, 7}, {"0000001100", 1, 4}, {"0000001011", 2, 3}, {"0000001111", 4, 2}, {"0000001001", 5, 2},
    {"0000001110", 14, 1}, {"0000001101", 15, 1}, {"0000001000", 16, 1}, {"000000011101", 0, 8},
    {"000000011000", 0, 9}, {"000000010011", 0, 10}, {"000000010000", 0, 11}, {"000000011011", 1, 5},
    {"000000010100", 2, 4}, {"000000011100", 3, 3}, {"000000010010", 4, 3}, {"000000011110", 6, 2},
    {"000000010101", 7, 2}, {"000000010001", 8, 2}, {"000000011111", 17, 1}, {"000000011010", 18, 1},
    {"000000011001", 19, 1}, {"000000010111", 20, 1}, {"000000010110", 21, 1}, {"0000000011010", 0, 12},
    {"0000000011001", 0, 13}, {"0000000011000", 0, 14}, {"0000000010111", 0, 15}, {"0000000010110", 1, 6},
    {"0000000010101", 1, 7}, {"0000000010100", 2, 5}, {"0000000010011", 3, 4}, {"0000000010010", 5, 3},
    {"0000000010001", 9, 2}, {"0000000010000", 10, 2}, {"0000000011111", 22, 1}, {"0000000011110", 23, 1},
    {"0000000011101", 24, 1}, {"0000000011100", 25, 1}, {"0000000011011", 26, 1}, {"00000000011111", 0, 16},
    {"00000000011110", 0, 17}, {"00000000011101", 0, 18}, {"00000000011100", 0, 19}, {"00000000011011", 0, 20},
    {"00000000011010", 0, 21}, {"00000000011001", 0, 22}, {"00000000011000", 0, 23}, {"00000000010111", 0, 24},
    {"00000000010110", 0, 25}, {"00000000010101", 0, 26}, {"00000000010100", 0, 27}, {"00000000010011", 0, 28},
    {"00000000010010", 0, 29}, {"00000000010001", 0, 30}, {"00000000010000", 0, 31}, {"000000000011000", 0, 32},
    {"000000000010111", 0, 33}, {"000000000010110", 0, 34}, {"000000000010101", 0, 35},
    {"000000000010100", 0, 36}, {"000000000010011", 0, 37}, {"000000000010010", 0, 38},
    {"000000000010001", 0, 39}, {"000000000010000", 0, 40}, {"000000000011111", 1, 8}, {"000000000011110", 1, 9},
    {"000000000011101", 1, 10}, {"000000000011100", 1, 11}, {"000000000011011", 1, 12},
    {"000000000011010", 1, 13}, {"000000000011001", 1, 14}, {"0000000000010011", 1, 15},
    {"0000000000010010", 1, 16}, {"0000000000010001", 1, 17}, {"0000000000010000", 1, 18},
    {"0000000000010100", 6, 3}, {"0000000000011010", 11, 2}, {"0000000000011001", 12, 2},
    {"0000000000011000", 13, 2}, {"0000000000010111", 14, 2}, {"0000000000010110", 15, 2},
    {"0000000000010101", 16, 2}, {"0000000000011111", 27, 1}, {"0000000000011110", 28, 1},
    {"0000000000011101", 29, 1}, {"0000000000011100", 30, 1}, {"0000000000011011", 31, 1},
};
// dct_dc_size_luminance: size -> code.
const char* const kDcSize[] = {"100", "00", "01", "101", "110", "1110", "11110", "111110", "1111110"};

struct BitWriter {
    std::vector<uint8_t> bits;  // one bit per entry
    void put(const char* s) {
        for (; *s; ++s) bits.push_back(*s == '1');
    }
    void put(uint32_t v, unsigned n) {
        for (unsigned i = n; i-- > 0;) bits.push_back((v >> i) & 1u);
    }
    uint32_t word(size_t i) const {  // 32 bits from bit 32*i, zero past the end
        uint32_t w = 0;
        for (size_t b = 0; b < 32; ++b) w = w << 1 | (32 * i + b < bits.size() ? bits[32 * i + b] : 0u);
        return w;
    }
};

struct Sym {
    int run, level;  // level 0 = end of block
};

// One block: random DC (intra) or first code (inter), random symbols; checks every output against what the symbols
// mean, including the reader state and the guest's scratch slot.
void test_block_case(bool inter, int max_syms, bool force_escape) {
    BitWriter w;
    const unsigned pos0 = rnd() % 32;
    w.put(rnd(), pos0);  // already-consumed bits of the first word
    std::vector<uint8_t> dc_size(1024);
    for (unsigned i = 0; i < 1024; ++i) {
        for (unsigned sz = 0; sz < 9; ++sz) {
            const unsigned len = unsigned(std::strlen(kDcSize[sz]));
            unsigned code = 0;
            for (unsigned k = 0; k < len; ++k) code = code << 1 | unsigned(kDcSize[sz][k] == '1');
            if ((i >> (10 - len)) == code) dc_size[i] = uint8_t(sz << 4 | len);
        }
    }
    const unsigned size = inter ? 0 : rnd() % 9;
    if (!inter) w.put(kDcSize[size]);
    int diff = 0;
    if (size) {
        const uint32_t mag = (1u << (size - 1)) + rnd() % (1u << (size - 1));  // top bit set
        if (rnd() & 1) {
            diff = int(mag);
            w.put(mag, size);
        } else {
            diff = -int(mag);
            w.put(uint32_t(int(mag) * -1 + int((1u << size) - 1)), size);
        }
    }
    std::vector<Sym> syms;
    int zz = inter ? -1 : 0;  // inter: the first code lands at position run
    const int nsyms = inter ? 1 + int(rnd() % unsigned(max_syms + 1)) : int(rnd() % unsigned(max_syms + 1));
    for (int i = 0; i < nsyms && zz < 63; ++i) {
        Sym s{};
        const bool esc = force_escape || rnd() % 8 == 0;
        if (esc) {
            s.run = int(rnd() % unsigned(63 - zz));
            const int mags[] = {1 + int(rnd() % 127), 128 + int(rnd() % 128), 1 + int(rnd() % 40)};
            s.level = mags[rnd() % 3] * ((rnd() & 1) ? -1 : 1);
        } else {
            const Vlc& v = kVlc[rnd() % (sizeof kVlc / sizeof kVlc[0])];
            if (zz + v.run + 1 > 63) continue;
            s.run = v.run;
            s.level = v.level * ((rnd() & 1) ? -1 : 1);
        }
        zz += s.run + 1;
        syms.push_back(s);
    }
    // encode
    std::vector<int> is_long, nbits;
    for (size_t si = 0; si < syms.size(); ++si) {
        const Sym& s = syms[si];
        const size_t before = w.bits.size();
        const int mag = s.level < 0 ? -s.level : s.level;
        const Vlc* hit = nullptr;
        for (const Vlc& v : kVlc)
            if (v.run == s.run && v.level == mag) hit = &v;
        if (inter && si == 0 && s.run == 0 && mag == 1 && !force_escape) {  // dct_coeff_first's own code
            w.put("1");
            w.put(s.level < 0 ? 1u : 0u, 1);
            is_long.push_back(0);
        } else if (hit && !force_escape) {
            w.put(hit->code);
            w.put(s.level < 0 ? 1u : 0u, 1);
            is_long.push_back(std::strlen(hit->code) > 8 ? int(std::strlen(hit->code)) + 1 : 0);
        } else {
            w.put("000001");
            w.put(uint32_t(s.run), 6);
            if (mag < 128) {
                w.put(uint32_t(s.level) & 0xFFu, 8);
                is_long.push_back(20);
            } else {
                w.put(s.level > 0 ? 0x00u : 0x80u, 8);
                w.put(uint32_t(s.level) & 0xFFu, 8);
                is_long.push_back(28);
            }
        }
        nbits.push_back(int(w.bits.size() - before));
    }
    const size_t eob_at = w.bits.size();
    w.put("10");
    const size_t consumed = w.bits.size() - pos0;
    std::vector<uint8_t> mem;
    for (size_t i = 2; i < w.bits.size() / 32 + 4; ++i) {
        const uint32_t x = w.word(i);
        mem.push_back(uint8_t(x >> 24));
        mem.push_back(uint8_t(x >> 16));
        mem.push_back(uint8_t(x >> 8));
        mem.push_back(uint8_t(x));
    }
    // tables
    int8_t scan[64];
    for (int i = 0; i < 64; ++i) scan[i] = int8_t(i);
    for (int i = 63; i > 0; --i) std::swap(scan[i], scan[rnd() % unsigned(i + 1)]);
    uint8_t qmat[64];
    for (auto& q : qmat) q = uint8_t(1 + rnd() % 255);
    std::vector<uint8_t> pres(256);
    float fp[64];
    for (int i = 0; i < 64; ++i) {
        fp[i] = float(int(rnd() % 20000) - 10000) / 4096.0f;
        std::memcpy(&pres[4 * size_t(i)], &fp[i], 4);
    }
    ngb_mv_block_in in;
    in.dc_size = dc_size.data();
    in.scan = scan;
    in.qmat = qmat;
    in.qscale = int32_t(1 + rnd() % 31);
    in.prescale = pres.data();
    in.pred = int32_t(rnd() % 2048) - 1024;
    in.dc_scale = 0.125f * float(1 + rnd() % 64);
    const uint32_t w0 = w.word(0);
    ngb_mv_bits bits{w0 << pos0, w.word(1), pos0, mem.data(), mem.data() + mem.size()};
    ngb_mv_block_out out;
    const int ok = inter ? ngb_mv_inter_block(&bits, &in, &out) : ngb_mv_intra_block(&bits, &in, &out);
    CHECK(ok == 1, "block: decode failed (%zu symbols)", syms.size());
    if (!ok) return;
    // expected
    const int32_t pred = in.pred + diff;
    if (!inter) {
        CHECK(out.pred == pred, "intra: predictor %d, want %d", out.pred, pred);
        CHECK(out.dc == float(double(pred) * double(in.dc_scale)), "intra: dc");
    }
    CHECK(out.count == syms.size(), "block: %u coefficients, want %zu", out.count, syms.size());
    int z = inter ? -1 : 0, last = 0;
    int32_t scratch = pred;
    bool any_long = false;
    uint32_t lrun = 0, llev = 0, lsign = 0, llen = 0;
    for (size_t i = 0; i < syms.size() && i < out.count; ++i) {
        const Sym& s = syms[i];
        z += s.run + 1;
        const int n = scan[z];
        const int mag = s.level < 0 ? -s.level : s.level;
        int32_t v = int32_t(uint32_t(2 * mag + (inter ? 1 : 0)) * qmat[n] * uint32_t(in.qscale)) >> 4;
        v = (v - 1) | 1;
        if (s.level < 0) v = -v;
        CHECK(out.n[i] == n, "intra: coefficient %zu at %u, want %d", i, out.n[i], n);
        CHECK(out.v[i] == float(double(v) * double(fp[n])), "intra: coefficient %zu value", i);
        last = n;
        if (inter && i == 0) CHECK(out.first_n == uint32_t(n), "inter: first index");
        if (is_long[i] || (inter && i == 0)) {
            any_long = true;
            lrun = uint32_t(s.run);
            llev = uint32_t(mag);
            lsign = s.level < 0;
            llen = uint32_t(is_long[i] ? is_long[i] : nbits[i]);
            scratch = n;
        } else {
            scratch = v;
        }
    }
    CHECK(out.last == last, "block: last %d, want %d", out.last, last);
    if (inter) {
        // The guest's 9-bit windows over the AC codes: whole codes (with sign) and the end of block that fit; a
        // long code or an escape alone. The slot holds the v of a lone coefficient in the window that ends the
        // block, else the bit window at that window's start.
        size_t win = pos0 + size_t(nbits[0]), at = win;
        int in_win = 0;
        int32_t lastv = 0;
        for (size_t i = 1; i < syms.size(); ++i) {
            const bool lng = nbits[i] > 9;
            if (in_win && (lng || at + size_t(nbits[i]) - win > 9)) win = at, in_win = 0;
            at += size_t(nbits[i]);
            const Sym& s = syms[i];
            (void)s;
            if (lng) win = at, in_win = 0;
            else ++in_win;
        }
        if (at + 2 - win > 9) win = at, in_win = 0;
        // the last coefficient's v
        {
            int zz2 = -1;
            for (size_t i = 0; i < syms.size(); ++i) {
                zz2 += syms[i].run + 1;
                const int n = scan[zz2];
                const int mag = syms[i].level < 0 ? -syms[i].level : syms[i].level;
                int32_t v = int32_t(uint32_t(2 * mag + 1) * qmat[n] * uint32_t(in.qscale)) >> 4;
                v = (v - 1) | 1;
                lastv = syms[i].level < 0 ? -v : v;
            }
        }
        const int32_t want = in_win == 1 ? lastv : int32_t(w.word(win / 32) << (win % 32));
        CHECK(at == eob_at, "inter: bit accounting");
        CHECK(out.scratch == want, "inter: scratch %d, want %d", out.scratch, want);
    } else {
        CHECK(out.scratch == scratch, "intra: scratch %d, want %d", out.scratch, scratch);
    }
    CHECK(out.has_long == (any_long ? 1u : 0u), "block: has_long");
    if (any_long)
        CHECK(out.long_run == lrun && out.long_level == llev && out.long_sign == lsign && out.long_len == llen,
              "block: long fields %u %u %u %u, want %u %u %u %u", out.long_run, out.long_level, out.long_sign,
              out.long_len, lrun, llev, lsign, llen);
    // reader state: a function of the bits consumed alone
    const size_t abs = pos0 + consumed, k = abs / 32;
    const uint32_t p = uint32_t(abs % 32);
    CHECK(bits.pos == p, "intra: pos %u, want %u", bits.pos, p);
    CHECK(bits.cur == (w.word(k) << p), "intra: cur");
    CHECK(bits.next == w.word(k + 1), "intra: next");
    CHECK(bits.ptr == mem.data() + 4 * (k + 2 - 2), "intra: ptr advanced %td words, want %zu",
          (bits.ptr - mem.data()) / 4, k);
    // The memory the guest's reader loads is exactly k words: the same result with exactly those, a rejection
    // with one fewer (whatever lies past them).
    std::vector<uint8_t> cut(mem.begin(), mem.begin() + long(4 * k));
    for (int extra = 0; extra < 8; ++extra) cut.push_back(uint8_t(rnd()));
    ngb_mv_bits b2{w0 << pos0, w.word(1), pos0, cut.data(), cut.data() + 4 * k};
    ngb_mv_block_out o2;
    const int ok2 = inter ? ngb_mv_inter_block(&b2, &in, &o2) : ngb_mv_intra_block(&b2, &in, &o2);
    CHECK(ok2 == 1 && b2.cur == bits.cur && b2.next == bits.next && b2.pos == bits.pos &&
              b2.ptr == cut.data() + 4 * k && o2.count == out.count && o2.scratch == out.scratch &&
              std::memcmp(o2.v, out.v, 4 * out.count) == 0,
          "block: decode with exactly the %zu words it loads differs", k);
    if (k) {
        ngb_mv_bits b3{w0 << pos0, w.word(1), pos0, cut.data(), cut.data() + 4 * (k - 1)};
        const int ok3 = inter ? ngb_mv_inter_block(&b3, &in, &o2) : ngb_mv_intra_block(&b3, &in, &o2);
        CHECK(ok3 == 0, "block: decode with %zu of the %zu words it loads accepted", k - 1, k);
    }
    // Bits below the window (a state the guest's reader never leaves): declined.
    if (pos0) {
        ngb_mv_bits b4{(w0 << pos0) | 1u, w.word(1), pos0, mem.data(), mem.data() + mem.size()};
        const int ok4 = inter ? ngb_mv_inter_block(&b4, &in, &o2) : ngb_mv_intra_block(&b4, &in, &o2);
        CHECK(ok4 == 0, "block: bits below the window accepted");
    }
}

void test_intra_invalid() {
    // 16 zeros after the DC: no code.
    std::vector<uint8_t> dc_size(1024, uint8_t(0 << 4 | 3)), mem(64, 0);
    int8_t scan[64];
    uint8_t qmat[64];
    for (int i = 0; i < 64; ++i) scan[i] = int8_t(i), qmat[i] = 16;
    std::vector<uint8_t> pres(256, 0);
    ngb_mv_block_in in{dc_size.data(), scan, qmat, 1, pres.data(), 0, 1.0f};
    ngb_mv_bits bits{0x80000000u, 0, 0, mem.data(), mem.data() + mem.size()};  // DC code "100", then zeros
    ngb_mv_block_out out;
    CHECK(ngb_mv_intra_block(&bits, &in, &out) == 0, "intra: invalid code accepted");
    // a reader already past its word is not ours to model
    ngb_mv_bits bad{0, 0, 32, mem.data(), mem.data() + mem.size()};
    CHECK(ngb_mv_intra_block(&bad, &in, &out) == 0, "intra: pos 32 accepted");
    // a run past zigzag position 63
    BitWriter w;
    w.put("100");
    w.put("000001");
    w.put(63, 6);
    w.put(5, 8);
    w.put("10");
    std::vector<uint8_t> m2;
    for (size_t i = 2; i < 6; ++i)
        for (int b = 24; b >= 0; b -= 8) m2.push_back(uint8_t(w.word(i) >> b));
    ngb_mv_bits b2{w.word(0), w.word(1), 0, m2.data(), m2.data() + m2.size()};
    CHECK(ngb_mv_intra_block(&b2, &in, &out) == 0, "intra: zigzag overflow accepted");
}

void test_intra() {
    for (int i = 0; i < 4000; ++i) test_block_case(false, 1 + int(rnd() % 40), false);
    for (int i = 0; i < 500; ++i) test_block_case(false, 8, true);
    for (int i = 0; i < 200; ++i) test_block_case(false, 0, false);
    for (int i = 0; i < 4000; ++i) test_block_case(true, int(rnd() % 40), false);
    for (int i = 0; i < 500; ++i) test_block_case(true, 8, true);
    for (int i = 0; i < 500; ++i) test_block_case(true, 0, false);
    test_intra_invalid();
}

// ---------------------------------------------------------------- IDCT
// Reference: the description, one lane and one output at a time, plain floats.
void butterfly_ref(const float* x, float* y, float k0, float k1, float k3, float k4) {
    const float s26 = x[6] + x[2];
    const float e = (x[2] - x[6]) * k0 - s26;
    const float s04 = x[4] + x[0], d04 = x[0] - x[4];
    const float a = s04 - s26, b = s26 + s04, c = d04 - e, d = e + d04;
    const float s35 = x[3] + x[5], d53 = x[5] - x[3], s17 = x[7] + x[1], d17 = x[1] - x[7];
    const float q = s35 + s17, m = (d53 - d17) * k4;
    const float u = (d17 * k3 - m) - q;
    const float w = (s17 - s35) * k0 - u;
    const float z = (d53 * k1 - m) - w;
    y[0] = q + b, y[7] = b - q, y[1] = u + d, y[6] = d - u, y[2] = w + c, y[5] = c - w, y[3] = z + a, y[4] = a - z;
}
int16_t x86_s16(float f) {
    int32_t i;
    if (f != f || f >= 2147483648.0f || f < -2147483648.0f) i = int32_t(0x80000000u);
    else i = int32_t(std::nearbyint(f));
    return int16_t(i < -32768 ? -32768 : i > 32767 ? 32767 : i);
}
void idct_ref(const float* in, int16_t* out, float* tmp, const float* k) {
    for (int i = 0; i < 2; ++i)
        for (int j = 0; j < 4; ++j) {
            float x[8], y[8];
            for (int kk = 0; kk < 8; ++kk) x[kk] = in[32 * i + 4 * kk + j];
            butterfly_ref(x, y, k[0 + j], k[4 + j], k[12 + j], k[16 + j]);
            for (int m = 0; m < 8; ++m) tmp[32 * i + 8 * j + m] = y[m];
        }
    for (int i = 0; i < 2; ++i)
        for (int j = 0; j < 4; ++j) {
            float x[8], y[8];
            for (int kk = 0; kk < 8; ++kk) x[kk] = tmp[4 * i + 8 * kk + j];
            butterfly_ref(x, y, k[0 + j], k[4 + j], k[12 + j], k[16 + j]);
            for (int m = 0; m < 8; ++m) out[8 * m + 4 * i + j] = x86_s16(y[m]);
        }
}

void test_idct_case(int kind) {
    float in[64], k[20], tmp_a[64], tmp_b[64];
    int16_t out_a[64], out_b[64];
    for (int i = 0; i < 20; ++i) k[i] = 0.25f + float(rnd() % 4096) / 2048.0f;
    if (kind == 0)  // AAN-like constants, the same in every lane
        for (int j = 0; j < 4; ++j) k[j] = 1.41421356f, k[4 + j] = 2.61312593f, k[12 + j] = 1.08239220f,
                                     k[16 + j] = 1.84775907f;
    for (int i = 0; i < 64; ++i) {
        switch (kind) {
            case 0: in[i] = (rnd() % 3 == 0) ? float(int(rnd() % 4096) - 2048) / 8.0f : 0.0f; break;
            case 1: in[i] = float(int(rnd() % 2001) - 1000) + 0.5f; break;         // ties after scaling are rare;
            case 2: in[i] = float(int(rnd() % 200001) - 100000) * 7.0f; break;     // saturation both ways
            case 3: in[i] = (rnd() & 1) ? 3.0e9f : -3.0e9f; break;                 // outside int32: 0x80000000
            default: in[i] = float(int(rnd() % 65536) - 32768) / float(1 + rnd() % 64); break;
        }
    }
    if (kind == 4) in[rnd() % 64] = std::nanf("");
    idct_ref(in, out_a, tmp_a, k);
    ngb_mv_idct(in, out_b, tmp_b, k);
    CHECK(std::memcmp(tmp_a, tmp_b, sizeof tmp_a) == 0 || kind == 4, "idct kind %d: pass 1 differs", kind);
    CHECK(std::memcmp(out_a, out_b, sizeof out_a) == 0 || kind == 4, "idct kind %d: output differs", kind);
}

void test_idct() {
    for (int kind = 0; kind < 5; ++kind)
        for (int i = 0; i < 2000; ++i) test_idct_case(kind);
    // round half to even at the conversion: a DC-only block whose outputs land on .5
    float in[64] = {}, k[20], tmp[64];
    int16_t out[64];
    for (float& f : k) f = 1.0f;
    in[0] = 2.5f;  // every output is in[0] after both passes with these constants
    ngb_mv_idct(in, out, tmp, k);
    CHECK(out[0] == 2, "idct: 2.5 rounds to %d, want 2 (half to even)", out[0]);
}

// ---------------------------------------------------------------- reconstruction and prediction
void test_mc_case() {
    std::vector<uint8_t> tabmem(0x10000 + 256 + 64);
    for (auto& v : tabmem) v = uint8_t(rnd());
    // Table kinds: random; a clamp table (the shape the reconstructions recognise); a clamp table with one byte in
    // -256..511 changed (must not be taken for the shape).
    const int tkind = int(rnd() % 3);
    if (tkind) {
        for (size_t i = 0; i < tabmem.size(); ++i) {
            const long v = long(i) - 0x8000;
            tabmem[i] = uint8_t(v < 0 ? 0 : v > 255 ? 255 : v);
        }
        if (tkind == 2) tabmem[0x8000 - 256 + rnd() % 768] ^= uint8_t(1 + rnd() % 255);
    }
    const uint8_t* tab = tabmem.data() + 0x8000;
    const bool narrow = rnd() & 1;  // samples mostly inside -256..511 (whole rows take the shape's path)
    std::vector<uint8_t> frame(16 * 1024, 0x5A), want(frame.size(), 0x5A);
    uint8_t* dst[6];
    uint8_t* wdst[6];
    ptrdiff_t stride[6];
    for (int b = 0; b < 6; ++b) {
        stride[b] = 8 + ptrdiff_t(rnd() % 8) * 8;
        const size_t off = size_t(b) * 2048 + rnd() % 64;
        dst[b] = frame.data() + off;
        wdst[b] = want.data() + off;
    }
    int16_t blocks[384];
    for (auto& v : blocks)
        v = narrow ? int16_t(rnd() % 64 ? int(rnd() % 1024) - 384 : int(int16_t(rnd())))
                   : int16_t(rnd() % 4 ? int(rnd() % 1024) - 512 : int(int16_t(rnd())));
    uint8_t pa[384], pb[384];
    for (int i = 0; i < 384; ++i) pa[i] = uint8_t(rnd()), pb[i] = uint8_t(rnd());
    const uint32_t coded = rnd();
    const int kind = int(rnd() % 3);
    for (int b = 0; b < 6; ++b)
        for (int r = 0; r < 8; ++r)
            for (int x = 0; x < 8; ++x) {
                const int i = 64 * b + 8 * r + x;
                int v;
                if (kind == 0) {
                    v = tab[blocks[i]];
                } else {
                    const int p = kind == 1 ? pa[i] : (pa[i] + pb[i] + 1) >> 1;
                    v = ((coded << b) & 0x80000000u) ? tab[p + blocks[i]] : p;
                }
                wdst[b][r * stride[b] + x] = uint8_t(v);
            }
    if (kind == 0) ngb_mv_recon_intra(blocks, tab, dst, stride);
    else ngb_mv_recon_inter(tab, blocks, pa, kind == 2 ? pb : nullptr, coded, dst, stride);
    CHECK(frame == want, "reconstruction kind %d (table %d) differs", kind, tkind);
}

void test_pred_hv() {
    uint8_t src[24 * 12], out[64];
    for (auto& v : src) v = uint8_t(rnd());
    if (rnd() & 1) std::memset(src, 255, sizeof src);  // the top of the range: sums need 10 bits
    const ptrdiff_t s = 24;
    ngb_mv_pred_hv(out, src + 1, src + 1 + s, s);
    for (int r = 0; r < 8; ++r)
        for (int x = 0; x < 8; ++x) {
            const uint8_t* a = src + 1 + r * s;
            const int want = (a[x] + a[x + 1] + a[x + s] + a[x + s + 1] + 2) >> 2;
            CHECK(out[8 * r + x] == want, "pred_hv (%d,%d) is %u, want %d", r, x, out[8 * r + x], want);
        }
}

void test_pred_small() {
    uint8_t src[24 * 12], src2[24 * 12], o[64];
    for (auto& v : src) v = uint8_t(rnd());
    for (auto& v : src2) v = uint8_t(rnd());
    const ptrdiff_t s = 24;
    ngb_mv_pred_copy(o, src + 3, s);
    for (int r = 0; r < 8; ++r) CHECK(std::memcmp(o + 8 * r, src + 3 + r * s, 8) == 0, "pred_copy row %d", r);
    ngb_mv_pred_h(o, src + 3, s);
    for (int r = 0; r < 8; ++r)
        for (int x = 0; x < 8; ++x)
            CHECK(o[8 * r + x] == ((src[3 + r * s + x] + src[3 + r * s + x + 1] + 1) >> 1), "pred_h (%d,%d)", r, x);
    ngb_mv_pred_v(o, src + 2, src2 + 5, s);
    for (int r = 0; r < 8; ++r)
        for (int x = 0; x < 8; ++x)
            CHECK(o[8 * r + x] == ((src[2 + r * s + x] + src2[5 + r * s + x] + 1) >> 1), "pred_v (%d,%d)", r, x);
}

void test_mc() {
    for (int i = 0; i < 6000; ++i) test_mc_case();
    for (int i = 0; i < 500; ++i) test_pred_hv();
    for (int i = 0; i < 500; ++i) test_pred_small();
}

// ---------------------------------------------------------------- macroblock level
// dct_dc_size_chrominance: size -> code (the luminance one is kDcSize).
const char* const kDcSizeC[] = {"00", "01", "10", "110", "1110", "11110", "111110", "1111110", "11111110"};

std::vector<uint8_t> dc_table(const char* const* codes) {
    std::vector<uint8_t> t(1024);
    for (unsigned i = 0; i < 1024; ++i)
        for (unsigned sz = 0; sz < 9; ++sz) {
            const unsigned len = unsigned(std::strlen(codes[sz]));
            unsigned code = 0;
            for (unsigned k = 0; k < len; ++k) code = code << 1 | unsigned(codes[sz][k] == '1');
            if ((i >> (10 - len)) == code) t[i] = uint8_t(sz << 4 | len);
        }
    return t;
}

// One macroblock of short codes: intra (six blocks, DC predictors per component) or non-intra (random pattern).
// The reference is computed from the symbols, not by the block decoder.
void test_mb_coeffs_case(bool intra) {
    BitWriter w;
    const unsigned pos0 = rnd() % 32;
    w.put(rnd(), pos0);
    const std::vector<uint8_t> dl = dc_table(kDcSize), dcc = dc_table(kDcSizeC);
    int8_t scan[64];
    for (int i = 0; i < 64; ++i) scan[i] = int8_t(i);
    for (int i = 63; i > 0; --i) std::swap(scan[i], scan[rnd() % unsigned(i + 1)]);
    uint8_t qmat[64];
    for (auto& q : qmat) q = uint8_t(1 + rnd() % 255);
    std::vector<uint8_t> pres(256);
    float fp[64];
    for (int i = 0; i < 64; ++i) {
        fp[i] = float(int(rnd() % 20000) - 10000) / 4096.0f;
        std::memcpy(&pres[4 * size_t(i)], &fp[i], 4);
    }
    ngb_mv_mb_coeffs_in in{};
    in.intra = intra;
    in.mask = intra ? 0u : (rnd() & 0x3Fu) << 26;
    in.dc_size[0] = dl.data();
    in.dc_size[1] = dcc.data();
    in.scan = scan;
    in.qmat = qmat;
    in.qscale = int32_t(1 + rnd() % 31);
    in.prescale = pres.data();
    in.dc_scale = 0.125f * float(1 + rnd() % 64);
    int32_t pred[3];
    for (int c = 0; c < 3; ++c) pred[c] = in.pred[c] = int32_t(rnd() % 2048) - 1024;
    float want[6][64];
    uint8_t want_flag[6];
    for (int b = 0; b < 6; ++b) {
        if (!intra && !((in.mask << b) & 0x80000000u)) continue;
        float* f = want[b];
        std::memset(f, 0, 256);
        const int comp = b < 4 ? 0 : b - 3;
        if (intra) {
            const unsigned size = rnd() % 9;
            w.put((b < 4 ? kDcSize : kDcSizeC)[size]);
            int diff = 0;
            if (size) {
                const uint32_t mag = (1u << (size - 1)) + rnd() % (1u << (size - 1));
                if (rnd() & 1) {
                    diff = int(mag);
                    w.put(mag, size);
                } else {
                    diff = -int(mag);
                    w.put(uint32_t(-int(mag) + int((1u << size) - 1)), size);
                }
            }
            pred[comp] += diff;
            f[0] = float(double(pred[comp]) * double(in.dc_scale));
        }
        int zz = intra ? 0 : -1, last = 0, first = -1;
        const int nsyms = intra ? int(rnd() % 6) : 1 + int(rnd() % 5);
        for (int i = 0; i < nsyms; ++i) {
            const Vlc& v = kVlc[rnd() % 23];  // codes of at most 8 bits
            if (zz + v.run + 1 > 63) break;
            const bool neg = rnd() & 1;
            if (!intra && i == 0 && v.run == 0 && v.level == 1) w.put("1");  // dct_coeff_first's own code
            else w.put(v.code);
            w.put(neg ? 1u : 0u, 1);
            zz += v.run + 1;
            const int n = scan[zz];
            int32_t q = int32_t(uint32_t(2 * v.level + (intra ? 0 : 1)) * qmat[n] * uint32_t(in.qscale)) >> 4;
            q = (q - 1) | 1;
            f[n] = float(double(neg ? -q : q) * double(fp[n]));
            last = n;
            if (first < 0) first = n;
        }
        w.put("10");
        const uint32_t ret = intra ? uint32_t(-last) : (last == first ? uint32_t(last) : uint32_t(-last));
        want_flag[b] = uint8_t(ret);
    }
    std::vector<uint8_t> mem;
    for (size_t i = 2; i < w.bits.size() / 32 + 4; ++i) {
        const uint32_t x = w.word(i);
        for (int k = 3; k >= 0; --k) mem.push_back(uint8_t(x >> (8 * k)));
    }
    ngb_mv_bits bits{w.word(0) << pos0, w.word(1), pos0, mem.data(), mem.data() + mem.size()};
    ngb_mv_mb_coeffs_out out;
    const int ok = ngb_mv_mb_coeffs(&bits, &in, &out);
    CHECK(ok == 1, "mb: decode failed");
    if (!ok) return;
    for (int b = 0; b < 6; ++b) {
        if (!intra && !((in.mask << b) & 0x80000000u)) continue;
        CHECK(std::memcmp(out.coef[b], want[b], 256) == 0, "mb %s: block %d floats differ", intra ? "intra" : "inter", b);
        CHECK(out.flag[b] == want_flag[b], "mb: block %d flag %02x, want %02x", b, out.flag[b], want_flag[b]);
    }
    for (int c = 0; c < 3; ++c) CHECK(out.pred[c] == pred[c], "mb: predictor %d is %d, want %d", c, out.pred[c], pred[c]);
    const size_t abs = w.bits.size(), k = abs / 32;
    CHECK(bits.pos == abs % 32 && bits.cur == (w.word(k) << (abs % 32)) && bits.next == w.word(k + 1),
          "mb: reader state");
}

// DC fill: round half away from zero, from the description with integers.
void test_dc_value() {
    const float edge[] = {0.0f, -0.0f, 0.5f, -0.5f, 1.5f, -1.5f, 2.5f, -2.5f, 0.49999997f, -0.49999997f,
                          1023.5f, -1024.5f, 32767.5f, -32768.5f, 40000.25f, -40000.75f, 1048575.5f, -1048575.5f};
    for (int i = 0; i < 20000 + int(sizeof edge / sizeof edge[0]); ++i) {
        float f;
        if (i < int(sizeof edge / sizeof edge[0])) f = edge[i];
        else f = float(int(rnd() % 4194304) - 2097152) / float(1u << (rnd() % 4));  // multiples of 1/8, |f| < 2^21
        if (!(std::fabs(f) < 1048576.0f)) continue;
        // f * 8 is an integer: compare on integers.
        const int64_t e = int64_t(double(f) * 8.0);
        const int64_t mag = (e < 0 ? -e : e) + 4;  // + 0.5
        const int64_t r = (e < 0 ? -1 : 1) * (mag / 8);
        const int16_t want = int16_t(uint16_t(uint64_t(r)));
        const int16_t got = ngb_mv_dc_value(f, 0.0, 0.5f);
        CHECK(got == want, "dc: %.4f gives %d, want %d", double(f), got, want);
    }
}

// The motion compensation plan against ISO/IEC 11172-2 2.4.4.2: full-pel part floor(v / 2), half flag v - 2 floor,
// chroma vector v / 2 truncated toward zero.
void test_mb_plan() {
    for (int i = 0; i < 20000; ++i) {
        const int32_t row = int32_t(rnd() % 40), col = int32_t(rnd() % 60);
        const int32_t cs = int32_t(8 + rnd() % 600), ls = (rnd() & 1) ? 2 * cs : int32_t(16 + rnd() % 1200);
        const int32_t vx = int32_t(rnd() % 2049) - 1024, vy = int32_t(rnd() % 2049) - 1024;
        const uint32_t q = rnd() & 1;
        ngb_mv_mb_plan p;
        ngb_mv_mb_plan_of(row, col, cs, ls, vx, vy, q, &p);
        const int64_t lfx = int64_t(std::floor(vx / 2.0)), lfy = int64_t(std::floor(vy / 2.0));
        const int64_t lhx = vx - 2 * lfx, lhy = vy - 2 * lfy;
        const int64_t cvx = vx / 2, cvy = vy / 2;
        const int64_t cfx = int64_t(std::floor(double(cvx) / 2.0)), cfy = int64_t(std::floor(double(cvy) / 2.0));
        const int64_t chx = cvx - 2 * cfx, chy = cvy - 2 * cfy;
        const int64_t coff = int64_t(row) * 8 * cs + col * 8, loff = int64_t(row) * 16 * ls + col * 16;
        CHECK(p.chroma_off == uint32_t(coff) && p.luma_off == uint32_t(loff), "plan: offsets");
        CHECK(p.luma_src == uint32_t(lfx + lfy * ls + loff), "plan: luma source (%d, %d)", vx, vy);
        CHECK(p.chroma_src == uint32_t(cfx + cfy * cs + coff), "plan: chroma source (%d, %d)", vx, vy);
        CHECK(p.luma_fn == uint32_t(lhx + 2 * lhy + 4 * q) && p.chroma_fn == uint32_t(chx + 2 * chy + 4 * q),
              "plan: function index");
        CHECK(p.luma_extra == uint32_t(lhx & q) && p.chroma_extra == uint32_t(chx & q), "plan: second source");
    }
}

void test_mb() {
    for (int i = 0; i < 3000; ++i) test_mb_coeffs_case(true);
    for (int i = 0; i < 3000; ++i) test_mb_coeffs_case(false);
    test_dc_value();
    test_mb_plan();
}

}  // namespace

int main() {
    test_colour();
    test_intra();
    test_idct();
    test_mc();
    test_mb();
    std::printf("test_mv: %llu checks, %d failure(s)\n", (unsigned long long)g_checks, g_fail);
    return g_fail ? 1 : 0;
}
