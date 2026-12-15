// SPDX-License-Identifier: GPL-3.0-or-later
#include "loc.hpp"

#include <cctype>
#include <cstddef>

namespace ngb::overlay {
namespace {
const char* const kTable[static_cast<int>(Lang::Count)][static_cast<int>(Str::Count)] = {
    {
#define X(id, en, es) en,
        NGB_OVERLAY_STRINGS(X)
#undef X
    },
    {
#define X(id, en, es) es,
        NGB_OVERLAY_STRINGS(X)
#undef X
    },
};
}  // namespace

const char* tr(Lang lang, Str id) {
    int l = static_cast<int>(lang), i = static_cast<int>(id);
    if (l < 0 || l >= static_cast<int>(Lang::Count) || i < 0 || i >= static_cast<int>(Str::Count)) return "?";
    return kTable[l][i];
}

Lang lang_from_code(const std::string& code, Lang sys) {
    std::string c;
    for (char ch : code) c += static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (c == "auto" || c.empty()) return sys;
    if (c.compare(0, 2, "es") == 0 && (c.size() == 2 || c[2] == '-' || c[2] == '_')) return Lang::Es;
    return Lang::En;
}

const char* lang_code(Lang l) { return l == Lang::Es ? "es" : "en"; }

std::string fmt(const char* t, std::initializer_list<std::string> args) {
    std::string out;
    for (const char* p = t; *p; ++p) {
        if (p[0] == '{' && p[1] >= '0' && p[1] <= '9' && p[2] == '}') {
            std::size_t idx = static_cast<std::size_t>(p[1] - '0');
            if (idx < args.size()) { out += *(args.begin() + idx); p += 2; continue; }
        }
        out += *p;
    }
    return out;
}

}  // namespace ngb::overlay
