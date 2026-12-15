// SPDX-License-Identifier: GPL-3.0-or-later
// Lays out and draws the Menu into a DrawList (any surface size), and maps touch taps back onto menu actions.
#pragma once
#include <vector>

#include "drawlist.hpp"
#include "menu.hpp"

namespace ngb::overlay {

struct Rect { int x = 0, y = 0, w = 0, h = 0; bool contains(int px, int py) const { return px >= x && py >= y && px < x + w && py < y + h; } };

struct Theme {
    Color dim, panel, edge, text, text_dim, focus_bg, focus_edge, focus_text, good, warn, grey, bad, accent;
};
Theme theme_for(bool high_contrast);

// Integer text multiplier: 2 from 600 px height up (1 below), plus 1 for large text.
int ui_scale(int surface_h, bool large_text);

struct RowRect { Rect r; Rect value; int item = 0; };

struct Layout {
    int scale = 2;
    int surface_w = 0, surface_h = 0;
    Rect panel;
    Rect tabs[kPageCount];
    bool compact_tabs = false;
    int tabs_y = 0;
    Rect tab_prev, tab_next;          // compact mode arrows
    std::vector<RowRect> rows;        // visible rows only; item = index into Menu::items()
    int first_item = 0;
    int visible_rows = 0;
    Rect keep_btn, revert_btn;        // confirmation dialog
};

// Updates the menu's scroll window (Menu::first_visible, mutable state).
Layout compute_layout(const Menu& m, int surface_w, int surface_h);
void draw_menu(const Menu& m, const Layout& l, DrawList& dl);
inline void draw_menu(const Menu& m, DrawList& dl, int w, int h) { draw_menu(m, compute_layout(m, w, h), dl); }

// A tap at (x, y). Returns true when it hit something. Tabs change page, rows take focus and then act: the left / right
// half of the value area decrements / increments, anywhere else activates (toggle, cycle, action).
bool touch_menu(Menu& m, const Layout& l, int x, int y);

}  // namespace ngb::overlay
