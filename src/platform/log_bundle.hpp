// SPDX-License-Identifier: GPL-3.0-or-later
// Settings > Experiments > "Export logs": one text file to send after a test run, <root>/ngb-logs-<stamp>.txt, holding
// the newest logs/diag-NNN.txt, boot-ui.log, boot-stage.txt, boot.log, ngb-env.txt and the self-test chain's selftest/selftest.log
// and selftest/state.txt, and the Lab checks' logs/dkreplay.log and logs/dkprobe.log (numbers and results only; "(not found)" when no chain has run), each under its own header.
// Only those files: they hold our own counters and log text (no game data). As a second guard every run of 32 or more
// hex digits (the length of a console key) is replaced by "[hex removed]", NUL bytes are dropped, and the bundle is
// size-capped: each file keeps its newest part (the tail, cut at a line start) within kLogPartCap, the whole file stays
// within kLogBundleCap. The write is atomic (atomic_save.hpp).
#pragma once
#include <cstddef>
#include <cstdint>
#include <dirent.h>
#include <string>
#include <vector>

#include "atomic_save.hpp"

namespace ngb::platform {

constexpr std::size_t kLogPartCap = 256 * 1024;
constexpr std::size_t kLogBundleCap = 1024 * 1024;

struct LogPart {
    std::string name;       // shown in the header, e.g. "logs/diag-007.txt"
    bool present = false;   // false: the header says "(not found)"
    std::string text;
};

// The newest session file among `names` (diag-NNN.txt with the highest NNN; .old.txt and other names are ignored).
inline std::string newest_diag(const std::vector<std::string>& names) {
    std::string best;
    long top = -1;
    for (const std::string& n : names) {
        if (n.size() < 10 || n.compare(0, 5, "diag-") != 0 || n.compare(n.size() - 4, 4, ".txt") != 0) continue;
        const std::string mid = n.substr(5, n.size() - 9);
        if (mid.empty() || mid.size() > 6 || mid.find_first_not_of("0123456789") != std::string::npos) continue;
        const long v = std::stol(mid);
        if (v > top) top = v, best = n;
    }
    return best;
}

// Hex runs of 32+ digits become "[hex removed]"; NUL bytes are dropped.
inline std::string redact_log_text(const std::string& s) {
    auto hex = [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); };
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        if (hex(s[i])) {
            std::size_t j = i;
            while (j < s.size() && hex(s[j])) ++j;
            if (j - i >= 32) out += "[hex removed]";
            else out.append(s, i, j - i);
            i = j;
            continue;
        }
        if (s[i] != '\0') out += s[i];
        ++i;
    }
    return out;
}

// The newest `cap` bytes of `s`, starting at a line start when one is in range.
inline std::string log_tail(const std::string& s, std::size_t cap, bool* cut) {
    *cut = s.size() > cap;
    if (!*cut) return s;
    std::size_t from = s.size() - cap;
    const std::size_t nl = s.find('\n', from);
    if (nl != std::string::npos && nl + 1 < s.size()) from = nl + 1;
    return s.substr(from);
}

// The bundle text: `title` first, then each part under "===== <name> =====".
inline std::string bundle_logs_text(const std::string& title, const std::vector<LogPart>& parts,
                                    std::size_t part_cap = kLogPartCap, std::size_t total_cap = kLogBundleCap) {
    std::string out = title + "\n";
    for (const LogPart& p : parts) {
        std::string head = "\n===== " + p.name;
        if (!p.present) {
            out += head + " (not found) =====\n";
            continue;
        }
        bool cut = false;
        std::string body = log_tail(redact_log_text(p.text), part_cap, &cut);
        const std::size_t room = total_cap > out.size() + head.size() + 64 ? total_cap - out.size() - head.size() - 64 : 0;
        bool cut2 = false;
        body = log_tail(body, room, &cut2);
        cut = cut || cut2;
        head += cut ? " (newest part only) =====\n" : " =====\n";
        out += head + body;
        if (!body.empty() && body.back() != '\n') out += '\n';
    }
    out += "\n===== end =====\n";
    return out;
}

inline std::vector<std::string> list_dir_names(const std::string& dir) {
    std::vector<std::string> v;
    if (DIR* d = opendir(dir.c_str())) {
        while (dirent* e = readdir(d)) v.emplace_back(e->d_name);
        closedir(d);
    }
    return v;
}

// Builds and writes <root>/ngb-logs-<stamp>.txt. *out_path gets the path written; *err a reason on failure.
inline bool export_logs(IFileOps& fs, const std::string& root, const std::string& stamp, const std::string& title,
                        std::string* out_path, std::string* err) {
    std::vector<LogPart> parts;
    auto add = [&](const std::string& shown, const std::string& path) {
        LogPart p;
        p.name = shown;
        std::vector<std::uint8_t> b;
        p.present = !path.empty() && fs.exists(path) && fs.read_file(path, b);
        if (p.present) p.text.assign(b.begin(), b.end());
        parts.push_back(std::move(p));
    };
    const std::string diag = newest_diag(list_dir_names(root + "/logs"));
    add(diag.empty() ? std::string("logs/diag-NNN.txt") : "logs/" + diag, diag.empty() ? std::string() : root + "/logs/" + diag);
    for (const char* n : {"boot-ui.log", "boot-stage.txt", "boot.log", "ngb-env.txt", "selftest/selftest.log", "selftest/state.txt", "logs/dkreplay.log", "logs/dkprobe.log"}) add(n, root + "/" + n);
    const std::string text = bundle_logs_text(title, parts);
    const std::string path = root + "/ngb-logs-" + stamp + ".txt";
    const SaveResult r = save_atomic(fs, path, reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    if (r != SaveResult::Ok) {
        if (err) *err = to_string(r);
        return false;
    }
    if (out_path) *out_path = path;
    return true;
}

}  // namespace ngb::platform
