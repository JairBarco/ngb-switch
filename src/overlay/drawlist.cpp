// SPDX-License-Identifier: GPL-3.0-or-later
#include "drawlist.hpp"

namespace ngb::overlay {

void DrawList::rect(int x, int y, int w, int h, Color c) {
    if (w <= 0 || h <= 0 || c.a == 0) return;
    DrawCmd d;
    d.type = CmdType::Rect;
    d.x = x; d.y = y; d.w = w; d.h = h; d.color = c;
    cmds.push_back(d);
}

void DrawList::frame(int x, int y, int w, int h, int t, Color c) {
    if (w <= 0 || h <= 0 || t <= 0) return;
    if (2 * t >= w || 2 * t >= h) { rect(x, y, w, h, c); return; }
    rect(x, y, w, t, c);
    rect(x, y + h - t, w, t, c);
    rect(x, y + t, t, h - 2 * t, c);
    rect(x + w - t, y + t, t, h - 2 * t, c);
}

void DrawList::text(int x, int y, int scale, Color c, const std::string& s) {
    if (s.empty() || scale < 1 || c.a == 0) return;
    DrawCmd d;
    d.type = CmdType::Text;
    d.x = x; d.y = y; d.scale = scale; d.color = c;
    d.str_off = static_cast<std::uint32_t>(text_pool.size());
    d.str_len = static_cast<std::uint32_t>(s.size());
    text_pool += s;
    cmds.push_back(d);
}

const std::string& DrawList::string_of(const DrawCmd& c, std::string* tmp) const {
    tmp->assign(text_pool, c.str_off, c.str_len);
    return *tmp;
}

std::string fit_text(const std::string& s, int max_chars) {
    if (max_chars <= 0) return std::string();
    const char* p = s.c_str();
    const char* end = p + s.size();
    int n = utf8_length(p);
    if (n <= max_chars) return s;
    int keep = max_chars > 3 ? max_chars - 3 : 0;
    const char* q = p;
    for (int i = 0; i < keep && q < end; ++i) next_codepoint(&q, end);
    std::string out(p, static_cast<std::size_t>(q - p));
    for (int i = 0; i < (max_chars > 3 ? 3 : max_chars); ++i) out += '.';
    return out;
}

}  // namespace ngb::overlay
