// SPDX-License-Identifier: GPL-3.0-or-later
// Tiny PNG codec written for this project (no third-party code). Encoder: 8-bit RGBA, adaptive per-row filter,
// LZ77 (hash chains) + fixed-Huffman deflate in a zlib wrapper. Decoder: 8-bit RGBA/RGB/gray non-interlaced PNGs
// with stored, fixed and dynamic deflate blocks (enough to read back our own goldens and most tool output).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "raster.hpp"

namespace ngb::overlay {

std::vector<std::uint8_t> encode_png(const Image& img);
// Returns false and fills *err on malformed or unsupported input.
bool decode_png(const std::uint8_t* data, std::size_t size, Image* out, std::string* err = nullptr);

bool write_file(const std::string& path, const std::vector<std::uint8_t>& bytes);
bool read_file(const std::string& path, std::vector<std::uint8_t>* bytes);

std::uint32_t crc32(const std::uint8_t* d, std::size_t n, std::uint32_t seed = 0);
std::uint32_t adler32(const std::uint8_t* d, std::size_t n);

}  // namespace ngb::overlay
