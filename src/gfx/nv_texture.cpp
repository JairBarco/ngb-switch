// SPDX-License-Identifier: GPL-3.0-or-later
#include "nv_texture.hpp"

#include <cstring>

namespace ngb::gfx {

namespace {

enum Kind : std::uint8_t { kNone, kY8, kAY8, kA8, kA8Y8, kA1R5G5B5, kX1R5G5B5, kA4R4G4B4, kR5G6B5, kA8R8G8B8, kX8R8G8B8,
                           kA8B8G8R8, kB8G8R8A8, kR8G8B8A8, kDxt1, kDxt3, kDxt5, kI8, kYuy2, kUyvy, kG8B8 };

struct Entry {
    Kind kind;
    bool swizzled, linear;
};

Entry entry(unsigned f) {
    switch (f) {
    case 0x00: return {kY8, true, false};
    case 0x01: return {kAY8, true, false};
    case 0x02: return {kA1R5G5B5, true, false};
    case 0x03: return {kX1R5G5B5, true, false};
    case 0x04: return {kA4R4G4B4, true, false};
    case 0x05: return {kR5G6B5, true, false};
    case 0x06: return {kA8R8G8B8, true, false};
    case 0x07: return {kX8R8G8B8, true, false};
    case 0x0B: return {kI8, true, false};  // SZ_I8_A8R8G8B8: 8-bit index into an A8R8G8B8 palette
    case 0x0C: return {kDxt1, false, false};
    case 0x0E: return {kDxt3, false, false};
    case 0x0F: return {kDxt5, false, false};
    case 0x10: return {kA1R5G5B5, false, true};
    case 0x11: return {kR5G6B5, false, true};
    case 0x12: return {kA8R8G8B8, false, true};
    case 0x13: return {kY8, false, true};
    case 0x19: return {kA8, true, false};
    case 0x1A: return {kA8Y8, true, false};
    case 0x1B: return {kAY8, false, true};
    case 0x1C: return {kX1R5G5B5, false, true};
    case 0x1D: return {kA4R4G4B4, false, true};
    case 0x1E: return {kX8R8G8B8, false, true};
    case 0x1F: return {kA8, false, true};
    case 0x20: return {kA8Y8, false, true};
    case 0x24: return {kYuy2, false, true};  // LC_IMAGE_CR8YB8CB8YA8: Y0 U Y1 V per texel pair (xemu: YUY2, (1))
    case 0x25: return {kUyvy, false, true};  // LC_IMAGE_YB8CR8YA8CB8: U Y0 V Y1 (UYVY, (1))
    case 0x28: return {kG8B8, true, false};  // SZ_G8B8: B in the low byte, G in the high one (bump du/dv maps)
    case 0x3A: return {kA8B8G8R8, true, false};
    case 0x3B: return {kB8G8R8A8, true, false};
    case 0x3C: return {kR8G8B8A8, true, false};
    case 0x3F: return {kA8B8G8R8, false, true};
    case 0x40: return {kB8G8R8A8, false, true};
    case 0x41: return {kR8G8B8A8, false, true};
    default: return {kNone, false, false};
    }
}

int texel_bytes(Kind k) {
    switch (k) {
    case kY8: case kAY8: case kA8: case kI8: return 1;
    case kA8Y8: case kA1R5G5B5: case kX1R5G5B5: case kA4R4G4B4: case kR5G6B5: case kYuy2: case kUyvy: case kG8B8: return 2;
    case kDxt1: return 8;
    case kDxt3: case kDxt5: return 16;
    case kNone: return 0;
    default: return 4;
    }
}

inline std::uint8_t ex5(unsigned v) { return static_cast<std::uint8_t>((v << 3) | (v >> 2)); }
inline std::uint8_t ex6(unsigned v) { return static_cast<std::uint8_t>((v << 2) | (v >> 4)); }
inline std::uint8_t ex4(unsigned v) { return static_cast<std::uint8_t>(v * 17); }

void texel(Kind k, const std::uint8_t* p, std::uint8_t* o) {
    std::uint32_t v = 0;
    std::memcpy(&v, p, static_cast<std::size_t>(texel_bytes(k)));
    switch (k) {
    case kY8: o[0] = o[1] = o[2] = p[0]; o[3] = 255; break;
    case kAY8: o[0] = o[1] = o[2] = o[3] = p[0]; break;
    case kA8: o[0] = o[1] = o[2] = 255; o[3] = p[0]; break;  // rgb = 1 (xemu gl/constants.h swizzle)
    case kA8Y8: o[0] = o[1] = o[2] = p[0]; o[3] = p[1]; break;
    case kA1R5G5B5: o[0] = ex5((v >> 10) & 31); o[1] = ex5((v >> 5) & 31); o[2] = ex5(v & 31); o[3] = (v & 0x8000) ? 255 : 0; break;
    case kX1R5G5B5: o[0] = ex5((v >> 10) & 31); o[1] = ex5((v >> 5) & 31); o[2] = ex5(v & 31); o[3] = 255; break;
    case kA4R4G4B4: o[0] = ex4((v >> 8) & 15); o[1] = ex4((v >> 4) & 15); o[2] = ex4(v & 15); o[3] = ex4((v >> 12) & 15); break;
    case kR5G6B5: o[0] = ex5((v >> 11) & 31); o[1] = ex6((v >> 5) & 63); o[2] = ex5(v & 31); o[3] = 255; break;
    case kA8R8G8B8: o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = p[3]; break;
    case kX8R8G8B8: o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = 255; break;
    case kA8B8G8R8: o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = p[3]; break;
    case kB8G8R8A8: o[0] = p[1]; o[1] = p[2]; o[2] = p[3]; o[3] = p[0]; break;
    case kR8G8B8A8: o[0] = p[3]; o[1] = p[2]; o[2] = p[1]; o[3] = p[0]; break;
    // Signed bytes kept as they are (NvTexture::snorm): r = 0, g = G, b = B, a = 1 (127). A bump-env stage reads only
    // (b, g). r is 0, not 1: a combiner that also reads the du/dv stage itself (the level-2 lake) must not get a
    // constant red (rc11 console, flat red water); 0 is the colour rc10 gave it (undecoded). (U) for r and a.
    case kG8B8: o[0] = 0; o[1] = p[1]; o[2] = p[0]; o[3] = 127; break;
    default: o[0] = o[1] = o[2] = o[3] = 0; break;
    }
}

void rgb565(std::uint16_t c, int* r, int* g, int* b) {
    *r = ex5((c >> 11) & 31);
    *g = ex6((c >> 5) & 63);
    *b = ex5(c & 31);
}

void decode_block(Kind k, const std::uint8_t* blk, std::uint8_t out[16][4]) {
    const std::uint8_t* cb = k == kDxt1 ? blk : blk + 8;
    std::uint16_t c0, c1;
    std::memcpy(&c0, cb, 2);
    std::memcpy(&c1, cb + 2, 2);
    std::uint32_t idx;
    std::memcpy(&idx, cb + 4, 4);
    int pal[4][4];
    rgb565(c0, &pal[0][0], &pal[0][1], &pal[0][2]);
    rgb565(c1, &pal[1][0], &pal[1][1], &pal[1][2]);
    pal[0][3] = pal[1][3] = pal[2][3] = 255;
    pal[3][3] = 255;
    if (k != kDxt1 || c0 > c1) {
        for (int i = 0; i < 3; ++i) {
            pal[2][i] = (2 * pal[0][i] + pal[1][i]) / 3;
            pal[3][i] = (pal[0][i] + 2 * pal[1][i]) / 3;
        }
    } else {
        for (int i = 0; i < 3; ++i) {
            pal[2][i] = (pal[0][i] + pal[1][i]) / 2;
            pal[3][i] = 0;
        }
        pal[3][3] = 0;  // DXT1 transparent black
    }
    for (int i = 0; i < 16; ++i) {
        const int s = (idx >> (2 * i)) & 3;
        for (int c = 0; c < 4; ++c) out[i][c] = static_cast<std::uint8_t>(pal[s][c]);
    }
    if (k == kDxt3) {
        for (int i = 0; i < 16; ++i) out[i][3] = ex4((blk[i / 2] >> (4 * (i & 1))) & 15);
    } else if (k == kDxt5) {
        const int a0 = blk[0], a1 = blk[1];
        int ap[8] = {a0, a1, 0, 0, 0, 0, 0, 0};
        if (a0 > a1) {
            for (int i = 1; i < 7; ++i) ap[i + 1] = ((7 - i) * a0 + i * a1) / 7;
        } else {
            for (int i = 1; i < 5; ++i) ap[i + 1] = ((5 - i) * a0 + i * a1) / 5;
            ap[6] = 0;
            ap[7] = 255;
        }
        std::uint64_t bits = 0;
        for (int i = 0; i < 6; ++i) bits |= static_cast<std::uint64_t>(blk[2 + i]) << (8 * i);
        for (int i = 0; i < 16; ++i) out[i][3] = static_cast<std::uint8_t>(ap[(bits >> (3 * i)) & 7]);
    }
}

}  // namespace

std::uint32_t nv_swizzle_offset(int x, int y, int w, int h) {
    std::uint32_t off = 0;
    unsigned shift = 0;
    for (int i = 1; i < w || i < h; i <<= 1) {
        if (i < w) {
            if (x & i) off |= 1u << shift;
            ++shift;
        }
        if (i < h) {
            if (y & i) off |= 1u << shift;
            ++shift;
        }
    }
    return off;
}

NvTexFormatInfo nv_tex_format_info(unsigned f) {
    const Entry e = entry(f);
    NvTexFormatInfo i;
    if (e.kind == kNone) return i;
    i.known = true;
    i.swizzled = e.swizzled;
    i.linear = e.linear;
    i.compressed = e.kind == kDxt1 || e.kind == kDxt3 || e.kind == kDxt5;
    i.bytes_per_texel = texel_bytes(e.kind);
    return i;
}

std::size_t nv_tex_bytes(unsigned f, int w, int h, int pitch) {
    const NvTexFormatInfo i = nv_tex_format_info(f);
    if (!i.known || w <= 0 || h <= 0) return 0;
    if (i.compressed) return static_cast<std::size_t>((w + 3) / 4) * static_cast<std::size_t>((h + 3) / 4) * i.bytes_per_texel;
    if (i.linear) {
        // YUY2/UYVY decode texels in pairs (4 bytes per pair): an odd width still reads its last pair whole.
        const Kind k = entry(f).kind;
        const std::size_t wb = (k == kYuy2 || k == kUyvy) ? static_cast<std::size_t>((w + 1) & ~1) : static_cast<std::size_t>(w);
        return static_cast<std::size_t>(pitch) * static_cast<std::size_t>(h - 1) + wb * i.bytes_per_texel;
    }
    return static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * i.bytes_per_texel;
}

bool nv_tex_decode(unsigned f, const std::uint8_t* src, std::size_t len, int w, int h, int pitch,
                   std::vector<std::uint8_t>* rgba, const std::uint8_t* palette, std::size_t palette_entries) {
    const Entry e = entry(f);
    const NvTexFormatInfo info = nv_tex_format_info(f);
    if (!info.known || !src || w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;
    if (e.kind == kI8 && (!palette || palette_entries == 0)) return false;
    if (len < nv_tex_bytes(f, w, h, pitch)) return false;
    rgba->assign(static_cast<std::size_t>(w) * h * 4, 0);
    if (info.compressed) {
        const int bw = (w + 3) / 4;
        for (int by = 0; by < (h + 3) / 4; ++by)
            for (int bx = 0; bx < bw; ++bx) {
                std::uint8_t px[16][4];
                decode_block(e.kind, src + (static_cast<std::size_t>(by) * bw + bx) * info.bytes_per_texel, px);
                for (int i = 0; i < 16; ++i) {
                    const int x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                    if (x < w && y < h) std::memcpy(&(*rgba)[(static_cast<std::size_t>(y) * w + x) * 4], px[i], 4);
                }
            }
        return true;
    }
    const int bpt = info.bytes_per_texel;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const std::size_t off = info.swizzled ? static_cast<std::size_t>(nv_swizzle_offset(x, y, w, h)) * bpt
                                                  : static_cast<std::size_t>(y) * pitch + static_cast<std::size_t>(x) * bpt;
            std::uint8_t* o = &(*rgba)[(static_cast<std::size_t>(y) * w + x) * 4];
            if (e.kind == kYuy2 || e.kind == kUyvy) {
                // BT.601 limited range (U: the NV2A's exact conversion is not documented publicly).
                const std::uint8_t* pr = src + static_cast<std::size_t>(y) * pitch + static_cast<std::size_t>(x & ~1) * 2;
                const bool yuy2 = e.kind == kYuy2;
                const double Y = (yuy2 ? pr[(x & 1) * 2] : pr[1 + (x & 1) * 2]) - 16.0;
                const double U = (yuy2 ? pr[1] : pr[0]) - 128.0, V = (yuy2 ? pr[3] : pr[2]) - 128.0;
                auto c8 = [](double v) { return static_cast<std::uint8_t>(v < 0 ? 0 : v > 255 ? 255 : v + 0.5); };
                o[0] = c8(1.164 * Y + 1.596 * V);
                o[1] = c8(1.164 * Y - 0.813 * V - 0.391 * U);
                o[2] = c8(1.164 * Y + 2.018 * U);
                o[3] = 255;
                continue;
            }
            if (e.kind == kI8) {
                const std::size_t i = src[off];
                if (i < palette_entries) texel(kA8R8G8B8, palette + 4 * i, o);  // outside the palette: (0, 0, 0, 0) (U)
                continue;
            }
            texel(e.kind, src + off, o);
        }
    return true;
}

}  // namespace ngb::gfx
