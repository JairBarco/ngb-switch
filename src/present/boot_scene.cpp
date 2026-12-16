// SPDX-License-Identifier: GPL-3.0-or-later
#include "boot_scene.hpp"

#include <cstdio>

#include "hello_scene.hpp"

namespace ngb::present {

void build_boot(DrawList& dl, Extent e, const BootInfo& info) {
    const int s = hello_text_scale(e);
    const int m = 16 * s;
    const int x = 2 * m;
    int y = 2 * m;
    const int line = overlay::text_height(s) + 4 * s;
    const Color white{235, 238, 245, 255}, dim{150, 160, 180, 255}, accent{120, 200, 255, 255}, warn{240, 200, 80, 255};
    dl.text(x, y, s + 1, white, (info.version.empty() ? std::string("ngb-switch") : info.version) + " (game build)");
    y += overlay::text_height(s + 1) + 6 * s;
    dl.rect(x, y, e.w - 2 * x, s, accent);
    y += 6 * s;
    char buf[160];
    std::snprintf(buf, sizeof buf, "Output: %s %dx%d   Frame %llu", mode_name(info.mode), e.w, e.h,
                  static_cast<unsigned long long>(info.frame));
    dl.text(x, y, s, white, buf);
    y += 2 * line;
    dl.text(x, y, s, info.running ? warn : accent, info.running ? "Booting..." : "Boot finished.");
    y += line;
    if (info.pause_requested)
        dl.text(x, y, s, warn, info.paused ? "Game paused (settings menu open)." : "Pause requested (guest not parked yet).");
    y += 2 * line;
    // The status block: split on newlines, clipped to the surface.
    std::string cur;
    const int max_chars = (e.w - 2 * x) / (overlay::kGlyphW * s);
    for (std::size_t i = 0; i <= info.status.size(); ++i) {
        if (i == info.status.size() || info.status[i] == '\n') {
            if (y + line > e.h - m) break;
            dl.text(x, y, s, dim, overlay::fit_text(cur, max_chars));
            y += line;
            cur.clear();
        } else {
            cur.push_back(info.status[i]);
        }
    }
    dl.text(x, e.h - 2 * m, s, accent, "Minus+R opens the settings menu.  + exits when the boot has finished.");
}

}  // namespace ngb::present
