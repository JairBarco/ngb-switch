// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-switch gfx: RGBA8 images for the synthetic-scene harness: PAM (goldens) read/write, PNG write (diff images
// for CI artifacts; stored deflate blocks, no compression library), tolerance comparison with a mask, diff image,
// and the box downscale used to compare scaled renders with 1x (RENDERER.md §16.1).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ngb::gfx {

struct Image {
    int w = 0, h = 0;
    std::vector<std::uint8_t> rgba;  // row-major, top row first
    Image() = default;
    Image(int w_, int h_) : w(w_), h(h_), rgba(static_cast<std::size_t>(w_) * h_ * 4, 0) {}
    std::uint8_t* px(int x, int y) { return &rgba[(static_cast<std::size_t>(y) * w + x) * 4]; }
    const std::uint8_t* px(int x, int y) const { return &rgba[(static_cast<std::size_t>(y) * w + x) * 4]; }
};

// PAM (netpbm "P7", TUPLTYPE RGB_ALPHA): trivially parseable, used for committed goldens.
std::vector<std::uint8_t> encode_pam(const Image& img);
bool decode_pam(const std::vector<std::uint8_t>& data, Image* out);
std::vector<std::uint8_t> encode_png(const Image& img);
bool write_file_bytes(const std::string& path, const std::vector<std::uint8_t>& data);
bool read_file_bytes(const std::string& path, std::vector<std::uint8_t>* data);

struct CompareResult {
    int max_delta = 0;            // largest per-channel difference over compared pixels
    double mean_delta = 0;        // mean per-channel difference over compared pixels
    std::size_t over_tolerance = 0;  // pixels with any channel difference above the tolerance
    std::size_t compared = 0, masked = 0;
    bool size_mismatch = false;
    bool pass(int tolerance) const { return !size_mismatch && max_delta <= tolerance; }
};
// mask: optional, one byte per pixel; non-zero = ignore (edges). Alpha is compared too.
CompareResult compare_images(const Image& a, const Image& b, const std::vector<std::uint8_t>* mask, int tolerance);
// |a - b| x 8 in RGB; masked pixels blue; differences above tolerance red-tinted. Same size required.
Image diff_image(const Image& a, const Image& b, const std::vector<std::uint8_t>* mask, int tolerance);
// Box filter by an integer factor (sizes must divide); a mask pixel is set if any source pixel is masked.
Image box_downscale(const Image& img, int factor);
std::vector<std::uint8_t> box_downscale_mask(const std::vector<std::uint8_t>& mask, int w, int h, int factor);

}  // namespace ngb::gfx
