// SPDX-License-Identifier: GPL-3.0-or-later
// Written from the public specifications: PNG (W3C Recommendation, https://www.w3.org/TR/png/) and DEFLATE/zlib
// (RFC 1951, RFC 1950). No third-party code.
#include "png.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ngb::overlay {

std::uint32_t crc32(const std::uint8_t* d, std::size_t n, std::uint32_t seed) {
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
    for (std::size_t i = 0; i < n; ++i) c = table[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}

std::uint32_t adler32(const std::uint8_t* d, std::size_t n) {
    std::uint32_t a = 1, b = 0;
    for (std::size_t i = 0; i < n; ++i) {
        a = (a + d[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

namespace {

const int kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const int kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const int kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
const int kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

struct BitWriter {
    std::vector<std::uint8_t>& out;
    std::uint32_t acc = 0;
    int nbits = 0;
    explicit BitWriter(std::vector<std::uint8_t>& o) : out(o) {}
    void bits(std::uint32_t v, int n) {  // LSB-first
        acc |= v << nbits;
        nbits += n;
        while (nbits >= 8) { out.push_back(static_cast<std::uint8_t>(acc & 0xFF)); acc >>= 8; nbits -= 8; }
    }
    void huff(std::uint32_t code, int n) {  // Huffman codes go out MSB-first
        std::uint32_t r = 0;
        for (int i = 0; i < n; ++i) r |= ((code >> i) & 1u) << (n - 1 - i);
        bits(r, n);
    }
    void flush() { if (nbits > 0) { out.push_back(static_cast<std::uint8_t>(acc & 0xFF)); acc = 0; nbits = 0; } }
};

void put_lit(BitWriter& w, int v) {
    if (v < 144) w.huff(0x30 + v, 8);
    else if (v < 256) w.huff(0x190 + (v - 144), 9);
    else if (v < 280) w.huff(v - 256, 7);
    else w.huff(0xC0 + (v - 280), 8);
}

void deflate_fixed(const std::vector<std::uint8_t>& in, std::vector<std::uint8_t>& out) {
    BitWriter w(out);
    w.bits(1, 1);  // BFINAL
    w.bits(1, 2);  // BTYPE = fixed Huffman
    const std::size_t n = in.size();
    const int kHashBits = 15;
    std::vector<int> head(1u << kHashBits, -1);
    std::vector<int> prev(n ? n : 1, -1);
    auto hash = [&](std::size_t i) {
        return ((in[i] << 10) ^ (in[i + 1] << 5) ^ in[i + 2]) & ((1u << kHashBits) - 1);
    };
    std::size_t i = 0;
    while (i < n) {
        int best_len = 0, best_dist = 0;
        if (i + 3 <= n) {
            unsigned h = static_cast<unsigned>(hash(i));
            int cand = head[h];
            int depth = 0;
            while (cand >= 0 && i - static_cast<std::size_t>(cand) <= 32768 && depth++ < 48) {
                std::size_t maxl = std::min<std::size_t>(258, n - i);
                std::size_t l = 0;
                while (l < maxl && in[cand + l] == in[i + l]) ++l;
                if (static_cast<int>(l) > best_len) { best_len = static_cast<int>(l); best_dist = static_cast<int>(i - cand); if (l == maxl) break; }
                cand = prev[cand];
            }
        }
        std::size_t adv = 1;
        if (best_len >= 3) {
            int lc = 28;
            while (kLenBase[lc] > best_len) --lc;
            put_lit(w, 257 + lc);
            if (kLenExtra[lc]) w.bits(static_cast<std::uint32_t>(best_len - kLenBase[lc]), kLenExtra[lc]);
            int dc = 29;
            while (kDistBase[dc] > best_dist) --dc;
            w.huff(static_cast<std::uint32_t>(dc), 5);
            if (kDistExtra[dc]) w.bits(static_cast<std::uint32_t>(best_dist - kDistBase[dc]), kDistExtra[dc]);
            adv = static_cast<std::size_t>(best_len);
        } else {
            put_lit(w, in[i]);
        }
        for (std::size_t k = 0; k < adv; ++k, ++i) {
            if (i + 3 <= n) {
                unsigned h = static_cast<unsigned>(hash(i));
                prev[i] = head[h];
                head[h] = static_cast<int>(i);
            }
        }
    }
    put_lit(w, 256);
    w.flush();
}

void put32(std::vector<std::uint8_t>& v, std::uint32_t x) {
    v.push_back(static_cast<std::uint8_t>(x >> 24)); v.push_back(static_cast<std::uint8_t>(x >> 16));
    v.push_back(static_cast<std::uint8_t>(x >> 8)); v.push_back(static_cast<std::uint8_t>(x));
}

void chunk(std::vector<std::uint8_t>& out, const char type[4], const std::vector<std::uint8_t>& data) {
    put32(out, static_cast<std::uint32_t>(data.size()));
    std::vector<std::uint8_t> body(type, type + 4);
    body.insert(body.end(), data.begin(), data.end());
    out.insert(out.end(), body.begin(), body.end());
    put32(out, crc32(body.data(), body.size()));
}

int paeth(int a, int b, int c) {
    int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    return (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
}

}  // namespace

std::vector<std::uint8_t> encode_png(const Image& img) {
    const int bpp = 4;
    const std::size_t stride = static_cast<std::size_t>(img.w) * bpp;
    std::vector<std::uint8_t> raw;
    raw.reserve((stride + 1) * img.h);
    std::vector<std::uint8_t> cand[5];
    std::vector<std::uint8_t> zeros(stride, 0);
    for (int y = 0; y < img.h; ++y) {
        const std::uint8_t* cur = &img.rgba[static_cast<std::size_t>(y) * stride];
        const std::uint8_t* up = y ? cur - stride : zeros.data();
        long best_score = -1;
        int best_f = 0;
        for (int f : {0, 1, 2, 4}) {
            std::vector<std::uint8_t>& c = cand[f];
            c.resize(stride);
            long score = 0;
            for (std::size_t x = 0; x < stride; ++x) {
                int a = x >= static_cast<std::size_t>(bpp) ? cur[x - bpp] : 0;
                int b = up[x];
                int cc = x >= static_cast<std::size_t>(bpp) ? up[x - bpp] : 0;
                int pred = f == 0 ? 0 : f == 1 ? a : f == 2 ? b : paeth(a, b, cc);
                std::uint8_t v = static_cast<std::uint8_t>(cur[x] - pred);
                c[x] = v;
                score += v < 128 ? v : 256 - v;
            }
            if (best_score < 0 || score < best_score) { best_score = score; best_f = f; }
        }
        raw.push_back(static_cast<std::uint8_t>(best_f));
        raw.insert(raw.end(), cand[best_f].begin(), cand[best_f].end());
    }
    std::vector<std::uint8_t> z = {0x78, 0x01};
    deflate_fixed(raw, z);
    put32(z, adler32(raw.data(), raw.size()));

    std::vector<std::uint8_t> out = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<std::uint8_t> ihdr;
    put32(ihdr, static_cast<std::uint32_t>(img.w));
    put32(ihdr, static_cast<std::uint32_t>(img.h));
    ihdr.push_back(8); ihdr.push_back(6); ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
    chunk(out, "IHDR", ihdr);
    chunk(out, "IDAT", z);
    chunk(out, "IEND", {});
    return out;
}

namespace {

struct BitReader {
    const std::uint8_t* d; std::size_t n, pos = 0; std::uint32_t acc = 0; int nbits = 0; bool bad = false;
    BitReader(const std::uint8_t* p, std::size_t s) : d(p), n(s) {}
    std::uint32_t bits(int k) {
        while (nbits < k) {
            if (pos >= n) { bad = true; return 0; }
            acc |= static_cast<std::uint32_t>(d[pos++]) << nbits;
            nbits += 8;
        }
        std::uint32_t v = acc & ((1u << k) - 1);
        acc >>= k; nbits -= k;
        return v;
    }
};

struct Huff { int count[16] = {}; int symbol[288] = {}; };

bool build(Huff& h, const int* lens, int n) {
    std::memset(h.count, 0, sizeof h.count);
    for (int i = 0; i < n; ++i) h.count[lens[i]]++;
    int offs[16]; offs[1] = 0;
    for (int i = 1; i < 15; ++i) offs[i + 1] = offs[i] + h.count[i];
    for (int i = 0; i < n; ++i) if (lens[i]) h.symbol[offs[lens[i]]++] = i;
    return true;
}

int decode_sym(BitReader& br, const Huff& h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; ++len) {
        code |= static_cast<int>(br.bits(1));
        if (br.bad) return -1;
        int count = h.count[len];
        if (code - count < first) return h.symbol[index + (code - first)];
        index += count; first += count; first <<= 1; code <<= 1;
    }
    return -1;
}

bool inflate(const std::uint8_t* d, std::size_t n, std::vector<std::uint8_t>& out) {
    BitReader br(d, n);
    int last;
    do {
        last = static_cast<int>(br.bits(1));
        int type = static_cast<int>(br.bits(2));
        if (br.bad) return false;
        if (type == 0) {
            br.acc = 0; br.nbits = 0;
            if (br.pos + 4 > n) return false;
            unsigned len = d[br.pos] | (d[br.pos + 1] << 8);
            br.pos += 4;
            if (br.pos + len > n) return false;
            out.insert(out.end(), d + br.pos, d + br.pos + len);
            br.pos += len;
        } else if (type == 1 || type == 2) {
            Huff lit, dist;
            if (type == 1) {
                int l[288];
                for (int i = 0; i < 144; ++i) l[i] = 8;
                for (int i = 144; i < 256; ++i) l[i] = 9;
                for (int i = 256; i < 280; ++i) l[i] = 7;
                for (int i = 280; i < 288; ++i) l[i] = 8;
                build(lit, l, 288);
                int dl[30];
                for (int& x : dl) x = 5;
                build(dist, dl, 30);
            } else {
                int nlen = static_cast<int>(br.bits(5)) + 257, ndist = static_cast<int>(br.bits(5)) + 1, ncode = static_cast<int>(br.bits(4)) + 4;
                if (br.bad || nlen > 286 || ndist > 30) return false;
                static const int order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
                int cl[19] = {};
                for (int i = 0; i < ncode; ++i) cl[order[i]] = static_cast<int>(br.bits(3));
                Huff ch;
                build(ch, cl, 19);
                int lens[320] = {};
                int idx = 0;
                while (idx < nlen + ndist) {
                    int sym = decode_sym(br, ch);
                    if (sym < 0) return false;
                    if (sym < 16) { lens[idx++] = sym; continue; }
                    int rep, val = 0;
                    if (sym == 16) { if (idx == 0) return false; val = lens[idx - 1]; rep = 3 + static_cast<int>(br.bits(2)); }
                    else if (sym == 17) rep = 3 + static_cast<int>(br.bits(3));
                    else rep = 11 + static_cast<int>(br.bits(7));
                    if (idx + rep > nlen + ndist) return false;
                    while (rep--) lens[idx++] = val;
                }
                build(lit, lens, nlen);
                build(dist, lens + nlen, ndist);
            }
            for (;;) {
                int sym = decode_sym(br, lit);
                if (sym < 0) return false;
                if (sym < 256) { out.push_back(static_cast<std::uint8_t>(sym)); continue; }
                if (sym == 256) break;
                sym -= 257;
                if (sym >= 29) return false;
                int len = kLenBase[sym] + static_cast<int>(br.bits(kLenExtra[sym]));
                int ds = decode_sym(br, dist);
                if (ds < 0 || ds >= 30) return false;
                std::size_t dd = static_cast<std::size_t>(kDistBase[ds]) + br.bits(kDistExtra[ds]);
                if (br.bad || dd > out.size()) return false;
                for (int k = 0; k < len; ++k) out.push_back(out[out.size() - dd]);
            }
        } else {
            return false;
        }
        if (br.bad) return false;
    } while (!last);
    return true;
}

std::uint32_t get32(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

}  // namespace

bool decode_png(const std::uint8_t* d, std::size_t n, Image* out, std::string* err) {
    auto fail = [&](const char* m) { if (err) *err = m; return false; };
    static const std::uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (n < 8 || std::memcmp(d, sig, 8) != 0) return fail("not a PNG");
    std::size_t pos = 8;
    int w = 0, h = 0, depth = 0, ctype = 0;
    std::vector<std::uint8_t> idat;
    bool done = false;
    while (pos + 12 <= n && !done) {
        std::uint32_t len = get32(d + pos);
        if (pos + 12 + static_cast<std::size_t>(len) > n) return fail("truncated chunk");
        const std::uint8_t* type = d + pos + 4;
        const std::uint8_t* body = d + pos + 8;
        if (crc32(type, 4 + static_cast<std::size_t>(len)) != get32(body + len)) return fail("bad chunk CRC");
        if (!std::memcmp(type, "IHDR", 4)) {
            if (len != 13) return fail("bad IHDR");
            w = static_cast<int>(get32(body)); h = static_cast<int>(get32(body + 4));
            depth = body[8]; ctype = body[9];
            if (body[12] != 0) return fail("interlaced PNG unsupported");
        } else if (!std::memcmp(type, "IDAT", 4)) {
            idat.insert(idat.end(), body, body + len);
        } else if (!std::memcmp(type, "IEND", 4)) {
            done = true;
        }
        pos += 12 + static_cast<std::size_t>(len);
    }
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384) return fail("bad size");
    if (depth != 8 || (ctype != 6 && ctype != 2 && ctype != 0)) return fail("unsupported PNG format (need 8-bit RGBA/RGB/gray)");
    if (idat.size() < 6) return fail("no image data");
    std::vector<std::uint8_t> raw;
    if (!inflate(idat.data() + 2, idat.size() - 2, raw)) return fail("bad deflate stream");
    const int bpp = ctype == 6 ? 4 : ctype == 2 ? 3 : 1;
    const std::size_t stride = static_cast<std::size_t>(w) * bpp;
    if (raw.size() != (stride + 1) * h) return fail("unexpected data size");
    std::vector<std::uint8_t> px(stride * h);
    for (int y = 0; y < h; ++y) {
        int f = raw[(stride + 1) * y];
        const std::uint8_t* src = &raw[(stride + 1) * y + 1];
        std::uint8_t* dst = &px[stride * y];
        const std::uint8_t* up = y ? dst - stride : nullptr;
        for (std::size_t x = 0; x < stride; ++x) {
            int a = x >= static_cast<std::size_t>(bpp) ? dst[x - bpp] : 0;
            int b = up ? up[x] : 0;
            int c = (up && x >= static_cast<std::size_t>(bpp)) ? up[x - bpp] : 0;
            int pred;
            switch (f) {
                case 0: pred = 0; break;
                case 1: pred = a; break;
                case 2: pred = b; break;
                case 3: pred = (a + b) / 2; break;
                case 4: pred = paeth(a, b, c); break;
                default: return fail("bad filter");
            }
            dst[x] = static_cast<std::uint8_t>(src[x] + pred);
        }
    }
    *out = Image(w, h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = &px[stride * y + static_cast<std::size_t>(x) * bpp];
            Color c = bpp == 4 ? Color{p[0], p[1], p[2], p[3]} : bpp == 3 ? Color{p[0], p[1], p[2], 255} : Color{p[0], p[0], p[0], 255};
            out->set(x, y, c);
        }
    return true;
}

bool write_file(const std::string& path, const std::vector<std::uint8_t>& bytes) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool ok = bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    return std::fclose(f) == 0 && ok;
}

bool read_file(const std::string& path, std::vector<std::uint8_t>* bytes) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    bytes->clear();
    std::uint8_t buf[65536];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) bytes->insert(bytes->end(), buf, buf + n);
    std::fclose(f);
    return true;
}

}  // namespace ngb::overlay
