// SPDX-License-Identifier: GPL-3.0-or-later
// XcSHA*, XcRC4* and XcHMAC: SHA-1 (FIPS 180-4), RC4 and HMAC-SHA1 (RFC 2104), written for this project from the
// public algorithm descriptions. Titles use them for save signatures; signatures made with the zero-filled
// XboxSignatureKey here are not compatible with a real console (by design, ADR 0015).
// Guest context layouts are this shim's own (the real ones are opaque to titles): SHA-1 context = h[5] (20 bytes),
// byte count u64 @20, block buffer @28 (92 bytes, must fit the title's context buffer, unverified size);
// RC4 state = S[256], i @256, j @257 (258 bytes).
#include <algorithm>
#include <cstring>

#include "kernel.hpp"

namespace ngb::kshim {

namespace {

struct Sha1 {
    uint32_t h[5];
    uint64_t count;
    uint8_t buf[64];

    void init() {
        h[0] = 0x67452301; h[1] = 0xEFCDAB89; h[2] = 0x98BADCFE; h[3] = 0x10325476; h[4] = 0xC3D2E1F0;
        count = 0;
        std::memset(buf, 0, sizeof buf);
    }
    static uint32_t rol(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }
    void block(const uint8_t* p) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) w[i] = uint32_t(p[4 * i]) << 24 | uint32_t(p[4 * i + 1]) << 16 | uint32_t(p[4 * i + 2]) << 8 | p[4 * i + 3];
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    void update(const uint8_t* p, size_t n) {
        size_t used = static_cast<size_t>(count % 64);
        count += n;
        while (n) {
            const size_t take = std::min<size_t>(64 - used, n);
            std::memcpy(buf + used, p, take);
            used += take; p += take; n -= take;
            if (used == 64) { block(buf); used = 0; }
        }
    }
    void final(uint8_t out[20]) {
        const uint64_t bits = count * 8;
        const uint8_t pad = 0x80;
        update(&pad, 1);
        const uint8_t zero = 0;
        while (count % 64 != 56) update(&zero, 1);
        uint8_t len[8];
        for (int i = 0; i < 8; ++i) len[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
        update(len, 8);
        for (int i = 0; i < 5; ++i)
            for (int j = 0; j < 4; ++j) out[4 * i + j] = static_cast<uint8_t>(h[i] >> (24 - 8 * j));
    }
    void load(GuestMemory& m, uint32_t va) {
        for (int i = 0; i < 5; ++i) h[i] = m.rd32(va + 4 * i);
        count = m.rd64(va + 20);
        m.read(va + 28, buf, 64);
    }
    void store(GuestMemory& m, uint32_t va) const {
        for (int i = 0; i < 5; ++i) m.wr32(va + 4 * i, h[i]);
        m.wr64(va + 20, count);
        m.write(va + 28, buf, 64);
    }
};

std::vector<uint8_t> grab(GuestMemory& m, uint32_t va, uint32_t n) {
    std::vector<uint8_t> v(n);
    if (n) m.read(va, v.data(), n);
    return v;
}

}  // namespace

std::string sha1_hex(const uint8_t* p, std::size_t n) {
    Sha1 s;
    s.init();
    s.update(p, n);
    uint8_t out[20];
    s.final(out);
    static const char* d = "0123456789abcdef";
    std::string hex;
    for (uint8_t b : out) { hex += d[b >> 4]; hex += d[b & 15]; }
    return hex;
}

void Kernel::XcSHAInit(uint32_t ctx) {
    Sha1 s;
    s.init();
    s.store(mem, ctx);
}

void Kernel::XcSHAUpdate(uint32_t ctx, uint32_t input, uint32_t len) {
    Sha1 s;
    s.load(mem, ctx);
    const uint8_t* p = len ? mem.ptr(input, len) : nullptr;
    if (len && !p) return;
    s.update(p, len);
    s.store(mem, ctx);
}

void Kernel::XcSHAFinal(uint32_t ctx, uint32_t digest) {
    Sha1 s;
    s.load(mem, ctx);
    uint8_t out[20];
    s.final(out);
    mem.write(digest, out, 20);
}

void Kernel::XcRC4Key(uint32_t state, uint32_t key_len, uint32_t key) {
    if (!key_len) { diag.error("XcRC4Key: empty key"); return; }
    const std::vector<uint8_t> k = grab(mem, key, key_len);
    uint8_t s[256];
    for (int i = 0; i < 256; ++i) s[i] = static_cast<uint8_t>(i);
    uint8_t j = 0;
    for (int i = 0; i < 256; ++i) {
        j = static_cast<uint8_t>(j + s[i] + k[i % key_len]);
        std::swap(s[i], s[j]);
    }
    mem.write(state, s, 256);
    mem.wr8(state + 256, 0);
    mem.wr8(state + 257, 0);
}

void Kernel::XcRC4Crypt(uint32_t state, uint32_t len, uint32_t data) {
    uint8_t s[256];
    mem.read(state, s, 256);
    uint8_t i = mem.rd8(state + 256), j = mem.rd8(state + 257);
    uint8_t* p = len ? mem.ptr(data, len) : nullptr;
    if (len && !p) return;
    for (uint32_t n = 0; n < len; ++n) {
        i = static_cast<uint8_t>(i + 1);
        j = static_cast<uint8_t>(j + s[i]);
        std::swap(s[i], s[j]);
        p[n] ^= s[static_cast<uint8_t>(s[i] + s[j])];
    }
    mem.write(state, s, 256);
    mem.wr8(state + 256, i);
    mem.wr8(state + 257, j);
}

void Kernel::XcHMAC(uint32_t key, uint32_t key_len, uint32_t d1, uint32_t d1_len, uint32_t d2, uint32_t d2_len, uint32_t out) {
    std::vector<uint8_t> k = grab(mem, key, key_len);
    if (k.size() > 64) {
        Sha1 s;
        s.init();
        s.update(k.data(), k.size());
        uint8_t h[20];
        s.final(h);
        k.assign(h, h + 20);
    }
    k.resize(64, 0);
    uint8_t ipad[64], opad[64];
    for (int i = 0; i < 64; ++i) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5C; }
    const std::vector<uint8_t> a = grab(mem, d1, d1_len), b = grab(mem, d2, d2_len);
    Sha1 in;
    in.init();
    in.update(ipad, 64);
    in.update(a.data(), a.size());
    in.update(b.data(), b.size());
    uint8_t ih[20];
    in.final(ih);
    Sha1 o;
    o.init();
    o.update(opad, 64);
    o.update(ih, 20);
    uint8_t r[20];
    o.final(r);
    mem.write(out, r, 20);
}

}  // namespace ngb::kshim
