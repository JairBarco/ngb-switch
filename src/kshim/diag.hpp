// SPDX-License-Identifier: GPL-3.0-or-later
// Diagnostics sink for the kernel shim: every trace, warning, guest fault and fatal error goes through here so the
// policy "fail loudly, never silently" is in one place (docs/architecture/KERNEL_SHIM.md section 3).
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ngb::kshim {

enum class Sev : uint8_t { Debug, Info, Warn, Error, Fatal };
const char* to_string(Sev);

struct DiagEntry {
    Sev sev;
    std::string msg;
};

class Diag {
public:
    // Sink for every message at or above `min_sev` (default: stderr). Fatal always reaches the sink.
    std::function<void(Sev, const std::string&)> sink;
    // Called after a Fatal message. Default: std::abort(). Tests install a recorder; the Switch backend installs an
    // error screen. If it returns, the shim continues with the error status the caller documents.
    std::function<void(const std::string&)> on_fatal;
    Sev min_sev = Sev::Info;
    size_t keep = 256;  // last N emitted entries (at or above min_sev) kept for tests and crash reports

    // True when a message of severity `s` would be emitted and kept. Messages below min_sev are only counted, so a
    // caller on a hot path formats its message only when wants() says so (ADR 0021 F1: format lazily).
    bool wants(Sev s) const { return s >= min_sev || s == Sev::Fatal; }
    void report(Sev s, const std::string& msg);
    void debug(const std::string& m) { report(Sev::Debug, m); }
    void info(const std::string& m) { report(Sev::Info, m); }
    void warn(const std::string& m) { report(Sev::Warn, m); }
    void error(const std::string& m) { report(Sev::Error, m); }
    void fatal(const std::string& m) { report(Sev::Fatal, m); }

    uint32_t count(Sev s) const { return counts_[static_cast<int>(s)]; }
    const std::vector<DiagEntry>& recent() const { return recent_; }
    bool saw(const std::string& needle) const;  // any kept entry containing `needle`
    void clear();

private:
    uint32_t counts_[5] = {};
    std::vector<DiagEntry> recent_;
};

std::string hex32(uint32_t v);  // "0x0001F000"

}  // namespace ngb::kshim
