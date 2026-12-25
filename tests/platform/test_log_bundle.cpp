// SPDX-License-Identifier: GPL-3.0-or-later
// "Export logs" bundler (src/platform/log_bundle.hpp): the newest diag file plus the boot logs and ngb-env.txt in one
// size-capped text file, key-length hex removed, written atomically.
#define NGB_TEST_NAME "platform_log_bundle"
#include "check.hpp"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "../../src/platform/log_bundle.hpp"

using namespace ngb::platform;

namespace {
void write(const std::string& p, const std::string& s) {
    std::FILE* f = std::fopen(p.c_str(), "wb");
    if (!f) return;
    std::fwrite(s.data(), 1, s.size(), f);
    std::fclose(f);
}
std::string read(const std::string& p) {
    std::string s;
    std::FILE* f = std::fopen(p.c_str(), "rb");
    if (!f) return s;
    char b[4096];
    std::size_t n;
    while ((n = std::fread(b, 1, sizeof b, f)) > 0) s.append(b, n);
    std::fclose(f);
    return s;
}
}  // namespace

TEST(newest_diag_picks_the_highest_session) {
    CHECK(newest_diag({"diag-002.txt", "diag-010.txt", "diag-009.txt", "diag-011.old.txt", "boot.log", "diag-x.txt"}) ==
          "diag-010.txt");
    CHECK(newest_diag({"diag-1000.txt", "diag-999.txt"}) == "diag-1000.txt");
    CHECK(newest_diag({"notes.txt"}).empty());
}

TEST(key_length_hex_is_removed_short_hex_kept) {
    const std::string key(32, 'a');
    CHECK(redact_log_text("header_key = " + key + "\n") == "header_key = [hex removed]\n");
    CHECK(redact_log_text("pipeline 0123456789abcdef ok") == "pipeline 0123456789abcdef ok");
    CHECK(redact_log_text(std::string("a\0b", 3)) == "ab");
}

TEST(bundle_has_every_part_and_marks_missing_ones) {
    std::vector<LogPart> parts(3);
    parts[0].name = "logs/diag-003.txt"; parts[0].present = true; parts[0].text = "DIAG one\nFRAMES 60\n";
    parts[1].name = "boot-stage.txt"; parts[1].present = false;
    parts[2].name = "ngb-env.txt"; parts[2].present = true; parts[2].text = "NGB_IO_NONBLOCK=1";
    const std::string t = bundle_logs_text("ngb-switch logs", parts);
    CHECK(t.find("ngb-switch logs\n") == 0);
    CHECK(t.find("===== logs/diag-003.txt =====\nDIAG one\nFRAMES 60\n") != std::string::npos);
    CHECK(t.find("===== boot-stage.txt (not found) =====") != std::string::npos);
    CHECK(t.find("===== ngb-env.txt =====\nNGB_IO_NONBLOCK=1\n") != std::string::npos);
    CHECK(t.size() > 20 && t.compare(t.size() - 16, 16, "===== end =====\n") == 0);
}

TEST(bundle_is_capped_and_keeps_the_newest_lines) {
    std::string big;
    for (int i = 0; i < 20000; ++i) big += "line " + std::to_string(i) + "\n";
    std::vector<LogPart> parts(2);
    parts[0].name = "boot-ui.log"; parts[0].present = true; parts[0].text = big;
    parts[1].name = "boot.log"; parts[1].present = true; parts[1].text = big;
    const std::string t = bundle_logs_text("t", parts, 4096, 6000);
    CHECK(t.size() <= 6000 + 64);
    CHECK(t.find("===== boot-ui.log (newest part only) =====\nline ") != std::string::npos);
    CHECK(t.find("line 19999\n") != std::string::npos);
    CHECK(t.find("line 0\n") == std::string::npos);
    const std::string full = bundle_logs_text("t", parts);
    CHECK(full.size() <= kLogBundleCap + 64);
}

TEST(export_writes_one_file_from_the_root) {
    char tmpl[] = "/tmp/ngb-logbundle-XXXXXX";
    const char* d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    if (!d) return;
    const std::string root = d;
    mkdir((root + "/logs").c_str(), 0755);
    write(root + "/logs/diag-001.txt", "DIAG old\n");
    write(root + "/logs/diag-002.txt", "DIAG newest\n");
    write(root + "/boot-ui.log", "BOOT_UI ok\n");
    write(root + "/boot.log", "boot " + std::string(40, 'F') + "\n");
    write(root + "/ngb-env.txt", "NGB_RENDER_SPLIT=0\n");
    write(root + "/settings.toml", "not bundled\n");
    mkdir((root + "/selftest").c_str(), 0755);
    write(root + "/selftest/selftest.log", "SELFTEST mode=M0 result=pass\n");
    write(root + "/selftest/state.txt", "ngb-selftest 1\nnext=1\nM0=pass\n");
    write(root + "/selftest/route.txt", "not bundled either\n");
    write(root + "/logs/dkreplay.log", "DKREPLAY result=PASS captures=8\n");
    PosixFileOps fs;
    std::string path, err;
    CHECK(export_logs(fs, root, "20261222-041500", "ngb-switch test", &path, &err));
    CHECK(path == root + "/ngb-logs-20261222-041500.txt");
    const std::string t = read(path);
    CHECK(t.find("===== logs/diag-002.txt =====\nDIAG newest\n") != std::string::npos);
    CHECK(t.find("DIAG old") == std::string::npos);
    CHECK(t.find("BOOT_UI ok") != std::string::npos);
    CHECK(t.find("===== boot-stage.txt (not found) =====") != std::string::npos);
    CHECK(t.find("boot [hex removed]") != std::string::npos);
    CHECK(t.find("NGB_RENDER_SPLIT=0") != std::string::npos);
    CHECK(t.find("not bundled") == std::string::npos);
    CHECK(t.find("===== selftest/selftest.log =====\nSELFTEST mode=M0 result=pass\n") != std::string::npos);
    CHECK(t.find("===== logs/dkreplay.log =====\nDKREPLAY result=PASS captures=8\n") != std::string::npos);
    CHECK(t.find("===== logs/dkprobe.log (not found) =====") != std::string::npos);   // absent: named, not an error
    CHECK(t.find("===== selftest/state.txt =====\nngb-selftest 1\nnext=1\nM0=pass\n") != std::string::npos);
    struct stat sb;
    CHECK(stat((path + ".tmp").c_str(), &sb) != 0);   // atomic: no temp file left
    for (const char* n : {"/logs/diag-001.txt", "/logs/diag-002.txt", "/boot-ui.log", "/boot.log", "/ngb-env.txt", "/settings.toml", "/selftest/selftest.log", "/selftest/state.txt", "/selftest/route.txt", "/logs/dkreplay.log"})
        std::remove((root + n).c_str());
    std::remove(path.c_str());
    rmdir((root + "/selftest").c_str());
    rmdir((root + "/logs").c_str());
    rmdir(root.c_str());
}

namespace {
// Longest run of hex digits in s.
std::size_t longest_hex_run(const std::string& s) {
    std::size_t best = 0, cur = 0;
    for (char c : s) {
        cur = std::isxdigit(static_cast<unsigned char>(c)) ? cur + 1 : 0;
        if (cur > best) best = cur;
    }
    return best;
}
}  // namespace

// Export logs over a fake card root as the console lays it out: the bundle is <root>/ngb-logs-<stamp>.txt, at most 1 MiB
// even with big logs, has no hex run as long as a key, and carries nothing from the game or save folders next to the logs.
TEST(export_over_a_fake_card_root_is_capped_keyless_and_has_no_game_data) {
    char tmpl[] = "/tmp/ngb-logcard-XXXXXX";
    const char* d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    if (!d) return;
    const std::string root = d;
    for (const char* sub : {"/logs", "/game", "/saves", "/keys"}) mkdir((root + sub).c_str(), 0755);
    const std::string key = "0123456789abcdef0123456789ABCDEF0123";   // 36 hex digits: a dummy key
    std::string big;
    for (int i = 0; i < 40000; ++i) big += "FRAMES n=" + std::to_string(i) + " mean=33.3 p99=41.0\n";   // ~1.3 MiB
    write(root + "/logs/diag-004.txt", "DIAG run 4\n" + big + "DIAG_TAIL newest\n");
    write(root + "/logs/diag-003.old.txt", "DIAG older half\n");
    write(root + "/boot-ui.log", big + "BOOT_UI tail\n");
    write(root + "/boot-stage.txt", "TitleFrame\n");
    write(root + "/boot.log", "boot ok\ntitle_key=" + key + "\n" + big);
    write(root + "/ngb-env.txt", "# test\nNGB_PUSHER_PARK=1\nNGB_DUMMY_KEY=" + key + "\n");
    // what must never travel: game files, saves, keys, the disc image (markers only, no real data)
    write(root + "/game/default.xbe", "XBEH GAME_DATA_MARKER_XBE\n");
    write(root + "/saves/save.dat", "SAVE_DATA_MARKER\n");
    write(root + "/keys/prod.keys", "header_key = " + key + " KEYFILE_MARKER\n");
    write(root + "/NGB.iso", "MICROSOFT*XBOX*MEDIA ISO_DATA_MARKER\n");
    write(root + "/settings.toml", "SETTINGS_MARKER\n");
    PosixFileOps fs;
    std::string path, err;
    CHECK(export_logs(fs, root, "20261222-120000", "ngb-switch test bundle", &path, &err));
    CHECK(path == root + "/ngb-logs-20261222-120000.txt");
    const std::string t = read(path);
    CHECK(!t.empty() && t.size() <= kLogBundleCap);
    CHECK(longest_hex_run(t) < 32);
    CHECK(t.find(key) == std::string::npos && t.find("[hex removed]") != std::string::npos);
    CHECK(t.find("NGB_PUSHER_PARK=1") != std::string::npos);
    CHECK(t.find("DIAG_TAIL newest") != std::string::npos && t.find("DIAG older half") == std::string::npos);
    CHECK(t.find("TitleFrame") != std::string::npos && t.find("BOOT_UI tail") != std::string::npos);
    for (const char* m : {"GAME_DATA_MARKER_XBE", "XBEH", "SAVE_DATA_MARKER", "KEYFILE_MARKER", "ISO_DATA_MARKER",
                          "MICROSOFT*XBOX*MEDIA", "SETTINGS_MARKER", "default.xbe", "NGB.iso", "prod.keys"})
        CHECK(t.find(m) == std::string::npos);
    for (const char* n : {"/logs/diag-004.txt", "/logs/diag-003.old.txt", "/boot-ui.log", "/boot-stage.txt", "/boot.log",
                          "/ngb-env.txt", "/game/default.xbe", "/saves/save.dat", "/keys/prod.keys", "/NGB.iso", "/settings.toml"})
        std::remove((root + n).c_str());
    std::remove(path.c_str());
    for (const char* sub : {"/logs", "/game", "/saves", "/keys"}) rmdir((root + sub).c_str());
    rmdir(root.c_str());
}
