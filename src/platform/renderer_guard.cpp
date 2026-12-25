// SPDX-License-Identifier: GPL-3.0-or-later
#include "renderer_guard.hpp"

#include <cstdio>

namespace ngb::platform {

bool RendererGuard::previous_launch_crashed() {
    if (std::FILE* f = std::fopen(path_.c_str(), "rb")) {
        std::fclose(f);
        std::remove(path_.c_str());
        return true;
    }
    return false;
}

bool RendererGuard::marker_present() const {
    if (std::FILE* f = std::fopen(path_.c_str(), "rb")) {
        std::fclose(f);
        return true;
    }
    return false;
}

bool RendererGuard::arm() {
    std::FILE* f = std::fopen(path_.c_str(), "wb");
    if (!f) return false;
    std::fputs("starting\n", f);
    std::fclose(f);
    armed_ = true;
    return true;
}

void RendererGuard::disarm() {
    if (!armed_) return;
    std::remove(path_.c_str());
    armed_ = false;
}

}  // namespace ngb::platform
