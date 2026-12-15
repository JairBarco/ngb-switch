// SPDX-License-Identifier: GPL-3.0-or-later
#define NGB_TEST_NAME "platform_save"
#include "check.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <unistd.h>

#include "../../src/platform/atomic_save.hpp"

using namespace ngb::platform;

namespace {
using Bytes = std::vector<uint8_t>;
Bytes B(const std::string& s) { return Bytes(s.begin(), s.end()); }

// In-memory FS modelling the SD card: rename fails if the destination exists (FAT devoptab), and a simulated power
// cut after N mutating operations: the op that hits the limit applies partially (writes only half) and everything
// after it is ignored.
struct FakeFs : IFileOps {
    std::map<std::string, Bytes> files;
    int ops = 0;
    int cut_at = -1;     // cut power when ops reaches this count (-1 = never)
    bool dead = false;
    int fail_op = -1;    // make this single op fail without a power cut
    int made_dirs = 0;

    bool gate(bool& partial) {
        partial = false;
        if (dead) return false;
        if (ops == fail_op) { ++ops; return false; }
        if (ops == cut_at) { dead = true; partial = true; ++ops; return false; }
        ++ops;
        return true;
    }
    bool make_dirs(const std::string&) override { ++made_dirs; return true; }
    bool write_file(const std::string& p, const uint8_t* d, size_t n) override {
        bool partial;
        if (!gate(partial)) {
            if (partial) files[p] = Bytes(d, d + n / 2);  // torn write
            return false;
        }
        files[p] = Bytes(d, d + n);
        return true;
    }
    bool read_file(const std::string& p, Bytes& out) override {
        if (dead) return false;
        auto it = files.find(p);
        if (it == files.end()) return false;
        out = it->second;
        return true;
    }
    bool exists(const std::string& p) override { return files.count(p) != 0; }
    bool rename_file(const std::string& a, const std::string& b) override {
        bool partial;
        if (!gate(partial)) return false;
        if (!files.count(a) || files.count(b)) return false;
        files[b] = files[a];
        files.erase(a);
        return true;
    }
    bool remove_file(const std::string& p) override {
        bool partial;
        if (!gate(partial)) return false;
        return files.erase(p) != 0;
    }
    // "reboot": power is back, state is whatever survived
    void reboot() { dead = false; cut_at = -1; fail_op = -1; }
};
const std::string P = "sdmc:/switch/ngb-switch/saves/UDATA/x/save.dat";
}  // namespace

TEST(first_save_creates_file_without_leftovers) {
    FakeFs fs;
    const Bytes d = B("hello");
    CHECK(save_atomic(fs, P, d.data(), d.size()) == SaveResult::Ok);
    CHECK(fs.files[P] == d);
    CHECK(!fs.exists(P + ".tmp") && !fs.exists(P + ".bak"));
    CHECK(fs.made_dirs == 1);
}

TEST(second_save_keeps_one_backup_of_previous) {
    FakeFs fs;
    save_atomic(fs, P, B("v1").data(), 2);
    save_atomic(fs, P, B("v2").data(), 2);
    CHECK(fs.files[P] == B("v2") && fs.files[P + ".bak"] == B("v1"));
    save_atomic(fs, P, B("v3").data(), 2);
    CHECK(fs.files[P] == B("v3") && fs.files[P + ".bak"] == B("v2"));  // only one generation kept
    CHECK(!fs.exists(P + ".tmp"));
}

TEST(empty_and_large_saves) {
    FakeFs fs;
    CHECK(save_atomic(fs, P, nullptr, 0) == SaveResult::Ok);
    CHECK(fs.files[P].empty());
    Bytes big(300000);
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<uint8_t>(i * 31);
    CHECK(save_atomic(fs, P, big.data(), big.size()) == SaveResult::Ok);
    CHECK(fs.files[P] == big);
}

TEST(write_failure_leaves_old_save_untouched) {
    FakeFs fs;
    save_atomic(fs, P, B("old").data(), 3);
    fs.fail_op = fs.ops;  // the temp write fails
    CHECK(save_atomic(fs, P, B("new").data(), 3) == SaveResult::TmpWriteFailed);
    CHECK(fs.files[P] == B("old") && !fs.exists(P + ".tmp"));
}

TEST(backup_rename_failure_leaves_old_save_and_cleans_tmp) {
    FakeFs fs;
    save_atomic(fs, P, B("old").data(), 3);
    save_atomic(fs, P, B("mid").data(), 3);  // creates a .bak so the remove step runs too
    fs.fail_op = fs.ops + 1;                  // op0 = tmp write, op1 = remove old .bak
    CHECK(save_atomic(fs, P, B("new").data(), 3) == SaveResult::BackupFailed);
    CHECK(fs.files[P] == B("mid") && !fs.exists(P + ".tmp"));
}

TEST(commit_failure_restores_previous) {
    FakeFs fs;
    save_atomic(fs, P, B("old").data(), 3);
    fs.fail_op = fs.ops + 2;  // write tmp, rename P->bak, then rename tmp->P fails
    CHECK(save_atomic(fs, P, B("new").data(), 3) == SaveResult::CommitFailed);
    CHECK(fs.files[P] == B("old"));
    CHECK(!fs.exists(P + ".tmp"));
}

TEST(power_cut_at_every_step_overwrite_always_recovers_old_or_new) {
    for (int cut = 0; cut < 8; ++cut) {
        FakeFs fs;
        save_atomic(fs, P, B("OLD-DATA").data(), 8);
        save_atomic(fs, P, B("MID-DATA").data(), 8);  // now a .bak exists as in real use
        fs.ops = 0;
        fs.cut_at = cut;
        const SaveResult r = save_atomic(fs, P, B("NEW-DATA").data(), 8);
        fs.reboot();
        recover_save(fs, P);
        CHECK(fs.exists(P));
        const Bytes got = fs.files[P];
        const bool old_or_new = got == B("MID-DATA") || got == B("NEW-DATA");
        CHECK(old_or_new);
        if (r == SaveResult::Ok) CHECK(got == B("NEW-DATA"));  // no cut happened within the sequence
        CHECK(!fs.exists(P + ".tmp"));
    }
}

TEST(power_cut_at_every_step_first_save_leaves_nothing_or_new) {
    for (int cut = 0; cut < 4; ++cut) {
        FakeFs fs;
        fs.cut_at = cut;
        save_atomic(fs, P, B("FIRST").data(), 5);
        fs.reboot();
        recover_save(fs, P);
        CHECK(!fs.exists(P + ".tmp"));
        if (fs.exists(P)) CHECK(fs.files[P] == B("FIRST"));  // never a torn file
    }
}

TEST(recovery_cases) {
    FakeFs fs;
    CHECK(recover_save(fs, P) == RecoverAction::Nothing);
    fs.files[P] = B("cur");
    fs.files[P + ".tmp"] = B("stale");
    CHECK(recover_save(fs, P) == RecoverAction::RemovedTmp && fs.files[P] == B("cur") && !fs.exists(P + ".tmp"));
    // crash window between the two renames, tmp complete
    fs.files.clear();
    fs.files[P + ".bak"] = B("old");
    fs.files[P + ".tmp"] = B("new");
    CHECK(recover_save(fs, P) == RecoverAction::PromotedTmp && fs.files[P] == B("new") && fs.files[P + ".bak"] == B("old"));
    // target and tmp gone, backup remains
    fs.files.clear();
    fs.files[P + ".bak"] = B("old");
    CHECK(recover_save(fs, P) == RecoverAction::RestoredBackup && fs.files[P] == B("old"));
    // only a torn first-save tmp
    fs.files.clear();
    fs.files[P + ".tmp"] = B("tor");
    CHECK(recover_save(fs, P) == RecoverAction::RemovedTmp && fs.files.empty());
}

TEST(posix_file_ops_roundtrip_on_real_disk) {
    char tmpl[] = "/tmp/ngb-save-test-XXXXXX";
    const char* dir = mkdtemp(tmpl);
    CHECK(dir != nullptr);
    if (!dir) return;
    PosixFileOps fs;
    const std::string path = std::string(dir) + "/a/b/save.dat";
    CHECK(save_atomic(fs, path, B("one").data(), 3) == SaveResult::Ok);
    CHECK(save_atomic(fs, path, B("two!").data(), 4) == SaveResult::Ok);
    Bytes out;
    CHECK(fs.read_file(path, out) && out == B("two!"));
    CHECK(fs.read_file(path + ".bak", out) && out == B("one"));
    CHECK(!fs.exists(path + ".tmp"));
    CHECK(recover_save(fs, path) == RecoverAction::Nothing);
    CHECK(!fs.read_file(path + ".missing", out));
    // a file where a directory is needed
    CHECK(!fs.make_dirs(path + "/x"));
    // cleanup
    fs.remove_file(path); fs.remove_file(path + ".bak");
    std::string cmd = std::string("rm -rf '") + dir + "'";
    CHECK(std::system(cmd.c_str()) == 0);
}
