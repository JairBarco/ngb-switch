// SPDX-License-Identifier: GPL-3.0-or-later
// Editing <root>/ngb-env.txt from the app (Settings > Experiments). The file is the console's environment (ADR 0041,
// env_file.hpp): the app changes one NGB_* key at a time and keeps every other line as it was (comments, blank lines,
// keys it does not know, hand edits). The first active line of the key is replaced in place, later active duplicates
// are dropped (env_file.hpp applies the first one only, so they never took effect), and a missing key is appended. An
// empty value removes the key: the build default applies after the next restart. The write is atomic (atomic_save:
// temp file, read back, rename; the previous file stays as ngb-env.txt.bak).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "atomic_save.hpp"
#include "env_file.hpp"

namespace ngb::platform {

// The key of an active "KEY=VALUE" line (comments, blanks and malformed lines: empty).
inline std::string env_line_key(const std::string& raw) {
    std::string line = raw;
    const std::size_t hash = line.find('#');
    if (hash != std::string::npos) line.resize(hash);
    const std::size_t eq = line.find('=');
    if (eq == std::string::npos) return std::string();
    const std::string key = env_trim(line.substr(0, eq));
    return env_key_ok(key) ? key : std::string();
}

// The value the file gives `key` (the first active line, as env_file.hpp applies it); empty when absent.
inline std::string env_text_get(const std::string& text, const std::string& key) {
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        const std::string line = text.substr(pos, nl - pos);
        pos = nl + 1;
        if (env_line_key(line) != key) continue;
        std::string body = line;
        const std::size_t hash = body.find('#');
        if (hash != std::string::npos) body.resize(hash);
        return env_trim(body.substr(body.find('=') + 1));
    }
    return std::string();
}

// `text` with `key` set to `value` (empty: removed). Other lines are kept byte for byte, line endings included.
inline std::string env_text_set(const std::string& text, const std::string& key, const std::string& value) {
    if (!env_key_ok(key)) return text;
    std::string out;
    bool done = false;
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        const bool has_nl = nl != std::string::npos;
        if (!has_nl) nl = text.size();
        const std::string line = text.substr(pos, nl - pos);
        pos = nl + 1;
        if (env_line_key(line) == key) {
            if (!done && !value.empty()) {
                const bool crlf = !line.empty() && line.back() == '\r';
                out += key + "=" + value + (crlf ? "\r" : "");
                if (has_nl) out += '\n';
            }
            done = true;
            continue;
        }
        out += line;
        if (has_nl) out += '\n';
    }
    if (!done && !value.empty()) {
        if (!out.empty() && out.back() != '\n') out += '\n';
        out += key + "=" + value + "\n";
    }
    return out;
}

// Reads `path` (absent: empty text); false only when the file exists but cannot be read.
inline bool env_read_text(IFileOps& fs, const std::string& path, std::string* text) {
    text->clear();
    if (!fs.exists(path)) return true;
    std::vector<std::uint8_t> b;
    if (!fs.read_file(path, b)) return false;
    text->assign(b.begin(), b.end());
    return true;
}

// Sets one key in the file at `path` and writes it atomically. Fills *err on failure (the old file is kept).
inline bool env_file_set(IFileOps& fs, const std::string& path, const std::string& key, const std::string& value,
                         std::string* err) {
    if (!env_key_ok(key)) {
        if (err) *err = "bad key";
        return false;
    }
    std::string text;
    if (!env_read_text(fs, path, &text)) {
        if (err) *err = "read failed";
        return false;
    }
    if (text.size() > 64 * 1024) {   // env_file.hpp reads at most 64 KiB; never grow a file it would cut
        if (err) *err = "file too large";
        return false;
    }
    const std::string next = env_text_set(text, key, value);
    if (next == text) return true;
    const SaveResult r = save_atomic(fs, path, reinterpret_cast<const std::uint8_t*>(next.data()), next.size());
    if (r != SaveResult::Ok) {
        if (err) *err = to_string(r);
        return false;
    }
    return true;
}

}  // namespace ngb::platform
