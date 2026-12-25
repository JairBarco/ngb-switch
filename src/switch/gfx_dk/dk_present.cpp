// SPDX-License-Identifier: GPL-3.0-or-later
// See dk_present.hpp. First step: the factories exist so the display stack can be wired; they report "not available"
// until the deko3d backend and compositor land (the caller keeps the framebuffer presenter, as today).
#include "dk_present.hpp"

namespace ngb::sw {

std::unique_ptr<present::Backend> make_dk_backend(DkNvRenderer& r, void* nwindow) {
    (void)r;
    (void)nwindow;
    return nullptr;
}

std::unique_ptr<pgraph::Compositor> make_dk_compositor(DkNvRenderer& r) {
    (void)r;
    return nullptr;
}

bool set_dk_consumer_active(DkNvRenderer& r, bool on) {
    (void)r;
    return !on;   // stopping always succeeds; starting needs a backend and a compositor
}

}  // namespace ngb::sw
