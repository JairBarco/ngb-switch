// SPDX-License-Identifier: GPL-3.0-or-later
#define NGB_TEST_NAME "platform_paths"
#include "check.hpp"

#include <cstdint>
#include <cstring>
#include <vector>
#include <map>
#include <set>
#include <string>

#include "../../src/platform/path_map.hpp"

using namespace ngb::platform;

static PathRoots roots() { PathRoots r; r.root = "sdmc:/switch/ngb-switch"; r.title_id = "4D530001"; return r; }
static const std::string R = "sdmc:/switch/ngb-switch";

TEST(drive_mapping_table) {
    auto d = map_xbox_path(roots(), "D:\\default.xbe");
    CHECK(d.ok() && d.host_path == R + "/game/default.xbe" && !d.writable && d.drive == Drive::D);
    auto e = map_xbox_path(roots(), "E:\\UDATA\\4d530001\\0000000000000001\\save.dat");
    CHECK(e.ok() && e.host_path == R + "/saves/UDATA/4D530001/0000000000000001/save.dat" && e.writable);  // same spelling as U:
    auto t = map_xbox_path(roots(), "T:\\config.bin");
    CHECK(t.ok() && t.host_path == R + "/saves/TDATA/4D530001/config.bin");
    auto u = map_xbox_path(roots(), "U:\\slot0\\game.sav");
    CHECK(u.ok() && u.host_path == R + "/saves/UDATA/4D530001/slot0/game.sav");
    auto z = map_xbox_path(roots(), "Z:\\shader.cache");
    CHECK(z.ok() && z.host_path == R + "/cache/Z/shader.cache");
    CHECK(map_xbox_path(roots(), "X:\\a").host_path == R + "/cache/X/a");
    CHECK(map_xbox_path(roots(), "Y:\\a").host_path == R + "/cache/Y/a");
    CHECK(map_xbox_path(roots(), "C:\\a").host_path == R + "/cache/C/a");
}

TEST(drive_letter_case_and_separators) {
    CHECK(map_xbox_path(roots(), "d:/Media/Movie.xmv").host_path == R + "/game/Media/Movie.xmv");
    CHECK(map_xbox_path(roots(), "D:\\Media/Sub\\x").host_path == R + "/game/Media/Sub/x");
    CHECK(map_xbox_path(roots(), "D:").host_path == R + "/game");
    CHECK(map_xbox_path(roots(), "D:\\").host_path == R + "/game");
    CHECK(map_xbox_path(roots(), "D:\\\\a\\\\\\b\\").host_path == R + "/game/a/b");
    CHECK(map_xbox_path(roots(), "D:\\a\\.\\b").host_path == R + "/game/a/b");
    CHECK(map_xbox_path(roots(), "D:\\a\\b\\..\\c").host_path == R + "/game/a/c");
}

TEST(device_style_paths) {
    CHECK(map_xbox_path(roots(), "\\Device\\CdRom0\\default.xbe").host_path == R + "/game/default.xbe");
    CHECK(map_xbox_path(roots(), "\\device\\cdrom0\\a").host_path == R + "/game/a");
    CHECK(map_xbox_path(roots(), "\\Device\\Harddisk0\\Partition1\\UDATA\\x").host_path == R + "/saves/UDATA/x");
    CHECK(map_xbox_path(roots(), "\\Device\\Harddisk0\\Partition5\\a").host_path == R + "/cache/Z/a");
    CHECK(map_xbox_path(roots(), "\\Device\\Harddisk0\\Partition2\\a").host_path == R + "/cache/C/a");
    CHECK(map_xbox_path(roots(), "\\??\\D:\\a").host_path == R + "/game/a");
    CHECK(map_xbox_path(roots(), "\\Device\\Harddisk0\\Partition9\\a").error == PathError::UnknownDrive);
    CHECK(map_xbox_path(roots(), "\\Device\\Floppy0\\a").error == PathError::UnknownDrive);
    CHECK(map_xbox_path(roots(), "\\Windows\\a").error == PathError::NoDrive);
}

TEST(e_drive_only_maps_udata_and_tdata) {
    CHECK(map_xbox_path(roots(), "E:\\udata\\x").host_path == R + "/saves/UDATA/x");  // case-insensitive, canonical
    CHECK(map_xbox_path(roots(), "E:\\TDATA\\x").host_path == R + "/saves/TDATA/x");
    CHECK(map_xbox_path(roots(), "E:\\").ok() && map_xbox_path(roots(), "E:\\").host_path == R + "/saves");  // partition root (ADR 0023)
    CHECK(map_xbox_path(roots(), "E:\\Other\\x").error == PathError::NotMapped);
    // Partition0 (raw disk start) is one image file; nothing below it maps.
    CHECK(map_xbox_path(roots(), "\\Device\\Harddisk0\\partition0").host_path == R + "/cache/partition0.img");
    CHECK(map_xbox_path(roots(), "\\Device\\Harddisk0\\Partition0\\x").error == PathError::NotMapped);
}

TEST(t_drive_and_e_tdata_are_one_folder) {
    // On the Xbox T:\ is E:\TDATA\<title id>: both spellings must reach the same host path (review F21).
    const std::string want = R + "/saves/TDATA/4D530001/sub/f.bin";
    CHECK(map_xbox_path(roots(), "T:\\sub\\f.bin").host_path == want);
    CHECK(map_xbox_path(roots(), "E:\\TDATA\\4D530001\\sub\\f.bin").host_path == want);
    CHECK(map_xbox_path(roots(), "e:\\tdata\\4d530001\\sub\\f.bin").host_path == want);  // title id spelled like T:
    CHECK(map_xbox_path(roots(), "\\Device\\Harddisk0\\Partition1\\TDATA\\4d530001\\sub\\f.bin").host_path == want);
    CHECK(map_xbox_path(roots(), "T:").host_path == R + "/saves/TDATA/4D530001");
    // Same rule for U: and E:\UDATA\<title id>.
    CHECK(map_xbox_path(roots(), "U:\\s").host_path == map_xbox_path(roots(), "E:\\UDATA\\4d530001\\s").host_path);
    // Another title's folder keeps its own spelling (case-insensitive lookup happens in resolve_case).
    CHECK(map_xbox_path(roots(), "E:\\TDATA\\0000abcd\\x").host_path == R + "/saves/TDATA/0000abcd/x");
    // T: cannot climb out of its title folder into a sibling title.
    CHECK(map_xbox_path(roots(), "T:\\..\\0000abcd\\x").error == PathError::Traversal);
}

TEST(unknown_and_missing_drives) {
    CHECK(map_xbox_path(roots(), "").error == PathError::Empty);
    CHECK(map_xbox_path(roots(), "file.txt").error == PathError::NoDrive);
    CHECK(map_xbox_path(roots(), "Q:\\a").error == PathError::UnknownDrive);
    CHECK(map_xbox_path(roots(), "1:\\a").error == PathError::UnknownDrive);
    CHECK(map_xbox_path(roots(), ":\\a").error == PathError::NoDrive);
}

TEST(traversal_is_rejected) {
    CHECK(map_xbox_path(roots(), "D:\\..\\x").error == PathError::Traversal);
    CHECK(map_xbox_path(roots(), "D:\\a\\..\\..\\x").error == PathError::Traversal);
    CHECK(map_xbox_path(roots(), "T:\\..\\..\\..\\etc\\passwd").error == PathError::Traversal);
    CHECK(map_xbox_path(roots(), "D:/../sdmc/x").error == PathError::Traversal);
    CHECK(map_xbox_path(roots(), "\\Device\\CdRom0\\..\\x").error == PathError::Traversal);
    // mixed separators
    CHECK(map_xbox_path(roots(), "D:\\a/..\\..").error == PathError::Traversal);
    // staying inside is fine, and the result never leaves its drive directory
    auto ok = map_xbox_path(roots(), "T:\\a\\b\\..\\..\\c");
    CHECK(ok.ok() && ok.host_path == R + "/saves/TDATA/4D530001/c");
    // drive switching tricks
    CHECK(map_xbox_path(roots(), "D:\\x\\E:\\y").error == PathError::BadCharacter);
    CHECK(map_xbox_path(roots(), "D:\\...\\x").error == PathError::TrailingDotOrSpace);
}

TEST(invalid_names_are_rejected) {
    CHECK(map_xbox_path(roots(), "D:\\a<b").error == PathError::BadCharacter);
    CHECK(map_xbox_path(roots(), "D:\\a|b").error == PathError::BadCharacter);
    CHECK(map_xbox_path(roots(), "D:\\a?b").error == PathError::BadCharacter);
    CHECK(map_xbox_path(roots(), "D:\\a*b").error == PathError::BadCharacter);
    CHECK(map_xbox_path(roots(), "D:\\a\"b").error == PathError::BadCharacter);
    CHECK(map_xbox_path(roots(), "D:\\a\tb").error == PathError::BadCharacter);
    CHECK(map_xbox_path(roots(), std::string("D:\\a\0b", 6)).error == PathError::BadCharacter);
    CHECK(map_xbox_path(roots(), "D:\\name.").error == PathError::TrailingDotOrSpace);
    CHECK(map_xbox_path(roots(), "D:\\name ").error == PathError::TrailingDotOrSpace);
    CHECK(map_xbox_path(roots(), "D:\\CON").error == PathError::ReservedName);
    CHECK(map_xbox_path(roots(), "D:\\nul.txt").error == PathError::ReservedName);
    CHECK(map_xbox_path(roots(), "D:\\LPT3").error == PathError::ReservedName);
    CHECK(map_xbox_path(roots(), "D:\\console").ok());      // prefix match is not a reserved name
    CHECK(map_xbox_path(roots(), "D:\\com10").ok());
    CHECK(map_xbox_path(roots(), "D:\\\xff\xfe").error == PathError::BadEncoding);
    CHECK(map_xbox_path(roots(), "D:\\\xC3").error == PathError::BadEncoding);       // truncated sequence
    CHECK(map_xbox_path(roots(), "D:\\\xC0\x80").error == PathError::BadEncoding);   // overlong
    CHECK(map_xbox_path(roots(), "D:\\caf\xC3\xA9").ok());                            // valid UTF-8
}

TEST(length_limits) {
    CHECK(map_xbox_path(roots(), "D:\\" + std::string(255, 'a')).ok());
    CHECK(map_xbox_path(roots(), "D:\\" + std::string(256, 'a')).error == PathError::ComponentTooLong);
    std::string deep = "D:";
    for (int i = 0; i < 100; ++i) deep += "\\abcdefghi";
    CHECK(map_xbox_path(roots(), deep).error == PathError::PathTooLong);
}

TEST(title_id_and_root_normalisation) {
    PathRoots r = roots();
    r.title_id = "not-hex!";
    CHECK(map_xbox_path(r, "U:\\a").error == PathError::NotMapped);
    CHECK(map_xbox_path(r, "T:\\a").error == PathError::NotMapped);  // T: is E:\TDATA\<title id> too
    CHECK(map_xbox_path(r, "D:\\a").ok());  // other drives unaffected
    r.root = "sdmc:/switch/ngb-switch///";
    CHECK(map_xbox_path(r, "D:\\a").host_path == R + "/game/a");
}

TEST(result_is_always_under_root_property) {
    // pseudo-fuzz over structured garbage: whenever mapping succeeds, the host path starts with root + "/" and has
    // no ".." component.
    const char* pieces[] = {"D:", "T:", "U:", "E:", "\\", "/", "..", ".", "a", "UDATA", " ", "\\Device\\CdRom0", "x.y", "\\??\\"};
    uint32_t x = 7;
    int succeeded = 0;
    bool all_ok = true;
    for (int n = 0; n < 5000; ++n) {
        std::string p;
        x = x * 1103515245u + 12345u;
        const int parts = 1 + static_cast<int>((x >> 16) % 7);
        for (int i = 0; i < parts; ++i) {
            x = x * 1103515245u + 12345u;
            p += pieces[(x >> 16) % (sizeof pieces / sizeof pieces[0])];
        }
        auto m = map_xbox_path(roots(), p);
        if (!m.ok()) continue;
        ++succeeded;
        const bool prefix = m.host_path.compare(0, R.size() + 1, R + "/") == 0;
        const bool dots = m.host_path.find("/../") != std::string::npos || m.host_path.find("/./") != std::string::npos ||
                          (m.host_path.size() >= 3 && m.host_path.compare(m.host_path.size() - 3, 3, "/..") == 0);
        if (!prefix || dots) all_ok = false;
    }
    CHECK(all_ok);
    CHECK(succeeded > 100);  // the generator is not vacuous
}

// ---- case-insensitive resolution ----
namespace {
struct MemDirs : IDirLister {
    std::map<std::string, std::set<std::string>> dirs;
    int lists = 0;
    bool list(const std::string& d, std::vector<std::string>& names) override {
        ++lists;
        auto it = dirs.find(d);
        if (it == dirs.end()) return false;
        names.assign(it->second.begin(), it->second.end());
        return true;
    }
};
}  // namespace

TEST(ascii_case_helpers) {
    CHECK(ascii_lower("AbC.XbE") == "abc.xbe");
    CHECK(fold_equal("Media", "MEDIA"));
    CHECK(!fold_equal("a", "ab"));
    CHECK(ascii_lower("\xC3\x89") == "\xC3\x89");  // non-ASCII untouched
}

TEST(case_resolution_finds_on_disk_spelling) {
    MemDirs fs;
    const std::string base = R + "/game";
    fs.dirs[base] = {"Media", "default.xbe"};
    fs.dirs[base + "/Media"] = {"Movie.XMV", "intro.xmv"};
    auto r = resolve_case(base, {"MEDIA", "movie.xmv"}, fs);
    CHECK(r.all_found && r.resolved == 2 && !r.ambiguous);
    CHECK(r.path == base + "/Media/Movie.XMV");
    r = resolve_case(base + "/", {"DEFAULT.XBE"}, fs);
    CHECK(r.all_found && r.path == base + "/default.xbe");
}

TEST(case_resolution_exact_match_wins_and_ambiguity_is_flagged) {
    MemDirs fs;
    const std::string base = R + "/game";
    fs.dirs[base] = {"data", "DATA", "Data"};
    auto r = resolve_case(base, {"DATA"}, fs);
    CHECK(r.path == base + "/DATA" && !r.ambiguous);  // exact spelling exists
    r = resolve_case(base, {"dAtA"}, fs);
    CHECK(r.ambiguous && r.path == base + "/DATA");   // smallest variant (uppercase sorts first), flagged
}

TEST(case_resolution_missing_tail_keeps_requested_spelling) {
    MemDirs fs;
    const std::string base = R + "/saves";
    fs.dirs[base] = {"UDATA"};
    fs.dirs[base + "/UDATA"] = {};
    auto r = resolve_case(base, {"udata", "NewDir", "file.dat"}, fs);
    CHECK(!r.all_found && r.resolved == 1);
    CHECK(r.path == base + "/UDATA/NewDir/file.dat");
    const int before = fs.lists;
    resolve_case(base, {"zzz", "a", "b"}, fs);
    CHECK(fs.lists - before == 1);  // stops listing once a component is missing
    // missing base directory
    auto m = resolve_case(R + "/nope", {"a"}, fs);
    CHECK(!m.all_found && m.path == R + "/nope/a");
}

TEST(mapping_and_case_resolution_combine) {
    MemDirs fs;
    fs.dirs[R + "/game"] = {"Levels"};
    fs.dirs[R + "/game/Levels"] = {"Level01.XBE"};
    auto m = map_xbox_path(roots(), "D:\\LEVELS\\level01.xbe");
    CHECK(m.ok());
    auto r = resolve_case(R + "/" + m.host_dir_prefix, m.components, fs);
    CHECK(r.all_found && r.path == R + "/game/Levels/Level01.XBE");
}

TEST(root_from_argv0) {
    CHECK(root_from_argv0("sdmc:/switch/ngb-switch/ngb-switch.nro") == "sdmc:/switch/ngb-switch");
    CHECK(root_from_argv0("sdmc:/switch/renamed folder/x.nro") == "sdmc:/switch/renamed folder");  // spaces are fine
    CHECK(root_from_argv0("/switch/ngb/x.nro") == "/switch/ngb");
    CHECK(root_from_argv0("sdmc:\\switch\\ngb\\x.nro") == "sdmc:/switch/ngb");
    CHECK(root_from_argv0(nullptr) == kFallbackRoot);
    CHECK(root_from_argv0("") == kFallbackRoot);
    CHECK(root_from_argv0("x.nro") == kFallbackRoot);
    CHECK(root_from_argv0("/x.nro") == kFallbackRoot);
    CHECK(root_from_argv0("sdmc:/x.nro") == kFallbackRoot);  // NRO at the SD root: not an app folder
}

TEST(writable_dirs_cover_e_and_t_drives) {
    const std::vector<std::string> d = writable_dirs(roots());
    const std::set<std::string> have(d.begin(), d.end());
    // Every writable drive's mapped directory is created, and parents come before children.
    for (const char* x : {"E:\\", "T:\\", "U:\\", "Z:\\", "X:\\", "Y:\\", "C:\\"}) {
        const MappedPath m = map_xbox_path(roots(), x);
        CHECK(m.ok() && m.writable);
        CHECK(have.count(m.host_dir_prefix) == 1);
    }
    for (size_t i = 0; i < d.size(); ++i) {
        const size_t s = d[i].rfind('/');
        if (s == std::string::npos) continue;
        bool parent_first = false;
        for (size_t k = 0; k < i; ++k) parent_first = parent_first || d[k] == d[i].substr(0, s);
        CHECK(parent_first);
    }
    PathRoots bad = roots();
    bad.title_id = "zz";
    for (const std::string& x : writable_dirs(bad)) CHECK(x.find("TDATA/") == std::string::npos && x.find("UDATA/") == std::string::npos);
}

TEST(xbe_title_id_from_synthetic_headers) {
    // Synthetic XBE header only: magic, base 0x10000, certificate at base + 0x180 with title id 0x4D530001.
    std::vector<unsigned char> x(0x200, 0);
    std::memcpy(x.data(), "XBEH", 4);
    auto put = [&](size_t o, uint32_t v) { for (int i = 0; i < 4; ++i) x[o + i] = static_cast<unsigned char>(v >> (8 * i)); };
    put(0x104, 0x10000);
    put(0x118, 0x10180);
    put(0x180 + 8, 0x4D530001);
    std::string id;
    CHECK(xbe_title_id(x.data(), x.size(), id) && id == "4D530001");
    CHECK(!xbe_title_id(x.data(), 0x184, id));  // certificate cut off
    put(0x118, 0x0FFF0);
    CHECK(!xbe_title_id(x.data(), x.size(), id));  // certificate below the base
    x[0] = 'Y';
    CHECK(!xbe_title_id(x.data(), x.size(), id));
    CHECK(!xbe_title_id(nullptr, 0, id));
}

TEST(game_dir_romfs_first) {
    PathRoots r = roots();
    // no romfs probe on the host: the plain <root>/game, and D:\ maps exactly as before
    CHECK(game_dir(R, "/nonexistent-ngb-romfs/game") == R + "/game");
    CHECK(game_dir_override(R, "/nonexistent-ngb-romfs/game").empty());
    CHECK(game_dir(R) == R + "/game");  // "romfs:/game" is never a directory on the host
    CHECK(map_xbox_path(r, "D:\\default.xbe").host_path == R + "/game/default.xbe");
    // a probe that exists wins, for D:\ only; saves stay under the root
    CHECK(game_dir(R, "/tmp") == "/tmp" && game_dir_override(R, "/tmp") == "/tmp");
    r.game_dir = "romfs:/game/";
    CHECK(map_xbox_path(r, "D:\\a\\b.xbe").host_path == "romfs:/game/a/b.xbe");
    CHECK(map_xbox_path(r, "E:\\UDATA\\x").host_path == R + "/saves/UDATA/x");
}
