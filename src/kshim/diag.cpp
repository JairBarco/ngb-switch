// SPDX-License-Identifier: GPL-3.0-or-later
#include "diag.hpp"

#include <cstdio>
#include <cstdlib>

namespace ngb::kshim {

const char* to_string(Sev s) {
    switch (s) {
        case Sev::Debug: return "debug";
        case Sev::Info: return "info";
        case Sev::Warn: return "warn";
        case Sev::Error: return "error";
        case Sev::Fatal: return "FATAL";
    }
    return "?";
}

void Diag::report(Sev s, const std::string& msg) {
    ++counts_[static_cast<int>(s)];
    if (!wants(s)) return;  // below min_sev: counted only (neither kept nor sent to the sink)
    if (keep) {
        if (recent_.size() >= keep) recent_.erase(recent_.begin());
        recent_.push_back({s, msg});
    }
    if (sink) sink(s, msg);
    else std::fprintf(stderr, "[kshim %s] %s\n", to_string(s), msg.c_str());
    if (s == Sev::Fatal) {
        if (on_fatal) on_fatal(msg);
        else std::abort();
    }
}

bool Diag::saw(const std::string& needle) const {
    for (const auto& e : recent_)
        if (e.msg.find(needle) != std::string::npos) return true;
    return false;
}

void Diag::clear() {
    for (auto& c : counts_) c = 0;
    recent_.clear();
}

std::string hex32(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08X", v);
    return b;
}

}  // namespace ngb::kshim
