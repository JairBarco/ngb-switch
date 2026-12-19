// SPDX-License-Identifier: GPL-3.0-or-later
#include "path_map.hpp"

#include <sys/stat.h>

#include <cstdio>
#include <cstring>

#include <algorithm>
#include <cstdint>

namespace ngb::platform {

const char* to_string(PathError e) {
    switch (e) {
        case PathError::None: return "ok";
        case PathError::Empty: return "empty path";
        case PathError::NoDrive: return "no drive prefix";
        case PathError::UnknownDrive: return "unknown drive";
        case PathError::NotMapped: return "location is not mapped";
        case PathError::BadCharacter: return "illegal character";
        case PathError::BadEncoding: return "invalid UTF-8";
        case PathError::ReservedName: return "reserved device name";
        case PathError::TrailingDotOrSpace: return "trailing dot or space";
        case PathError::Traversal: return "path escapes its drive";
        case PathError::ComponentTooLong: return "name too long";
        case PathError::PathTooLong: return "path too long";
    }
    return "?";
}

std::string ascii_lower(std::string_view s) {
    std::string r(s);
    for (char& c : r)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return r;
}
bool fold_equal(std::string_view a, std::string_view b) { return ascii_lower(a) == ascii_lower(b); }

namespace {

bool valid_utf8(std::string_view s) {
    size_t i = 0;
    while (i < s.size()) {
        const uint8_t c = static_cast<uint8_t>(s[i]);
        size_t n = 0;
        uint32_t cp = 0;
        if (c < 0x80) { ++i; continue; }
        if (c >= 0xC2 && c <= 0xDF) { n = 1; cp = c & 0x1F; }
        else if (c >= 0xE0 && c <= 0xEF) { n = 2; cp = c & 0x0F; }
        else if (c >= 0xF0 && c <= 0xF4) { n = 3; cp = c & 0x07; }
        else return false;
        for (size_t k = 1; k <= n; ++k) {
            if (i + k >= s.size()) return false;
            const uint8_t cc = static_cast<uint8_t>(s[i + k]);
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (n == 2 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) return false;
        if (n == 3 && (cp < 0x10000 || cp > 0x10FFFF)) return false;
        i += n + 1;
    }
    return true;
}

bool reserved_name(std::string_view comp) {
    std::string base = ascii_lower(comp.substr(0, comp.find('.')));
    if (base == "con" || base == "prn" || base == "aux" || base == "nul") return true;
    if (base.size() == 4 && (base.compare(0, 3, "com") == 0 || base.compare(0, 3, "lpt") == 0) && base[3] >= '1' && base[3] <= '9')
        return true;
    return false;
}

PathError check_component(std::string_view c) {
    if (c.size() > kMaxComponent) return PathError::ComponentTooLong;
    for (char ch : c) {
        const uint8_t u = static_cast<uint8_t>(ch);
        if (u < 0x20 || u == 0x7F) return PathError::BadCharacter;
        switch (ch) {
            case '<': case '>': case ':': case '"': case '|': case '?': case '*': return PathError::BadCharacter;
            default: break;
        }
    }
    if (c.back() == '.' || c.back() == ' ') return PathError::TrailingDotOrSpace;
    if (!valid_utf8(c)) return PathError::BadEncoding;
    if (reserved_name(c)) return PathError::ReservedName;
    return PathError::None;
}

bool drive_from_letter(char l, Drive& d) {
    switch (l >= 'a' && l <= 'z' ? static_cast<char>(l - 32) : l) {
        case 'D': d = Drive::D; return true;
        case 'E': d = Drive::E; return true;
        case 'T': d = Drive::T; return true;
        case 'U': d = Drive::U; return true;
        case 'Z': d = Drive::Z; return true;
        case 'X': d = Drive::X; return true;
        case 'Y': d = Drive::Y; return true;
        case 'C': d = Drive::C; return true;
        default: return false;
    }
}

std::vector<std::string_view> split(std::string_view s) {
    std::vector<std::string_view> parts;
    size_t start = 0;
    for (size_t i = 0; i <= s.size(); ++i) {
        if (i == s.size() || s[i] == '\\' || s[i] == '/') {
            parts.push_back(s.substr(start, i - start));
            start = i + 1;
        }
    }
    return parts;
}

bool valid_title_id(const std::string& t) {
    if (t.size() != 8) return false;
    for (char c : t)
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

}  // namespace

MappedPath map_xbox_path(const PathRoots& roots, std::string_view p) {
    MappedPath r;
    auto fail = [&](PathError e) { r.error = e; r.host_path.clear(); return r; };
    if (p.empty()) return fail(PathError::Empty);
    if (p.find('\0') != std::string_view::npos) return fail(PathError::BadCharacter);

    // Kernel-style prefixes: \??\D:\x  and  \Device\CdRom0\x  /  \Device\Harddisk0\PartitionN\x
    if (p.size() >= 4 && p.substr(0, 4) == "\\??\\") p.remove_prefix(4);
    std::vector<std::string_view> parts;
    Drive drive = Drive::D;
    size_t first = 0;
    if (!p.empty() && (p[0] == '\\' || p[0] == '/')) {
        auto pp = split(p.substr(1));
        if (pp.size() >= 2 && fold_equal(pp[0], "Device")) {
            if (fold_equal(pp[1], "CdRom0")) { drive = Drive::D; first = 2; }
            else if (pp.size() >= 3 && fold_equal(pp[1], "Harddisk0")) {
                // Partition numbers: 0 = raw disk start, 1 = E (data), 2 = C (system), 3 = X, 4 = Y, 5 = Z (cache);
                // xboxdevwiki "Hard Drive" partition table and Cxbx-Reloaded's device mapping agree (UNVERIFIED here).
                // ADR 0023: the title opened Partition5 on the host boot harness, which the old 2..4 = X..Z map lacked.
                const std::string_view pn = pp[2];
                if (pn.size() == 10 && fold_equal(pn.substr(0, 9), "Partition")) {
                    switch (pn[9]) {
                        case '0': drive = Drive::P0; break;
                        case '1': drive = Drive::E; break;
                        case '2': drive = Drive::C; break;
                        case '3': drive = Drive::X; break;
                        case '4': drive = Drive::Y; break;
                        case '5': drive = Drive::Z; break;
                        default: return fail(PathError::UnknownDrive);
                    }
                    first = 3;
                } else return fail(PathError::UnknownDrive);
            } else return fail(PathError::UnknownDrive);
            parts.assign(pp.begin() + static_cast<long>(first), pp.end());
        } else {
            return fail(PathError::NoDrive);
        }
    } else {
        if (p.size() < 2 || p[1] != ':') return fail(PathError::NoDrive);
        if (!drive_from_letter(p[0], drive)) return fail(PathError::UnknownDrive);
        parts = split(p.substr(2));
    }

    // Lexical normalisation: drop empty and ".", ".." pops but never above the drive root.
    std::vector<std::string> comps;
    for (std::string_view c : parts) {
        if (c.empty() || c == ".") continue;
        if (c == "..") {
            if (comps.empty()) return fail(PathError::Traversal);
            comps.pop_back();
            continue;
        }
        const PathError e = check_component(c);
        if (e != PathError::None) return fail(e);
        comps.emplace_back(c);
    }

    // Where each drive lives under the root.
    std::string prefix;
    bool writable = true;
    switch (drive) {
        case Drive::D: prefix = "game"; writable = false; break;
        case Drive::E:
            // Only the partition root and the standard top-level folders are mapped; saves are kept as
            // saves/UDATA/... and saves/TDATA/... The root itself is saves/: XAPI opens the root of Partition1
            // at start-up (seen on the host boot harness, ADR 0023) and a title treats a failure as a bad drive.
            if (!comps.empty() && !(fold_equal(comps[0], "UDATA") || fold_equal(comps[0], "TDATA"))) return fail(PathError::NotMapped);
            prefix = "saves";
            if (!comps.empty()) comps[0] = ascii_lower(comps[0]) == "udata" ? "UDATA" : "TDATA";
            // Spell this title's own folder like T: and U: do, so E:\TDATA\5443000d and T:\ are one host folder.
            if (comps.size() >= 2 && valid_title_id(roots.title_id) && fold_equal(comps[1], roots.title_id))
                comps[1] = roots.title_id;
            break;
        case Drive::T:
            // On the Xbox T:\ is E:\TDATA\<title id>; both spellings must reach the same folder (review F21).
            if (!valid_title_id(roots.title_id)) return fail(PathError::NotMapped);
            prefix = "saves/TDATA/" + roots.title_id;
            break;
        case Drive::U:
            if (!valid_title_id(roots.title_id)) return fail(PathError::NotMapped);
            prefix = "saves/UDATA/" + roots.title_id;
            break;
        case Drive::Z: prefix = "cache/Z"; break;
        case Drive::X: prefix = "cache/X"; break;
        case Drive::Y: prefix = "cache/Y"; break;
        case Drive::C: prefix = "cache/C"; break;
        case Drive::P0:
            if (!comps.empty()) return fail(PathError::NotMapped);
            prefix = "cache";
            comps.push_back("partition0.img");
            break;
    }

    std::string host = roots.root;
    while (!host.empty() && host.back() == '/') host.pop_back();
    host += "/" + prefix;
    if (drive == Drive::D && !roots.game_dir.empty()) {
        host = roots.game_dir;
        while (!host.empty() && host.back() == '/') host.pop_back();
    }
    for (const auto& c : comps) host += "/" + c;
    if (host.size() > kMaxHostPath) return fail(PathError::PathTooLong);

    r.drive = drive;
    r.writable = writable;
    r.host_path = std::move(host);
    r.host_dir_prefix = prefix;
    r.components = std::move(comps);
    return r;
}

std::string game_dir_override(const std::string& root, const char* romfs_game) {
    (void)root;
    struct stat sb;
    if (romfs_game && *romfs_game && ::stat(romfs_game, &sb) == 0 && S_ISDIR(sb.st_mode)) return romfs_game;
    return std::string();
}

std::string game_dir(const std::string& root, const char* romfs_game) {
    const std::string o = game_dir_override(root, romfs_game);
    return o.empty() ? root + "/game" : o;
}

std::string root_from_argv0(const char* argv0) {
    if (!argv0 || !*argv0) return kFallbackRoot;
    std::string p = argv0;
    for (char& c : p) {
        if (static_cast<unsigned char>(c) < 0x20) return kFallbackRoot;
        if (c == '\\') c = '/';
    }
    const size_t slash = p.find_last_of('/');
    if (slash == std::string::npos || slash == 0) return kFallbackRoot;
    std::string dir = p.substr(0, slash);
    // a bare "sdmc:" or "sdmc:/" is not an app folder
    if (dir.back() == ':') return kFallbackRoot;
    if (p.find("..") != std::string::npos) return kFallbackRoot;
    if (dir.size() > 400) return kFallbackRoot;
    return dir;
}

CaseResolved resolve_case(const std::string& base_dir, const std::vector<std::string>& components, IDirLister& fs) {
    CaseResolved out;
    std::string cur = base_dir;
    while (!cur.empty() && cur.back() == '/') cur.pop_back();
    size_t i = 0;
    bool searching = true;
    for (; i < components.size(); ++i) {
        const std::string& want = components[i];
        std::string chosen = want;
        if (searching) {
            std::vector<std::string> names;
            bool found = false;
            if (fs.list(cur, names)) {
                std::vector<std::string> variants;
                for (const auto& n : names) {
                    if (n == want) { variants.clear(); variants.push_back(n); found = true; break; }
                    if (fold_equal(n, want)) variants.push_back(n);
                }
                if (!variants.empty()) {
                    found = true;
                    if (variants.size() > 1) out.ambiguous = true;
                    chosen = *std::min_element(variants.begin(), variants.end());
                }
            }
            if (found) ++out.resolved;
            else searching = false;
        }
        cur += "/" + chosen;
    }
    out.path = cur;
    out.all_found = out.resolved == components.size();
    return out;
}

std::vector<std::string> writable_dirs(const PathRoots& roots) {
    std::vector<std::string> d = {"saves", "saves/UDATA", "saves/TDATA"};
    if (valid_title_id(roots.title_id)) {
        d.push_back("saves/TDATA/" + roots.title_id);
        d.push_back("saves/UDATA/" + roots.title_id);
    }
    for (const char* c : {"cache", "cache/X", "cache/Y", "cache/Z", "cache/C"}) d.push_back(c);
    return d;
}

bool xbe_title_id(const unsigned char* x, size_t n, std::string& out) {
    auto u32 = [x](size_t o) {
        return static_cast<uint32_t>(x[o]) | static_cast<uint32_t>(x[o + 1]) << 8 | static_cast<uint32_t>(x[o + 2]) << 16 |
               static_cast<uint32_t>(x[o + 3]) << 24;
    };
    if (!x || n < 0x11C || std::memcmp(x, "XBEH", 4) != 0) return false;
    const uint32_t base = u32(0x104), cert = u32(0x118);
    if (cert < base) return false;
    const size_t off = static_cast<size_t>(cert - base);
    if (off > n || n - off < 12) return false;
    char t[9];
    std::snprintf(t, sizeof t, "%08X", static_cast<unsigned>(u32(off + 8)));
    out = t;
    return true;
}

}  // namespace ngb::platform
