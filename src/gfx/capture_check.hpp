// SPDX-License-Identifier: GPL-3.0-or-later
// A frame capture (nv_capture.hpp) replayed on a renderer and judged against a reference image: the shared core of
// ngb-dk-replay (host, tests/pgraph/dk_replay.cpp) and the console's ngb-dkreplay NRO (src/switch/dkreplay), so both
// say PASS or FAIL by the same rule. Renderer-agnostic, header only; no file or console access here.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

#include "image.hpp"
#include "kelvin.hpp"
#include "nv_capture.hpp"

namespace ngb::gfx {

struct CaptureCheckLimits {
    int tolerance = 2;              // per channel
    std::size_t max_over = 8;       // pixels allowed over the tolerance (triangle-edge coverage)
};

struct CaptureCheck {
    std::uint64_t flips = 0, draws = 0;
    bool read = false;              // the first flip's surface could be read back
    bool compared = false;          // a reference was given
    bool size_mismatch = false;
    int max_delta = 0;
    std::size_t over = 0;
    bool pass = false;              // read, no renderer fatal, and (with a reference) within the limits
    Image first;                    // the first flip as drawn (for the caller to keep or drop)
};

// `ref`: the image to compare the first flip with (null: replay only, pass = drawn and read back).
inline CaptureCheck check_capture(const NvCapture& c, NvRenderer& r, const Image* ref, const CaptureCheckLimits& lim,
                                  Kelvin::ShadowPolicy shadows, int passes = 1) {
    CaptureCheck out;
    KelvinStats st;
    out.flips = nv_capture_replay(c, r, passes, shadows, [&](const NvSurface& s) {
        if (!out.read) out.read = r.read(s, &out.first) && out.first.w > 0;
    }, &st);
    out.draws = st.draws;
    out.pass = out.read && !r.fatal() && out.flips > 0;
    if (ref && out.read) {
        out.compared = true;
        const CompareResult cr = compare_images(out.first, *ref, nullptr, lim.tolerance);
        out.size_mismatch = cr.size_mismatch;
        out.max_delta = cr.max_delta;
        out.over = cr.over_tolerance;
        out.pass = out.pass && !cr.size_mismatch && cr.over_tolerance <= lim.max_over;
    } else if (ref) {
        out.compared = true;
        out.pass = false;
    }
    return out;
}

// One log line: "DKREPLAY capture=<name> flips=N draws=N ref=pam|none max_delta=N over=N result=PASS|FAIL".
inline std::string capture_check_line(const std::string& name, const CaptureCheck& k) {
    return "DKREPLAY capture=" + name + " flips=" + std::to_string(k.flips) + " draws=" + std::to_string(k.draws) +
           " ref=" + (k.compared ? "pam" : "none") + " read=" + (k.read ? "ok" : "fail") +
           (k.size_mismatch ? " size=mismatch" : "") + " max_delta=" + std::to_string(k.max_delta) + " over=" + std::to_string(k.over) +
           " result=" + (k.pass ? "PASS" : "FAIL");
}

}  // namespace ngb::gfx
