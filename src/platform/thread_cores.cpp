// SPDX-License-Identifier: GPL-3.0-or-later
#include "thread_cores.hpp"

#include <initializer_list>

namespace ngb::platform {

bool parse_core_spec(const char* text, CoreRequest* out) {
    if (!text || !out) return false;
    const auto eq = [](const char* a, const char* b) { while (*a && *a == *b) { ++a; ++b; } return *a == *b; };
    if (eq(text, "off")) { out->core[0] = out->core[1] = out->core[2] = -1; return true; }
    CoreRequest r;
    const char* p = text;
    for (int i = 0; i < kThreadRoles; ++i) {
        if (*p >= '0' && *p <= '7') r.core[i] = *p++ - '0';
        else if (*p == '-' || *p == 'x') { r.core[i] = -1; ++p; }
        else return false;
        if (i < kThreadRoles - 1) { if (*p != ',') return false; ++p; }
    }
    if (*p != '\0') return false;
    *out = r;
    return true;
}

CorePlan plan_cores(std::uint64_t avail, const CoreRequest& want) {
    CorePlan plan;
    avail &= 0xFFull;
    if (avail == 0) return plan;
    // Fallback never lands on core 3 (the system's) while cores 0-2 exist.
    const std::uint64_t pool = (avail & 0x7ull) ? (avail & 0x7ull) : avail;
    int load[8] = {0};
    bool placed[kThreadRoles] = {false, false, false};
    // First pass: roles whose requested core is available keep it.
    for (int i = 0; i < kThreadRoles; ++i) {
        const int c = want.core[i];
        if (c >= 0 && c < 8 && (avail >> c & 1)) { plan.core[i] = c; ++load[c]; placed[i] = true; }
    }
    // Second pass: other requested roles move to the least loaded available core.
    for (int i = 0; i < kThreadRoles; ++i) {
        if (placed[i] || want.core[i] < 0) continue;
        int best = -1;
        for (int c = 0; c < 8; ++c)
            if ((pool >> c & 1) && (best < 0 || load[c] < load[best])) best = c;
        plan.core[i] = best;
        ++load[best];
        plan.relocated = true;
    }
    for (int c = 0; c < 8; ++c) if (load[c] > 1) plan.shared = true;
    return plan;
}

int audio_core(const CorePlan& plan) {
    if (plan.core[static_cast<int>(ThreadRole::Presenter)] >= 0) return plan.core[static_cast<int>(ThreadRole::Presenter)];
    return plan.core[static_cast<int>(ThreadRole::Guest)];
}

int io_core(const CorePlan& plan) { return audio_core(plan); }

int pusher_core(const CorePlan& plan) {
    const int g = plan.core[static_cast<int>(ThreadRole::Guest)];
    for (ThreadRole r : {ThreadRole::Render, ThreadRole::Presenter}) {
        const int c = plan.core[static_cast<int>(r)];
        if (c >= 0 && c != g) return c;
    }
    return -1;
}

int record_core(const CorePlan& plan) {
    const int g = plan.core[static_cast<int>(ThreadRole::Guest)];
    for (ThreadRole r : {ThreadRole::Presenter, ThreadRole::Render}) {
        const int c = plan.core[static_cast<int>(r)];
        if (c >= 0 && c != g) return c;
    }
    return -1;
}

bool split_has_own_core(const CorePlan& plan) {
    if (plan.core[static_cast<int>(ThreadRole::Guest)] < 0) return true;
    const int c = record_core(plan);
    return c >= 0 && c != plan.core[static_cast<int>(ThreadRole::Render)];
}

std::uint64_t non_guest_mask(const CorePlan& plan, std::uint64_t avail) {
    const int g = plan.core[static_cast<int>(ThreadRole::Guest)];
    avail &= 0xFFull;
    if (g >= 0) avail &= ~(1ull << g);
    return avail;
}

}  // namespace ngb::platform
