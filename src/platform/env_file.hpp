// SPDX-License-Identifier: GPL-3.0-or-later
// <root>/ngb-env.txt (ADR 0041): the console has no environment, so the NGB_* off switches and A/B knobs that the host
// harness reads with getenv() (NGB_PUSHER, NGB_PGRAPH_BC, ...) are set from this optional file at the very start of
// the game NRO. One KEY=VALUE per line; '#' starts a comment; blank lines and surrounding spaces are ignored. Only keys
// that start with "NGB_" and use A-Z, 0-9 and '_' are applied; anything else is skipped and counted. A variable
// already set is never overridden. Our own runtime switches only: no game data, nothing else is read.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <string>

namespace ngb::platform {

struct EnvFileResult {
    bool found = false;
    int applied = 0;   // variables set
    int skipped = 0;   // lines with a key that is not NGB_*, malformed, or already set
    std::string keys;  // applied keys, space separated (for the boot log; values are not logged)
};

inline bool env_key_ok(const std::string& k) {
    if (k.size() <= 4 || k.compare(0, 4, "NGB_") != 0) return false;
    for (char c : k)
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}

inline std::string env_trim(const std::string& s) {
    const char* ws = " \t\r\n";
    const std::size_t a = s.find_first_not_of(ws);
    if (a == std::string::npos) return std::string();
    return s.substr(a, s.find_last_not_of(ws) - a + 1);
}

// Applies the lines of `text` (the file's contents).
inline EnvFileResult apply_env_text(const std::string& text) {
    EnvFileResult r;
    r.found = true;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        std::string line = text.substr(pos, nl - pos);
        pos = nl + 1;
        const std::size_t hash = line.find('#');
        if (hash != std::string::npos) line.resize(hash);
        line = env_trim(line);
        if (line.empty()) continue;
        const std::size_t eq = line.find('=');
        const std::string key = eq == std::string::npos ? std::string() : env_trim(line.substr(0, eq));
        if (!env_key_ok(key) || std::getenv(key.c_str())) {
            ++r.skipped;
            continue;
        }
        const std::string value = env_trim(line.substr(eq + 1));
        if (setenv(key.c_str(), value.c_str(), 0) != 0) {
            ++r.skipped;
            continue;
        }
        ++r.applied;
        if (!r.keys.empty()) r.keys += ' ';
        r.keys += key;
    }
    return r;
}

// Reads and applies `path`; found = false when the file is absent (the normal case).
inline EnvFileResult load_env_file(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return EnvFileResult{};
    std::string text;
    char buf[1024];
    std::size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && text.size() < 64 * 1024) text.append(buf, n);
    std::fclose(f);
    return apply_env_text(text);
}

}  // namespace ngb::platform
