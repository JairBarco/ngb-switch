// SPDX-License-Identifier: GPL-3.0-or-later
#define NGB_TEST_NAME "overlay_font_drawlist"
#include "../platform/check.hpp"

#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "../../src/overlay/drawlist.hpp"
#include "../../src/overlay/font.hpp"
#include "../../src/overlay/raster.hpp"

using namespace ngb::overlay;

static std::string key(std::uint32_t cp) {
    std::uint8_t r[kGlyphH];
    glyph_rows(cp, r);
    return std::string(reinterpret_cast<char*>(r), kGlyphH);
}

TEST(ascii_complete_and_distinct) {
    std::set<std::string> seen;
    for (std::uint32_t c = 0x20; c <= 0x7E; ++c) {
        CHECK(has_glyph(c));
        CHECK(seen.insert(key(c)).second);  // every printable ASCII glyph has its own shape (space is the blank one)
    }
    CHECK(seen.size() == 95);
}

TEST(spanish_set_present_and_distinct_from_base) {
    const char* accented = "áéíóúüñÁÉÍÓÚÜÑ¿¡";
    const char* bases = "aeiouunAEIOUUN?!";
    const char* p = accented;
    const char* end = p + std::strlen(p);
    int i = 0;
    while (p < end) {
        std::uint32_t cp = next_codepoint(&p, end);
        CHECK(has_glyph(cp));
        CHECK(key(cp) != key(static_cast<unsigned char>(bases[i])));
        ++i;
    }
    CHECK(i == 16);
    // all accented glyphs differ from each other too
    std::set<std::string> seen;
    for (std::uint32_t cp : {0xE1u, 0xE9u, 0xEDu, 0xF3u, 0xFAu, 0xFCu, 0xF1u, 0xC1u, 0xC9u, 0xCDu, 0xD3u, 0xDAu, 0xDCu, 0xD1u, 0xBFu, 0xA1u})
        seen.insert(key(cp));
    CHECK(seen.size() == 16);
}

TEST(glyphs_stay_inside_cell_columns) {
    // design columns are 1..5 of the 8-bit row, accents use columns 1..4
    for (std::uint32_t c : {0x20u, 0x41u, 0x57u, 0x6Du, 0x7Eu, 0xE1u, 0xD1u, 0xFCu}) {
        std::uint8_t r[kGlyphH];
        glyph_rows(c, r);
        for (int y = 0; y < kGlyphH; ++y) CHECK((r[y] & ~0x7C) == 0);
    }
}

TEST(inverted_marks_are_vertical_flips) {
    std::uint8_t q[kGlyphH], iq[kGlyphH];
    glyph_rows('?', q);
    glyph_rows(0xBF, iq);
    for (int y = 2; y <= 13; ++y) CHECK(iq[y] == q[15 - y]);
}

TEST(em_dash_and_ellipsis_have_glyphs) {
    std::uint8_t r[kGlyphH];
    CHECK(glyph_rows(0x2014, r) && r[8] == 0xFF && r[9] == 0xFF && r[3] == 0);
    CHECK(glyph_rows(0x2026, r) && r[12] == 0x92 && r[13] == 0x92 && r[8] == 0);
}

TEST(missing_glyph_is_a_box_and_reported) {
    std::uint8_t r[kGlyphH];
    CHECK(!glyph_rows(0x4E2D, r));
    CHECK(r[3] == 0x7E && r[13] == 0x7E && r[8] == 0x42);
    CHECK(!has_glyph(0x7F));
    CHECK(!has_glyph(0x80));
}

TEST(utf8_decoding) {
    const char* s = "a\xC3\xA1\xE2\x82\xAC";  // a, a-acute, euro sign
    const char* p = s;
    const char* e = s + 6;
    CHECK(next_codepoint(&p, e) == 'a');
    CHECK(next_codepoint(&p, e) == 0xE1);
    CHECK(next_codepoint(&p, e) == 0x20AC);
    CHECK(p == e);
    CHECK(utf8_length("a\xC3\xB1o") == 3);
    CHECK(utf8_length("") == 0);
    const char* bad = "\xC0\x80x";  // overlong NUL
    const char* b = bad;
    CHECK(next_codepoint(&b, bad + 3) == 0xFFFD);
    CHECK(b == bad + 1);
    const char* tr = "\xE2\x82";  // truncated
    const char* t = tr;
    CHECK(next_codepoint(&t, tr + 2) == 0xFFFD);
    const char* lone = "\x80";
    const char* l = lone;
    CHECK(next_codepoint(&l, lone + 1) == 0xFFFD);
    const char* sur = "\xED\xA0\x80";  // surrogate
    const char* su = sur;
    CHECK(next_codepoint(&su, sur + 3) == 0xFFFD);
}

TEST(fit_text_truncates_with_ellipsis) {
    CHECK(fit_text("hello", 10) == "hello");
    CHECK(fit_text("hello world", 8) == "hello...");
    CHECK(fit_text("año nuevo largo", 8) == "año n...");  // counts code points, not bytes
    CHECK(fit_text("abc", 0).empty());
    CHECK(fit_text("abcdef", 2) == "..");
}

TEST(drawlist_records_commands) {
    DrawList d;
    d.rect(1, 2, 3, 4, rgba(1, 2, 3));
    d.rect(0, 0, 0, 5, rgba(1, 2, 3));      // empty: dropped
    d.rect(0, 0, 5, 5, rgba(1, 2, 3, 0));   // transparent: dropped
    d.text(5, 6, 2, rgba(9, 9, 9), "hi");
    d.text(5, 6, 2, rgba(9, 9, 9), "");     // empty: dropped
    d.frame(0, 0, 10, 10, 1, rgba(5, 5, 5));
    CHECK(d.cmds.size() == 2 + 4);
    std::string tmp;
    CHECK(d.string_of(d.cmds[1], &tmp) == "hi");
    d.clear();
    CHECK(d.cmds.empty() && d.text_pool.empty());
    d.frame(0, 0, 4, 4, 3, rgba(5, 5, 5));  // thickness covers the box: a single rect
    CHECK(d.cmds.size() == 1);
}

TEST(raster_text_matches_glyph_bitmap) {
    Image img(20, 20, rgba(0, 0, 0));
    DrawList d;
    d.text(2, 1, 1, rgba(255, 255, 255), "H");
    render(d, img);
    std::uint8_t rows[kGlyphH];
    glyph_rows('H', rows);
    int lit = 0;
    for (int y = 0; y < kGlyphH; ++y)
        for (int x = 0; x < kGlyphW; ++x) {
            bool on = rows[y] & (0x80 >> x);
            CHECK((img.at(2 + x, 1 + y).r == 255) == on);
            lit += on;
        }
    CHECK(lit > 20);
}

TEST(raster_scale_alpha_and_clipping) {
    Image img(8, 8, rgba(0, 0, 0));
    DrawList d;
    d.rect(-5, -5, 10, 10, rgba(200, 0, 0, 128));   // clipped to the corner
    d.rect(6, 6, 10, 10, rgba(0, 200, 0));          // clipped on the right/bottom
    d.text(-100, -100, 3, rgba(1, 1, 1), "clip");   // entirely outside: no crash
    d.text(6, 6, 4, rgba(1, 1, 1), "WW");           // partially outside
    render(d, img);
    CHECK(img.at(0, 0).r == 100);                    // (200*128 + 0*127 + 127) / 255
    CHECK(img.at(4, 4).r == 100 && img.at(5, 5).r == 0);
    CHECK(img.at(7, 7).g == 200 || img.at(7, 7).r == 1);
    Image a(4, 4, rgba(5, 5, 5)), b(4, 4, rgba(5, 5, 5));
    CHECK(diff_pixels(a, b) == 0);
    b.set(1, 1, rgba(9, 5, 5));
    CHECK(diff_pixels(a, b) == 1);
    CHECK(diff_pixels(a, b, 4) == 0);
    Image c(5, 4);
    CHECK(diff_pixels(a, c) == 20);
}

TEST(rendering_is_deterministic) {
    Image a(64, 40), b(64, 40);
    fill_test_backdrop(a);
    fill_test_backdrop(b);
    DrawList d;
    d.text(3, 3, 2, rgba(255, 255, 255), "Resolución ñ");
    render(d, a);
    render(d, b);
    CHECK(a.rgba == b.rgba);
}
