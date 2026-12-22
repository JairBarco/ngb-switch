// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-env.txt writer (src/platform/env_edit.hpp, Settings > Experiments): one key changes, every other line is kept, the
// write is atomic (a failed write leaves the old file), and what it writes reads back through env_file.hpp.
#define NGB_TEST_NAME "platform_env_edit"
#include "check.hpp"

#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include "../../src/platform/env_edit.hpp"

using namespace ngb::platform;

namespace {
using Bytes = std::vector<std::uint8_t>;
struct MemFs : IFileOps {
    std::map<std::string, Bytes> files;
    int ops = 0, fail_op = -1;
    bool gate() { return ops++ != fail_op; }
    bool make_dirs(const std::string&) override { return true; }
    bool write_file(const std::string& p, const std::uint8_t* d, std::size_t n) override {
        if (!gate()) return false;
        files[p] = Bytes(d, d + n);
        return true;
    }
    bool read_file(const std::string& p, Bytes& out) override {
        auto it = files.find(p);
        if (it == files.end()) return false;
        out = it->second;
        return true;
    }
    bool exists(const std::string& p) override { return files.count(p) != 0; }
    bool rename_file(const std::string& a, const std::string& b) override {
        if (!gate() || !files.count(a) || files.count(b)) return false;
        files[b] = files[a];
        files.erase(a);
        return true;
    }
    bool remove_file(const std::string& p) override { return gate() && files.erase(p) != 0; }
    std::string text(const std::string& p) { const Bytes& b = files[p]; return std::string(b.begin(), b.end()); }
    void put(const std::string& p, const std::string& s) { files[p] = Bytes(s.begin(), s.end()); }
};
const std::string P = "sdmc:/switch/ngb-switch/ngb-env.txt";
}  // namespace

TEST(set_replaces_in_place_and_keeps_other_lines) {
    const std::string in = "# my notes\nNGB_PUSHER=sync   # keep\n\nOTHER_THING=1\n  NGB_PGRAPH_SHADOWS = lit # A/B\nweird line\n";
    const std::string out = env_text_set(in, "NGB_PGRAPH_SHADOWS", "map");
    CHECK(out == "# my notes\nNGB_PUSHER=sync   # keep\n\nOTHER_THING=1\nNGB_PGRAPH_SHADOWS=map\nweird line\n");
    CHECK(env_text_get(out, "NGB_PGRAPH_SHADOWS") == "map");
    CHECK(env_text_get(out, "NGB_PUSHER") == "sync");
}

TEST(set_appends_missing_key_and_fixes_missing_final_newline) {
    CHECK(env_text_set("", "NGB_IO_NONBLOCK", "1") == "NGB_IO_NONBLOCK=1\n");
    CHECK(env_text_set("NGB_A=1", "NGB_IO_NONBLOCK", "1") == "NGB_A=1\nNGB_IO_NONBLOCK=1\n");
}

TEST(empty_value_removes_the_key_and_its_duplicates) {
    const std::string in = "NGB_RENDER_SPLIT=0\r\n# NGB_RENDER_SPLIT=1 commented out stays\r\nNGB_X=2\r\nNGB_RENDER_SPLIT=1\r\n";
    const std::string out = env_text_set(in, "NGB_RENDER_SPLIT", "");
    CHECK(out == "# NGB_RENDER_SPLIT=1 commented out stays\r\nNGB_X=2\r\n");
    CHECK(env_text_get(out, "NGB_RENDER_SPLIT").empty());
    CHECK(env_text_set("NGB_Y=1\n", "NGB_NOT_THERE", "") == "NGB_Y=1\n");
}

TEST(duplicates_collapse_to_the_first_line_and_crlf_is_kept) {
    const std::string out = env_text_set("NGB_K=a\r\nNGB_K=b\r\n", "NGB_K", "c");
    CHECK(out == "NGB_K=c\r\n");
}

TEST(bad_keys_are_never_written) {
    CHECK(env_text_set("A=1\n", "PATH", "x") == "A=1\n");
    CHECK(env_text_set("A=1\n", "NGB_bad", "x") == "A=1\n");
    MemFs fs;
    std::string err;
    CHECK(!env_file_set(fs, P, "HOME", "1", &err) && err == "bad key");
    CHECK(fs.files.empty());
}

TEST(written_file_reads_back_through_the_loader) {
    MemFs fs;
    fs.put(P, "# hand notes\nNGB_PUSHER=sync\nFOO=bar\n");
    std::string err;
    CHECK(env_file_set(fs, P, "NGB_TEST_EDIT_A", "map", &err));
    CHECK(fs.text(P) == "# hand notes\nNGB_PUSHER=sync\nFOO=bar\nNGB_TEST_EDIT_A=map\n");
    CHECK(fs.exists(bak_name(P)) && !fs.exists(tmp_name(P)));   // atomic: temp renamed in, previous kept as .bak
    unsetenv("NGB_TEST_EDIT_A");
    unsetenv("NGB_PUSHER");
    const EnvFileResult r = apply_env_text(fs.text(P));
    CHECK(r.applied == 2 && std::string(std::getenv("NGB_TEST_EDIT_A")) == "map");
    unsetenv("NGB_TEST_EDIT_A");
    unsetenv("NGB_PUSHER");
}

TEST(absent_file_is_created) {
    MemFs fs;
    std::string err;
    CHECK(env_file_set(fs, P, "NGB_APU_SRC", "cubic", &err));
    CHECK(fs.text(P) == "NGB_APU_SRC=cubic\n");
    const int ops = fs.ops;
    CHECK(env_file_set(fs, P, "NGB_APU_SRC", "cubic", &err));   // no change: nothing written
    CHECK(fs.ops == ops);
}

TEST(failed_write_keeps_the_old_file) {
    for (int k = 0; k < 4; ++k) {
        MemFs fs;
        fs.put(P, "NGB_A=1\n");
        fs.fail_op = k;   // temp write, .bak removal / rename, commit rename
        std::string err;
        const bool ok = env_file_set(fs, P, "NGB_A", "2", &err);
        if (ok) continue;   // a step that was not needed on this path
        CHECK(!err.empty());
        // the file at P is the old one, or (commit failed) the old one is in .bak and recover_save() restores it at boot
        if (fs.exists(P)) CHECK(fs.text(P) == "NGB_A=1\n");
        else {
            CHECK(fs.exists(bak_name(P)));
            recover_save(fs, P);
            CHECK(fs.exists(P));
        }
    }
}

TEST(oversized_file_is_left_alone) {
    MemFs fs;
    fs.put(P, std::string(70 * 1024, '#'));
    std::string err;
    CHECK(!env_file_set(fs, P, "NGB_A", "1", &err) && err == "file too large");
}
