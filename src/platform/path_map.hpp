// SPDX-License-Identifier: GPL-3.0-or-later
// Xbox path namespace (D:\ E:\ T:\ U:\ Z:\ ...) -> SD-card layout. Pure string logic: no filesystem access except
// through the IDirLister interface, so traversal and case rules are unit-tested on the host.
// Layout and rules: docs/architecture/PLATFORM_LAYER.md sections 3-4, docs/architecture/PLATFORM_CODE.md.
// Drive meanings (D = game disc, E = main HDD partition with UDATA/TDATA, T = title data, U = user data of the current
// title, Z/X/Y = cache partitions, C = system) follow the public xboxdevwiki/nxdk usage and are UNVERIFIED for this
// game until its XBE is read; unknown drives are rejected, never guessed.
#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace ngb::platform {

enum class PathError {
    None, Empty, NoDrive, UnknownDrive, NotMapped, BadCharacter, BadEncoding, ReservedName,
    TrailingDotOrSpace, Traversal, ComponentTooLong, PathTooLong,
};
const char* to_string(PathError);

// P0 = \Device\Harddisk0\Partition0, the raw start of the hard disk (config area), kept as one image file
// cache/partition0.img; only the bare device path maps (no files below it).
enum class Drive : char { D = 'D', E = 'E', T = 'T', U = 'U', Z = 'Z', X = 'X', Y = 'Y', C = 'C', P0 = '0' };

struct PathRoots {
    std::string root = "sdmc:/switch/ngb-switch";  // no trailing slash; derived from argv[0] by the backend
    std::string title_id = "00000000";             // 8 hex digits, used for U:\ ; replaced once the XBE is known
    // D:\ host directory when it is not <root>/game (an installed title serves the game files from romfs:/game).
    // Empty (the default) keeps the <root>/game mapping bit for bit.
    std::string game_dir;
};

// The game folder: `romfs_game` (default "romfs:/game") when that directory exists, else <root>/game. Saves, cache,
// logs and settings always stay under <root>. romfs: is only mounted in a title with a RomFS (libnx romfsInit).
std::string game_dir(const std::string& root, const char* romfs_game = "romfs:/game");
// "" when game_dir() is the plain <root>/game, else the romfs folder (what PathRoots::game_dir takes).
std::string game_dir_override(const std::string& root, const char* romfs_game = "romfs:/game");

struct MappedPath {
    PathError error = PathError::None;
    Drive drive = Drive::D;
    bool writable = false;             // D: is read-only (the disc)
    std::string host_path;             // full host path, "/" separators, no trailing slash
    std::string host_dir_prefix;       // the mapped directory of the drive, relative to root (e.g. "saves/UDATA/00000000")
    std::vector<std::string> components;  // normalised components below the drive's mapped directory
    bool ok() const { return error == PathError::None; }
};

constexpr size_t kMaxHostPath = 768;   // below libnx FS_MAX_PATH (0x301); unverified margin
constexpr size_t kMaxComponent = 255;

MappedPath map_xbox_path(const PathRoots& roots, std::string_view xbox_path);

// ASCII case folding (FATX/FAT names the game uses are ASCII; non-ASCII bytes compare exactly).
std::string ascii_lower(std::string_view s);
bool fold_equal(std::string_view a, std::string_view b);

// Root directory from argv[0] (the NRO path, e.g. "sdmc:/switch/ngb-switch/ngb-switch.nro" or
// "/switch/ngb-switch/ngb-switch.nro"): its directory, so a renamed folder works. Falls back to
// "sdmc:/switch/ngb-switch" when argv[0] is missing, has no directory, or contains control characters.
std::string root_from_argv0(const char* argv0);
constexpr const char* kFallbackRoot = "sdmc:/switch/ngb-switch";

// Save paths on the SD card (PLATFORM_CODE.md section 4): the folders the writable drives map to, relative to
// roots.root, parents first: saves/ (E:\), saves/UDATA, saves/TDATA, saves/TDATA/<title id> (T:\) and
// saves/UDATA/<title id> (U:\) when the title id is valid, cache/ and cache/X|Y|Z|C. The game NRO creates them
// before the boot, so the title finds T:\ and U:\ as it would on a console.
std::vector<std::string> writable_dirs(const PathRoots& roots);

// The title id ("%08X", as the kernel shim spells it) from an XBE's headers: magic "XBEH", base address at 0x104,
// certificate address at 0x118, title id at certificate + 8 (xboxdevwiki "Xbe", https://xboxdevwiki.net/Xbe).
// Reads only the bytes given; false when they are not an XBE or the certificate lies outside them.
bool xbe_title_id(const unsigned char* xbe, size_t n, std::string& out);

class IDirLister {
public:
    virtual ~IDirLister() = default;
    // Names (not paths) in a host directory; false when the directory does not exist.
    virtual bool list(const std::string& dir_host_path, std::vector<std::string>& names) = 0;
};

struct CaseResolved {
    std::string path;            // best host path: found components in on-disk spelling, the rest as requested
    size_t resolved = 0;         // how many leading components exist on disk
    bool all_found = false;
    bool ambiguous = false;      // some component matched several entries differing only by case
};
// Resolves components case-insensitively under base_dir (a host directory that exists). Exact match wins; among
// several case-variants the lexicographically smallest is used and `ambiguous` is set (caller logs a warning).
CaseResolved resolve_case(const std::string& base_dir, const std::vector<std::string>& components, IDirLister& fs);

}  // namespace ngb::platform
