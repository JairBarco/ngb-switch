// SPDX-License-Identifier: GPL-3.0-or-later
// "Export logs" bundler (src/platform/log_bundle.hpp): the newest diag file plus the boot logs and ngb-env.txt in one
// size-capped text file, key-length hex removed, written atomically.
#define NGB_TEST_NAME "platform_log_bundle"
#include "check.hpp"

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
    struct stat sb;
    CHECK(stat((path + ".tmp").c_str(), &sb) != 0);   // atomic: no temp file left
    for (const char* n : {"/logs/diag-001.txt", "/logs/diag-002.txt", "/boot-ui.log", "/boot.log", "/ngb-env.txt", "/settings.toml"})
        std::remove((root + n).c_str());
    std::remove(path.c_str());
    rmdir((root + "/logs").c_str());
    rmdir(root.c_str());
}
