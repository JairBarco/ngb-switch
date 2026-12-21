// SPDX-License-Identifier: GPL-3.0-or-later
// The "could not start" reason line (src/switch/boot/boot_fail_log.hpp): one line, the code, the reason, capped; and the
// runtime's last "[boot]" line kept for it. Synthetic text only.
#define NGB_TEST_NAME "boot_fail_log"
#include "../platform/check.hpp"

#include <string>
#include <thread>

#include "boot_fail_log.hpp"

using namespace ngb::boot;

TEST(the_line_names_the_path_the_code_and_the_reason) {
    const std::string l = boot_fail_line("runtime-setup", 5, "stage=entry end= last_log=[boot] could not start the entry thread");
    CHECK(l == "BOOT_FAIL where=runtime-setup rc=5 reason=stage=entry end= last_log=[boot] could not start the entry thread");
    // boot_progress.cpp fsyncs lines containing "FAIL" at once (urgent_line): the reason is on the card before any wait.
    CHECK(l.find("FAIL") != std::string::npos);
}

TEST(a_result_code_is_also_printed_in_hex) {
    CHECK(boot_fail_line("boot-thread", 0xCE01, "x") == "BOOT_FAIL where=boot-thread rc=52737(0xce01) reason=x");
    CHECK(boot_fail_line("guest-setup", 2, "x").find(" rc=2 ") != std::string::npos);
    CHECK(boot_fail_line("guest-setup", -1, "x").find(" rc=-1 ") != std::string::npos);
}

TEST(multi_line_reports_become_one_line) {
    CHECK(fold_reason("stage=run end=relaunch\nnv2a: x\r\nexports reached: a b\n\n") ==
          "stage=run end=relaunch | nv2a: x | exports reached: a b");
    CHECK(fold_reason("") == "-");
    CHECK(boot_fail_line(nullptr, 0, "") == "BOOT_FAIL where=? rc=0 reason=-");
    CHECK(boot_fail_line("x", 0, "a\nb").find('\n') == std::string::npos);
}

TEST(long_reasons_are_capped) {
    const std::string r = fold_reason(std::string(5000, 'a'));
    CHECK(r.size() == kFailReasonMax);
    CHECK(r.compare(r.size() - 3, 3, "...") == 0);
    CHECK(fold_reason(std::string(kFailReasonMax, 'b')).size() == kFailReasonMax);
}

TEST(the_last_boot_line_skips_other_text_and_first_call_lines) {
    LastBootLine l;
    CHECK(l.get().empty());
    l.feed("[boot] stage_ms xbe_read=3");
    l.feed("[kshim info] something");
    CHECK(l.get() == "[boot] stage_ms xbe_read=3");
    l.feed("[boot] could not start the entry thread (status 0xC0000017)");
    l.feed("[boot] first call: xboxkrnl!NtClose");
    CHECK(l.get() == "[boot] could not start the entry thread (status 0xC0000017)");
}

TEST(the_last_boot_line_is_safe_across_threads) {
    LastBootLine l;
    std::thread a([&] { for (int i = 0; i < 500; ++i) l.feed("[boot] a"); });
    std::thread b([&] { for (int i = 0; i < 500; ++i) l.feed("[boot] b"); });
    a.join();
    b.join();
    const std::string g = l.get();
    CHECK(g == "[boot] a" || g == "[boot] b");
}
