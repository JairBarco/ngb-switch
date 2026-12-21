// SPDX-License-Identifier: GPL-3.0-or-later
// The "could not start" screen's reason as one log line (rc9 founder report: the splash said "The game could not start.
// Details below." twice on an installed title and nothing on the card said why). Every path that ends on that screen
// writes "BOOT_FAIL where=<path> rc=<code> reason=<text>" to boot-ui.log (an urgent line: fsynced at once) and to the
// diag log, before the splash waits or the process exits. Logging only: nothing here changes what the boot does.
// Pure functions, no libnx: tests/boot/test_boot_fail_log.cpp checks them on the host.
#pragma once
#include <cstddef>
#include <cstdio>
#include <mutex>
#include <string>

namespace ngb::boot {

constexpr std::size_t kFailReasonMax = 600;   // the report's first line is about 350 characters

// Multi-line text (the run report, a game-file message) on one line: newlines become " | ", trailing ones dropped,
// capped at kFailReasonMax characters ("..." marks a cut).
inline std::string fold_reason(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c == '\r') continue;
        if (c == '\n') out += " | ";
        else out += c;
    }
    while (out.size() >= 3 && out.compare(out.size() - 3, 3, " | ") == 0) out.resize(out.size() - 3);
    if (out.size() > kFailReasonMax) out = out.substr(0, kFailReasonMax - 3) + "...";
    return out.empty() ? std::string("-") : out;
}

// "BOOT_FAIL where=<where> rc=<rc> reason=<folded reason>". `rc` is printed in decimal and, when it does not fit a
// small exit code, in hex as well (a libnx Result or an NTSTATUS).
inline std::string boot_fail_line(const char* where, long long rc, const std::string& reason) {
    char code[48];
    if (rc >= -255 && rc <= 255) std::snprintf(code, sizeof code, "%lld", rc);
    else std::snprintf(code, sizeof code, "%lld(0x%llx)", rc, static_cast<unsigned long long>(rc) & 0xFFFFFFFFull);
    return std::string("BOOT_FAIL where=") + (where && *where ? where : "?") + " rc=" + code + " reason=" + fold_reason(reason);
}

// The newest "[boot] ..." line of the runtime's own log (rt_boot.cpp logs the failing setup step right before it
// returns its nonzero code), kept so the reason reaches boot-ui.log: boot.log itself is truncated by the next launch.
class LastBootLine {
public:
    void feed(const std::string& m) {
        static const char kPrefix[] = "[boot] ";
        static const char kFirstCall[] = "[boot] first call:";
        if (m.compare(0, sizeof kPrefix - 1, kPrefix) != 0 || m.compare(0, sizeof kFirstCall - 1, kFirstCall) == 0) return;
        std::lock_guard<std::mutex> g(mu_);
        last_ = m;
    }
    std::string get() const {
        std::lock_guard<std::mutex> g(mu_);
        return last_;
    }

private:
    mutable std::mutex mu_;
    std::string last_;
};

}  // namespace ngb::boot
