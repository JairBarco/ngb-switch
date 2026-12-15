// SPDX-License-Identifier: GPL-3.0-or-later
#include "hello_scene.hpp"

#include <cstdio>

namespace ngb::present {

int hello_text_scale(Extent e) { return e.h >= 1080 ? 3 : 2; }

void build_hello(DrawList& dl, Extent e, const HelloInfo& info) {
    const int s = hello_text_scale(e);
    const int m = 16 * s;  // corner marker size
    dl.rect(0, 0, m, m, Color{220, 40, 40, 255});
    dl.rect(e.w - m, 0, m, m, Color{40, 200, 70, 255});
    dl.rect(e.w - m, e.h - m, m, m, Color{50, 90, 230, 255});
    dl.rect(0, e.h - m, m, m, Color{240, 240, 240, 255});

    const int x = 2 * m;
    int y = 2 * m;
    const int line = overlay::text_height(s) + 4 * s;
    const Color white{235, 238, 245, 255}, dim{150, 160, 180, 255}, accent{120, 200, 255, 255};

    dl.text(x, y, s + 1, white, info.version.empty() ? std::string("ngb-switch") : info.version);
    y += overlay::text_height(s + 1) + 6 * s;
    dl.rect(x, y, e.w - 2 * x, s, accent);
    y += 6 * s;

    char buf[160];
    std::snprintf(buf, sizeof buf, "Presenter: %s   Output: %s %dx%d", info.backend.c_str(), mode_name(info.mode), e.w, e.h);
    dl.text(x, y, s, white, buf);
    y += line;
    dl.text(x, y, s, dim, info.gpu_status);
    y += line;
    std::snprintf(buf, sizeof buf, "Frame %llu   Buttons 0x%08llx", static_cast<unsigned long long>(info.frame),
                  static_cast<unsigned long long>(info.buttons));
    dl.text(x, y, s, white, buf);
    y += 2 * line;
    dl.text(x, y, s, accent, "Press + to exit.  Minus+R opens the settings overlay.");
    y += line;
    if (info.idle_exit_s > 0) {
        std::snprintf(buf, sizeof buf, "Exits on its own after %d s without input.", info.idle_exit_s);
        dl.text(x, y, s, dim, buf);
    }
    y += 2 * line;
    dl.text(x, y, s, dim, "No game data is bundled with this build.");
}

std::string milestone_line(const char* name, const std::string& detail) {
    std::string out = "NGB_HELLO ";
    out += name;
    if (!detail.empty()) {
        out += ' ';
        out += detail;
    }
    out += '\n';
    return out;
}

}  // namespace ngb::present
