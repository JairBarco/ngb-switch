// SPDX-License-Identifier: GPL-3.0-or-later
#include "mem_budget.hpp"

#include <cstdio>

namespace ngb::mem {

const char* to_string(Sub s) {
    switch (s) {
        case Sub::GuestWindow: return "guest_window";
        case Sub::Code: return "code";
        case Sub::Heap: return "heap";
        case Sub::Rings: return "rings";
        case Sub::Targets: return "targets";
        case Sub::Textures: return "textures";
        case Sub::Zpack: return "zpack";
        case Sub::Audio: return "audio";
        case Sub::Stacks: return "stacks";
        case Sub::Overlay: return "overlay";
        case Sub::GpuCmd: return "gpu_cmd";
        case Sub::GpuData: return "gpu_data";
        case Sub::System: return "system";
        case Sub::kCount: break;
    }
    return "?";
}

const char* to_string(LaunchMode m) { return m == LaunchMode::Application ? "application" : "applet"; }

void MemLedger::bump_peaks(int i, uint64_t v) {
    uint64_t p = peak_[i].load(std::memory_order_relaxed);
    while (v > p && !peak_[i].compare_exchange_weak(p, v, std::memory_order_relaxed)) {}
    const uint64_t t = total();
    uint64_t tp = total_peak_.load(std::memory_order_relaxed);
    while (t > tp && !total_peak_.compare_exchange_weak(tp, t, std::memory_order_relaxed)) {}
}

void MemLedger::set(Sub s, uint64_t bytes) {
    const int i = idx(s);
    cur_[i].store(bytes, std::memory_order_relaxed);
    bump_peaks(i, bytes);
}

void MemLedger::add(Sub s, int64_t delta) {
    const int i = idx(s);
    uint64_t c = cur_[i].load(std::memory_order_relaxed), n;
    do {
        n = delta < 0 && uint64_t(-delta) > c ? 0 : c + uint64_t(delta);
    } while (!cur_[i].compare_exchange_weak(c, n, std::memory_order_relaxed));
    bump_peaks(i, n);
}

uint64_t MemLedger::total() const {
    uint64_t t = 0;
    for (int i = 0; i < kSubCount; ++i) t += cur_[i].load(std::memory_order_relaxed);
    return t;
}

void MemLedger::reset() {
    for (int i = 0; i < kSubCount; ++i) {
        cur_[i].store(0, std::memory_order_relaxed);
        peak_[i].store(0, std::memory_order_relaxed);
    }
    total_peak_.store(0, std::memory_order_relaxed);
}

std::string MemLedger::report() const {
    char b[96];
    std::snprintf(b, sizeof b, "mem: total_mib=%.1f total_peak_mib=%.1f", total() / double(kMiB),
                  total_peak() / double(kMiB));
    std::string s = b;
    for (int i = 0; i < kSubCount; ++i) {
        std::snprintf(b, sizeof b, " %s=%.1f/%.1f", to_string(static_cast<Sub>(i)),
                      cur_[i].load(std::memory_order_relaxed) / double(kMiB),
                      peak_[i].load(std::memory_order_relaxed) / double(kMiB));
        s += b;
    }
    return s;
}

MemLedger& ledger() {
    static MemLedger l;
    return l;
}

BudgetConfig default_budget(LaunchMode mode, uint64_t code_bytes) {
    BudgetConfig c;
    if (code_bytes) c.code = code_bytes;
    if (mode == LaunchMode::Applet) {
        const BudgetFloors f;
        c.textures = f.textures;
        c.rings = f.rings;
        c.targets = f.targets;
        c.zpack = f.zpack;
    }
    return c;
}

namespace {
std::string mib(uint64_t v) {
    char b[32];
    if (v % kMiB == 0) std::snprintf(b, sizeof b, "%llu", (unsigned long long)(v / kMiB));
    else std::snprintf(b, sizeof b, "%.2f", v / double(kMiB));
    return b;
}
}  // namespace

std::string BudgetPlan::summary() const {
    std::string s = std::string("fits=") + (fits ? "1" : "0") + " limit_mib=" + mib(limit) + " planned_mib=" +
                    mib(planned) + " textures=" + mib(caps.textures) + " rings=" + mib(caps.rings) + " targets=" +
                    mib(caps.targets) + " zpack=" + mib(caps.zpack) + " fallbacks=" + std::to_string(fallbacks.size());
    for (const std::string& f : fallbacks) s += " [" + f + "]";
    return s;
}

BudgetPlan plan_budget(const BudgetConfig& want, uint64_t limit, LaunchMode mode, const BudgetFloors& floors) {
    BudgetPlan p;
    p.caps = want;
    p.limit = limit;
    // A cap under its floor (a hand-made config, or 0, which the renderer reads as "its own default") is raised to
    // the floor: no plan ever hands a subsystem less than its working minimum.
    if (p.caps.textures < floors.textures) p.caps.textures = floors.textures;
    if (p.caps.rings < floors.rings) p.caps.rings = floors.rings;
    if (p.caps.targets < floors.targets) p.caps.targets = floors.targets;
    if (p.caps.zpack < floors.zpack) p.caps.zpack = floors.zpack;
    auto planned = [&] { return p.caps.total() + kHeadroom; };
    if (limit == 0) {
        p.planned = planned();
        p.fits = true;
        return p;
    }
    struct Step { const char* name; uint64_t BudgetConfig::*field; uint64_t floor; };
    const Step steps[] = {{"textures", &BudgetConfig::textures, floors.textures},
                          {"rings", &BudgetConfig::rings, floors.rings},
                          {"targets", &BudgetConfig::targets, floors.targets},
                          {"zpack", &BudgetConfig::zpack, floors.zpack}};
    for (const Step& st : steps) {
        while (planned() > limit && p.caps.*st.field > st.floor) {
            const uint64_t from = p.caps.*st.field;
            uint64_t to = from / 2;
            if (to < st.floor) to = st.floor;
            p.caps.*st.field = to;
            p.fallbacks.push_back(std::string(st.name) + " " + mib(from) + "->" + mib(to) + " MiB");
        }
    }
    p.planned = planned();
    p.fits = p.planned <= limit;
    if (!p.fits) {
        p.error = "memory budget: needs " + mib(p.planned) + " MiB with every cache at its minimum, " + mib(limit) +
                  " MiB available as " + to_string(mode) + " (fixed part " + mib(p.caps.fixed()) + " MiB).";
        if (mode == LaunchMode::Applet)
            p.error += " Start the homebrew menu from a game (application mode, about 3.2 GB) instead of the album "
                       "(applet mode).";
        else
            p.error += " Close other software and start again.";
    }
    return p;
}

}  // namespace ngb::mem
