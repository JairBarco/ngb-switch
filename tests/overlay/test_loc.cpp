// SPDX-License-Identifier: GPL-3.0-or-later
#define NGB_TEST_NAME "overlay_loc"
#include "../platform/check.hpp"

#include <cstring>
#include <string>

#include "../../src/overlay/font.hpp"
#include "../../src/overlay/loc.hpp"

using namespace ngb::overlay;

static int placeholders(const char* s) {
    int n = 0;
    for (; *s; ++s)
        if (s[0] == '{' && s[1] >= '0' && s[1] <= '9' && s[2] == '}') n |= 1 << (s[1] - '0');
    return n;
}

TEST(every_string_exists_in_both_languages) {
    for (int l = 0; l < static_cast<int>(Lang::Count); ++l)
        for (int i = 0; i < static_cast<int>(Str::Count); ++i) {
            const char* s = tr(static_cast<Lang>(l), static_cast<Str>(i));
            CHECK(s != nullptr && s[0] != '\0');
        }
    CHECK(static_cast<int>(Str::Count) > 80);
}

TEST(placeholders_match_between_languages) {
    for (int i = 0; i < static_cast<int>(Str::Count); ++i)
        CHECK(placeholders(tr(Lang::En, static_cast<Str>(i))) == placeholders(tr(Lang::Es, static_cast<Str>(i))));
}

TEST(every_code_point_has_a_glyph) {
    int bad = 0;
    for (int l = 0; l < static_cast<int>(Lang::Count); ++l)
        for (int i = 0; i < static_cast<int>(Str::Count); ++i) {
            const char* p = tr(static_cast<Lang>(l), static_cast<Str>(i));
            const char* end = p + std::strlen(p);
            while (p < end) {
                std::uint32_t cp = next_codepoint(&p, end);
                if (!has_glyph(cp)) { ++bad; std::printf("  no glyph U+%04X in string %d lang %d\n", cp, i, l); }
            }
        }
    CHECK(bad == 0);
}

TEST(spanish_differs_where_it_should) {
    CHECK(std::string(tr(Lang::Es, Str::PageGraphics)) == "Gráficos");
    CHECK(std::string(tr(Lang::En, Str::PageGraphics)) == "Graphics");
    CHECK(std::string(tr(Lang::Es, Str::ConfirmTitle)) == "¿Mantener este ajuste?");
    int different = 0;
    for (int i = 0; i < static_cast<int>(Str::Count); ++i)
        if (std::strcmp(tr(Lang::En, static_cast<Str>(i)), tr(Lang::Es, static_cast<Str>(i))) != 0) ++different;
    CHECK(different > 60);  // most strings are really translated
}

TEST(language_code_resolution) {
    CHECK(lang_from_code("es") == Lang::Es);
    CHECK(lang_from_code("ES") == Lang::Es);
    CHECK(lang_from_code("es-MX") == Lang::Es);
    CHECK(lang_from_code("es_ES") == Lang::Es);
    CHECK(lang_from_code("en") == Lang::En);
    CHECK(lang_from_code("fr") == Lang::En);        // unknown: English
    CHECK(lang_from_code("esperanto") == Lang::En);  // not "es" followed by a separator
    CHECK(lang_from_code("auto", Lang::Es) == Lang::Es);
    CHECK(lang_from_code("", Lang::Es) == Lang::Es);
    CHECK(std::string(lang_code(Lang::Es)) == "es");
}

TEST(format_substitution) {
    CHECK(fmt("a {0} b {1}", {"x", "y"}) == "a x b y");
    CHECK(fmt("{1}{0}", {"1", "2"}) == "21");
    CHECK(fmt("{0} {1}", {"only"}) == "only {1}");
    CHECK(fmt("no placeholders", {"x"}) == "no placeholders");
    CHECK(tr_fmt(Lang::Es, Str::ConfirmBody, {"7"}) == "Se revertirá en 7 s");
    CHECK(tr(Lang::Count, Str::Title)[0] == '?');
}
