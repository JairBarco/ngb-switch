// SPDX-License-Identifier: GPL-3.0-or-later
#include "menu_view.hpp"

#include <algorithm>

namespace ngb::overlay {

Theme theme_for(bool hc) {
    Theme t;
    if (!hc) {
        t.dim = rgba(0, 0, 0, 150);
        t.panel = rgba(18, 20, 28, 238);
        t.edge = rgba(90, 100, 130);
        t.text = rgba(235, 238, 245);
        t.text_dim = rgba(140, 146, 160);
        t.focus_bg = rgba(48, 64, 110);
        t.focus_edge = rgba(120, 160, 255);
        t.focus_text = t.text;
        t.good = rgba(90, 220, 120);
        t.warn = rgba(240, 200, 70);
        t.grey = rgba(130, 130, 140);
        t.bad = rgba(240, 90, 90);
        t.accent = rgba(140, 200, 255);
    } else {
        t.dim = rgba(0, 0, 0, 200);
        t.panel = rgba(0, 0, 0, 255);
        t.edge = rgba(255, 255, 255);
        t.text = rgba(255, 255, 255);
        t.text_dim = rgba(200, 200, 200);
        t.focus_bg = rgba(255, 255, 0);
        t.focus_edge = rgba(255, 255, 255);
        t.focus_text = rgba(0, 0, 0);
        t.good = rgba(0, 255, 0);
        t.warn = rgba(255, 160, 0);
        t.grey = rgba(170, 170, 170);
        t.bad = rgba(255, 80, 80);
        t.accent = rgba(0, 255, 255);
    }
    return t;
}

int ui_scale(int h, bool large) { return (h >= 600 ? 2 : 1) + (large ? 1 : 0); }

namespace {

struct Seg { std::string text; Color color; };

// Greedy wrap of segments (separated by two spaces) into lines of at most max_chars code points.
std::vector<std::vector<Seg>> wrap(const std::vector<Seg>& segs, int max_chars) {
    std::vector<std::vector<Seg>> lines(1);
    int used = 0;
    for (const Seg& s : segs) {
        int n = utf8_length(s.text.c_str()) + 2;
        if (used > 0 && used + n > max_chars) { lines.emplace_back(); used = 0; }
        lines.back().push_back(s);
        used += n;
    }
    return lines;
}

// The status row: one line next to the build id; a text that does not fit wraps onto a second, full-width line above it (rc11
// console: "Overclock failed: <reason>" was cut off after a few words). Returns the lines top-down, at most two.
std::vector<std::string> status_rows(const std::string& st, int inner_chars, int bottom_chars) {
    std::vector<std::string> out;
    if (st.empty()) return out;
    if (utf8_length(st.c_str()) <= bottom_chars) { out.push_back(st); return out; }
    // Byte offset of the last space within the first inner_chars code points.
    std::size_t cut = std::string::npos;
    int cps = 0;
    for (std::size_t i = 0; i < st.size() && cps <= inner_chars; ++i) {
        const unsigned char c = static_cast<unsigned char>(st[i]);
        if ((c & 0xC0) == 0x80) continue;
        if (c == ' ' && cps > 0) cut = i;
        ++cps;
    }
    if (cut == std::string::npos) { out.push_back(fit_text(st, bottom_chars)); return out; }
    out.push_back(st.substr(0, cut));
    out.push_back(fit_text(st.substr(cut + 1), bottom_chars));
    return out;
}

int status_bottom_chars(const Menu& m, int inner_chars) {
    const int id_chars = static_cast<int>(m.build_id().size());
    const bool show_id = id_chars > 0 && inner_chars >= id_chars + 12;
    return show_id ? inner_chars - id_chars - 2 : inner_chars;
}

std::vector<Seg> hint_segments(const std::string& hint, Color c) {
    std::vector<Seg> v;
    std::size_t pos = 0;
    while (pos < hint.size()) {
        std::size_t e = hint.find("  ", pos);
        if (e == std::string::npos) e = hint.size();
        v.push_back({hint.substr(pos, e - pos), c});
        pos = e;
        while (pos < hint.size() && hint[pos] == ' ') ++pos;
    }
    return v;
}

char marker_of(ApplyPolicy p) {
    switch (p) {
        case ApplyPolicy::Immediate: return '+';
        case ApplyPolicy::Later: return '!';
        case ApplyPolicy::Inactive: return '~';
        case ApplyPolicy::ReadOnly: return '-';
        default: return ' ';
    }
}

Color policy_color(const Theme& t, ApplyPolicy p) {
    switch (p) {
        case ApplyPolicy::Immediate: return t.good;
        case ApplyPolicy::Later: case ApplyPolicy::Inactive: return t.warn;
        case ApplyPolicy::ReadOnly: return t.grey;
        default: return t.text;
    }
}

// The help strip under the rows (rc13): the focused row's one-line help, in a fixed band so rows never reflow when focus moves.
// 70 columns hold every help text on one line (1280x720, normal text); narrower panels (large text) reserve two lines and wrap.
constexpr int kHelpOneLine = 70;
int help_rows(int inner_chars) { return inner_chars >= kHelpOneLine ? 1 : 2; }

std::vector<std::string> help_lines(const std::string& text, int inner_chars) {
    const int n = help_rows(inner_chars);
    std::vector<std::string> out;
    if (text.empty()) return out;
    std::string rest = text;
    while (static_cast<int>(out.size()) + 1 < n && utf8_length(rest.c_str()) > inner_chars) {
        std::size_t cut = std::string::npos;
        int cps = 0;
        for (std::size_t i = 0; i < rest.size() && cps <= inner_chars; ++i) {
            const unsigned char c = static_cast<unsigned char>(rest[i]);
            if ((c & 0xC0) == 0x80) continue;
            if (c == ' ' && cps > 0) cut = i;
            ++cps;
        }
        if (cut == std::string::npos) break;
        out.push_back(rest.substr(0, cut));
        rest = rest.substr(cut + 1);
    }
    out.push_back(fit_text(rest, inner_chars));
    return out;
}

std::string focused_help(const Menu& m, const std::vector<ItemView>& items) {
    return m.focus() >= 0 && m.focus() < static_cast<int>(items.size()) ? items[m.focus()].help : std::string();
}

std::string status_line(const Menu& m) {
    const Lang L = m.lang();
    if (!m.status().empty()) return m.status();
    if (!m.notice_text().empty()) return m.notice_text();
    if (m.pending_count() > 0) return tr_fmt(L, Str::PendingBanner, {std::to_string(m.pending_count())});
    if (m.dirty()) return tr(L, Str::UnsavedBanner);
    return std::string();
}

}  // namespace

Layout compute_layout(const Menu& m, int W, int H) {
    Layout l;
    l.surface_w = W; l.surface_h = H;
    const int S = ui_scale(H, m.large_text());
    l.scale = S;
    const int cw = kGlyphW * S, ch = kGlyphH * S;
    const int lh = ch + 4 * S;           // row and header line height
    const int pad = 6 * S;
    const int pw = m.large_text() ? W - 2 * cw : std::min(W - 4 * cw, 80 * cw);
    const int ph = H - 4 * cw;
    l.panel = Rect{(W - pw) / 2, (H - ph) / 2, pw, ph};
    const int inner_chars = (pw - 2 * pad) / cw;
    const Lang L = m.lang();

    int y = l.panel.y + pad;
    y += lh;  // title line
    // tabs
    int total = 0;
    for (int i = 0; i < kPageCount; ++i) total += (utf8_length(page_name(L, static_cast<Page>(i))) + 3) * cw;
    l.compact_tabs = total > pw - 2 * pad;
    const int tabs_y = y;
    l.tabs_y = tabs_y;
    if (!l.compact_tabs) {
        int x = l.panel.x + pad;
        for (int i = 0; i < kPageCount; ++i) {
            int w = (utf8_length(page_name(L, static_cast<Page>(i))) + 3) * cw;
            l.tabs[i] = Rect{x, tabs_y, w, lh};
            x += w;
        }
    } else {
        l.tab_prev = Rect{l.panel.x + pad, tabs_y, 3 * cw, lh};
        l.tab_next = Rect{l.panel.x + pw - pad - 3 * cw, tabs_y, 3 * cw, lh};
    }
    y += lh + pad;

    // footer: legend (if room), hint, status
    std::vector<ItemView> items = m.items();
    const Theme th = theme_for(m.high_contrast());
    std::vector<Seg> legend_segs;
    bool any_inactive = false;
    for (const ItemView& it : items) any_inactive |= it.policy == ApplyPolicy::Inactive;
    legend_segs.push_back({std::string("+ ") + tr(L, Str::FlagNow), th.good});
    legend_segs.push_back({std::string("! ") + tr(L, Str::FlagLater), th.warn});
    if (any_inactive) legend_segs.push_back({std::string("~ ") + tr(L, Str::FlagInactive), th.warn});
    legend_segs.push_back({std::string("- ") + tr(L, Str::FlagReadOnly), th.grey});
    auto legend_lines = wrap(legend_segs, inner_chars);
    auto hint_lines = wrap(hint_segments(tr(L, Str::HintMain), th.text_dim), inner_chars);
    const int status_lines = std::max<int>(1, static_cast<int>(status_rows(status_line(m), inner_chars, status_bottom_chars(m, inner_chars)).size()));
    int footer_lines = static_cast<int>(hint_lines.size()) + status_lines + help_rows(inner_chars);
    const int rows_top = y;
    int avail = l.panel.y + ph - pad - rows_top;
    int with_legend = footer_lines + static_cast<int>(legend_lines.size());
    int rows_with_legend = (avail - with_legend * lh) / lh;
    if (rows_with_legend >= 6 || items.size() <= static_cast<std::size_t>(std::max(0, rows_with_legend))) footer_lines = with_legend;
    l.visible_rows = std::max(1, (avail - footer_lines * lh) / lh);
    l.first_item = m.first_visible(l.visible_rows);
    int ry = rows_top;
    for (int i = l.first_item; i < static_cast<int>(items.size()) && i < l.first_item + l.visible_rows; ++i) {
        RowRect rr;
        rr.r = Rect{l.panel.x + pad, ry, pw - 2 * pad, lh};
        int vw = std::min(rr.r.w / 2, 30 * cw);
        rr.value = Rect{rr.r.x + rr.r.w - vw, ry, vw, lh};
        rr.item = i;
        l.rows.push_back(rr);
        ry += lh;
    }
    // dialog buttons
    const int dw = std::min(W - 4 * cw, 44 * cw);
    const int dh = 6 * lh + 2 * pad;
    const int dx = (W - dw) / 2, dy = (H - dh) / 2;
    l.keep_btn = Rect{dx + pad, dy + dh - pad - lh, dw / 2 - pad - pad / 2, lh};
    l.revert_btn = Rect{dx + dw / 2 + pad / 2, dy + dh - pad - lh, dw / 2 - pad - pad / 2, lh};
    return l;
}

void draw_menu(const Menu& m, const Layout& l, DrawList& dl) {
    if (!m.is_open()) return;
    const Theme th = theme_for(m.high_contrast());
    const Lang L = m.lang();
    const int S = l.scale, cw = kGlyphW * S, ch = kGlyphH * S, lh = ch + 4 * S, pad = 6 * S;
    const int inner_chars = (l.panel.w - 2 * pad) / cw;
    dl.rect(0, 0, l.surface_w, l.surface_h, th.dim);
    dl.rect(l.panel.x, l.panel.y, l.panel.w, l.panel.h, th.panel);
    dl.frame(l.panel.x, l.panel.y, l.panel.w, l.panel.h, S, th.edge);
    const int ty = (lh - ch) / 2;

    // title line, with the profile being edited on the right for pages that edit a profile
    int y = l.panel.y + pad;
    dl.text(l.panel.x + pad, y + ty, S, th.accent, tr(L, Str::Title));
    if (m.page() == Page::Graphics || m.page() == Page::Performance) {
        std::string prof = std::string(tr(L, Str::EditingProfile)) + ": " +
                           tr(L, m.editing_profile() == 0 ? Str::ProfileDocked : Str::ProfileHandheld);
        prof = fit_text(prof, inner_chars - utf8_length(tr(L, Str::Title)) - 2);
        dl.text(l.panel.x + l.panel.w - pad - text_width(prof, S), y + ty, S, th.text, prof);
    }
    // tabs
    if (!l.compact_tabs) {
        for (int i = 0; i < kPageCount; ++i) {
            const Page p = static_cast<Page>(i);
            const Rect& r = l.tabs[i];
            const bool sel = p == m.page();
            if (sel) dl.rect(r.x, r.y, r.w, r.h, th.focus_bg);
            std::string name = page_name(L, p);
            if (m.page_dirty(p)) name += "*";
            dl.text(r.x + cw, r.y + ty, S, sel ? th.focus_text : th.text_dim, name);
        }
    } else {
        const Rect& a = l.tab_prev;
        std::string name = std::string(page_name(L, m.page())) + (m.page_dirty(m.page()) ? "*" : "") + " " +
                           std::to_string(static_cast<int>(m.page()) + 1) + "/" + std::to_string(kPageCount);
        dl.text(a.x + cw, a.y + ty, S, th.accent, "<");
        dl.text(a.x + 3 * cw, a.y + ty, S, th.text, name);
        dl.text(l.tab_next.x + cw, l.tab_next.y + ty, S, th.accent, ">");
    }
    dl.rect(l.panel.x + pad, l.tabs_y + lh + pad / 2 - S / 2, l.panel.w - 2 * pad, S, th.edge);

    // rows
    std::vector<ItemView> items = m.items();
    int maxv = 0;
    for (const ItemView& it : items) maxv = std::max(maxv, utf8_length(it.value.c_str()));
    for (const RowRect& rr : l.rows) {
        const ItemView& it = items[rr.item];
        const bool focused = rr.item == m.focus();
        const bool hc_focus = focused && m.high_contrast();
        const Color txt = !it.focusable ? th.text_dim : (focused ? th.focus_text : th.text);
        if (focused) {
            dl.rect(rr.r.x, rr.r.y, rr.r.w, rr.r.h, th.focus_bg);
            dl.frame(rr.r.x, rr.r.y, rr.r.w, rr.r.h, S, th.focus_edge);
        }
        const int base = rr.r.y + ty;
        char mk[2] = {marker_of(it.policy), 0};
        dl.text(rr.r.x + cw, base, S, hc_focus ? th.focus_text : policy_color(th, it.policy), mk);
        if (it.changed) dl.text(rr.r.x + 2 * cw, base, S, hc_focus ? th.focus_text : th.accent, "*");
        const int label_x = rr.r.x + 4 * cw;
        const int chip_w = 5 * cw;   // right-hand column for the cost chip (text, so it reads without colour)
        if (!it.chip.empty())
            dl.text(rr.r.x + rr.r.w - cw - text_width(it.chip, S), base, S, hc_focus ? th.focus_text : th.text_dim, it.chip);
        const int right = rr.r.x + rr.r.w - cw - chip_w;
        if (it.value.empty()) {
            dl.text(label_x, base, S, txt, fit_text(it.label, (right - label_x) / cw));
            continue;
        }
        const bool arrows = it.kind == ItemKind::Choice || it.kind == ItemKind::Number || it.kind == ItemKind::Toggle;
        int vmax = std::min(maxv, (right - label_x) / cw / 2 - 3);
        std::string v = fit_text(it.value, std::max(vmax, 6));
        const int vw = utf8_length(v.c_str()) * cw;
        const int vend = arrows ? right - 2 * cw : right;
        const int vx = vend - vw;
        dl.text(label_x, base, S, txt, fit_text(it.label, (vx - cw * (arrows ? 2 : 1) - label_x) / cw));
        dl.text(vx, base, S, !it.focusable ? th.text_dim : (it.kind == ItemKind::Action ? th.accent : txt), v);
        if (arrows && focused && it.focusable) {
            const Color on = hc_focus ? th.focus_text : th.accent, off = hc_focus ? th.focus_text : th.text_dim;
            if (it.kind != ItemKind::Toggle) {
                dl.text(vx - cw * 2, base, S, it.can_dec ? on : off, "<");
                dl.text(vend + cw, base, S, it.can_inc ? on : off, ">");
            }
        }
    }
    // scroll hints
    const int total = static_cast<int>(items.size());
    if (l.first_item > 0 && !l.rows.empty()) dl.text(l.panel.x + l.panel.w - pad - cw, l.rows.front().r.y - lh / 2 + ty, S, th.text_dim, "^");
    if (l.first_item + l.visible_rows < total && !l.rows.empty())
        dl.text(l.panel.x + l.panel.w - pad - cw, l.rows.back().r.y + lh - ty / 2 - 2 * S, S, th.text_dim, "v");

    // footer, drawn bottom-up
    int fy = l.panel.y + l.panel.h - pad - lh;
    std::string st = status_line(m);
    // Build identity at the right of the status row (VERSION + git hash); the status text gives way to it.
    const std::string& build_id = m.build_id();
    const int id_chars = static_cast<int>(build_id.size());
    const bool show_id = id_chars > 0 && inner_chars >= id_chars + 12;
    if (show_id) dl.text(l.panel.x + l.panel.w - pad - id_chars * cw, fy + ty, S, th.text_dim, build_id);
    const std::vector<std::string> rows = status_rows(st, inner_chars, show_id ? inner_chars - id_chars - 2 : inner_chars);
    const Color st_color = m.status().empty() && m.notice_text().empty() ? th.warn : th.accent;
    for (int i = static_cast<int>(rows.size()) - 1; i >= 0; --i) {
        dl.text(l.panel.x + pad, fy + ty, S, st_color, rows[i]);
        if (i > 0) fy -= lh;
    }
    fy -= lh;
    auto hint_lines = wrap(hint_segments(tr(L, Str::HintMain), th.text_dim), inner_chars);
    for (int i = static_cast<int>(hint_lines.size()) - 1; i >= 0; --i) {
        int x = l.panel.x + pad;
        for (const Seg& s : hint_lines[i]) {
            dl.text(x, fy + ty, S, s.color, s.text);
            x += (utf8_length(s.text.c_str()) + 2) * cw;
        }
        fy -= lh;
    }
    // help strip: the focused row's help, band height fixed per layout (top-aligned inside it)
    {
        const std::vector<std::string> hl = help_lines(focused_help(m, items), inner_chars);
        const int band = help_rows(inner_chars);
        for (int i = 0; i < static_cast<int>(hl.size()); ++i)
            dl.text(l.panel.x + pad, fy - (band - 1 - i) * lh + ty, S, th.accent, hl[i]);
        fy -= band * lh;
    }
    // legend only if the rows end above it
    std::vector<Seg> legend;
    bool any_inactive = false;
    for (const ItemView& it : items) any_inactive |= it.policy == ApplyPolicy::Inactive;
    legend.push_back({std::string("+ ") + tr(L, Str::FlagNow), th.good});
    legend.push_back({std::string("! ") + tr(L, Str::FlagLater), th.warn});
    if (any_inactive) legend.push_back({std::string("~ ") + tr(L, Str::FlagInactive), th.warn});
    legend.push_back({std::string("- ") + tr(L, Str::FlagReadOnly), th.grey});
    auto legend_lines = wrap(legend, inner_chars);
    const int rows_end = l.rows.empty() ? l.panel.y : l.rows.back().r.y + lh;
    if (fy - static_cast<int>(legend_lines.size() - 1) * lh >= rows_end) {
        for (int i = static_cast<int>(legend_lines.size()) - 1; i >= 0; --i) {
            int x = l.panel.x + pad;
            for (const Seg& s : legend_lines[i]) {
                dl.text(x, fy + ty, S, s.color, s.text);
                x += (utf8_length(s.text.c_str()) + 2) * cw;
            }
            fy -= lh;
        }
    }

    // confirmation dialog
    if (m.confirming()) {
        const int dw = std::min(l.surface_w - 4 * cw, 44 * cw);
        const int dh = 6 * lh + 2 * pad;
        const int dx = (l.surface_w - dw) / 2, dy = (l.surface_h - dh) / 2;
        dl.rect(0, 0, l.surface_w, l.surface_h, th.dim);
        dl.rect(dx, dy, dw, dh, th.panel);
        dl.frame(dx, dy, dw, dh, 2 * S, th.warn);
        const int chars = (dw - 2 * pad) / cw;
        dl.text(dx + pad, dy + pad + ty, S, th.warn, fit_text(tr(L, Str::ConfirmTitle), chars));
        const int secs = (m.confirm_remaining_ms() + 999) / 1000;
        dl.text(dx + pad, dy + pad + lh + ty, S, th.text,
                fit_text(tr_fmt(L, Str::ConfirmBody, {std::to_string(secs)}), chars));
        const int bar_y = dy + pad + 2 * lh + lh / 4;
        const int bar_w = dw - 2 * pad;
        dl.rect(dx + pad, bar_y, bar_w, lh / 2, th.text_dim);
        const int total_ms = std::max(1, m.confirm_ms);
        dl.rect(dx + pad, bar_y, bar_w * std::min(m.confirm_remaining_ms(), total_ms) / total_ms, lh / 2, th.warn);
        dl.rect(l.keep_btn.x, l.keep_btn.y, l.keep_btn.w, l.keep_btn.h, th.focus_bg);
        dl.text(l.keep_btn.x + cw, l.keep_btn.y + ty, S, th.focus_text, fit_text(tr(L, Str::ConfirmKeep), l.keep_btn.w / cw - 2));
        dl.frame(l.revert_btn.x, l.revert_btn.y, l.revert_btn.w, l.revert_btn.h, S, th.edge);
        dl.text(l.revert_btn.x + cw, l.revert_btn.y + ty, S, th.text, fit_text(tr(L, Str::ConfirmRevert), l.revert_btn.w / cw - 2));
    }
}

bool touch_menu(Menu& m, const Layout& l, int x, int y) {
    if (!m.is_open()) return false;
    if (m.confirming()) {
        if (l.keep_btn.contains(x, y)) { m.handle(Nav::Accept); return true; }
        if (l.revert_btn.contains(x, y)) { m.handle(Nav::Back); return true; }
        return true;  // modal: swallow
    }
    if (!l.compact_tabs) {
        for (int i = 0; i < kPageCount; ++i)
            if (l.tabs[i].contains(x, y)) { m.set_page(static_cast<Page>(i)); return true; }
    } else {
        if (l.tab_prev.contains(x, y)) { m.handle(Nav::PagePrev); return true; }
        if (l.tab_next.contains(x, y)) { m.handle(Nav::PageNext); return true; }
    }
    std::vector<ItemView> items = m.items();
    for (const RowRect& rr : l.rows) {
        if (!rr.r.contains(x, y)) continue;
        if (!items[rr.item].focusable) return true;
        m.set_focus(rr.item);
        if (rr.value.contains(x, y) && items[rr.item].kind != ItemKind::Action && items[rr.item].kind != ItemKind::Toggle) {
            m.handle(x < rr.value.x + rr.value.w / 2 ? Nav::Left : Nav::Right);
        } else {
            m.handle(Nav::Accept);
        }
        return true;
    }
    return false;
}

}  // namespace ngb::overlay
