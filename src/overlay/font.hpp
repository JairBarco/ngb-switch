// SPDX-License-Identifier: GPL-3.0-or-later
// Built-in 8x16 bitmap font for the overlay menu. Authored from scratch for this project (see font.cpp: the glyph
// shapes are our own 5-column designs, no third-party font data was consulted or copied). Coverage: ASCII 0x20-0x7E
// plus the Spanish set (a e i o u with acute, u with diaeresis, n with tilde, upper-case forms, inverted ? and !), the
// em dash U+2014 and the ellipsis U+2026 (the first-boot restart notice).
// Design: docs/architecture/OVERLAY_MENU.md section 5.
#pragma once
#include <cstdint>

namespace ngb::overlay {

constexpr int kGlyphW = 8;
constexpr int kGlyphH = 16;

// Fills rows[0..15] (bit 7 = leftmost pixel). Returns false when the code point has no glyph; rows then holds
// the "missing glyph" box, so callers can draw it unconditionally.
bool glyph_rows(std::uint32_t codepoint, std::uint8_t rows[kGlyphH]);
bool has_glyph(std::uint32_t codepoint);

// Decodes one UTF-8 sequence starting at *p. Advances *p. Malformed bytes yield U+FFFD, one byte at a time.
std::uint32_t next_codepoint(const char** p, const char* end);

// Number of code points in a UTF-8 string (malformed bytes count as one each).
int utf8_length(const char* s);

}  // namespace ngb::overlay
