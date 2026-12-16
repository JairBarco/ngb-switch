// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: NV2A texture formats decoded to RGBA8 on the CPU (first renderer slice, ADR 0025; RENDERER.md §8).
// Format codes: xemu hw/xbox/nv2a/nv2a_regs.h (NV097_SET_TEXTURE_FORMAT_COLOR_*) at 9896f073e739, read for facts
// only. Swizzled ("SZ") textures store texels in Morton order (x bit first, interleaving while both axes have bits
// left; xemu swizzle.c, (1)); linear ("LU_IMAGE") ones use the pitch from SET_TEXTURE_CONTROL1; DXT blocks follow the
// public S3TC/BC1-3 layout (https://registry.khronos.org/OpenGL/extensions/EXT/EXT_texture_compression_s3tc.txt).
// Palettised, YUV, depth and 16-bit luminance formats are not decoded yet (reported as unsupported).
#pragma once
#include <cstdint>
#include <vector>

namespace ngb::gfx {

struct NvTexFormatInfo {
    bool known = false;
    bool swizzled = false;
    bool linear = false;      // texel coordinates are unnormalised (LU_IMAGE / rectangle textures)
    bool compressed = false;  // DXT: 4x4 blocks
    int bytes_per_texel = 0;  // or bytes per 4x4 block when compressed
};

NvTexFormatInfo nv_tex_format_info(unsigned color_format);

// Bytes the level-0 image occupies (pitch is used for linear formats only).
std::size_t nv_tex_bytes(unsigned color_format, int w, int h, int pitch);

// Decodes level 0 into RGBA8 (top row first). False for unsupported formats or short input.
bool nv_tex_decode(unsigned color_format, const std::uint8_t* src, std::size_t src_len, int w, int h, int pitch,
                   std::vector<std::uint8_t>* rgba);

// Morton swizzle helpers (also used by tests to build synthetic swizzled textures).
std::uint32_t nv_swizzle_offset(int x, int y, int w, int h);  // texel index in a swizzled w x h image

}  // namespace ngb::gfx
