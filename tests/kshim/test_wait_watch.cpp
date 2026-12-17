// SPDX-License-Identifier: GPL-3.0-or-later
// Wait watch (src/kshim/wait_watch.hpp): open waits are reported once after the first threshold and then once per
// repeat period, closed waits disappear, the table overflows safely. Synthetic names and addresses only.
#include "../platform/check.hpp"
#include "kshim_test.hpp"
#include "wait_watch.hpp"

namespace ww = ngb::kshim::waitwatch;

TEST(open_wait_reported_after_threshold_then_every_repeat) {
    ww::reset();
    const uint64_t tok = ww::begin("KeWaitForSingleObject", ww::expected_source(1), "obj=SynchronizationEvent@0x80012340", 3,
                                   2'000'000'000, -1);
    CHECK(tok != 0);
    const int64_t t0 = ww::wall_now_ns();
    CHECK(ww::report(5'000'000'000, 30'000'000'000, t0 + 4'900'000'000).empty());
    auto v = ww::report(5'000'000'000, 30'000'000'000, t0 + 5'100'000'000);
    CHECK(v.size() == 1);
    CHECK(v[0].find("WAIT KeWaitForSingleObject obj=SynchronizationEvent@0x80012340 by thread t3 for 5 s") == 0);
    CHECK(v[0].find("timeout none") != std::string::npos);
    CHECK(v[0].find("guest_ms 2000") != std::string::npos);
    CHECK(v[0].find("(signalled by: KeSetEvent/NtSetEvent") != std::string::npos);
    CHECK(ww::report(5'000'000'000, 30'000'000'000, t0 + 20'000'000'000).empty());
    CHECK(ww::report(5'000'000'000, 30'000'000'000, t0 + 35'200'000'000).size() == 1);
    CHECK(ww::dump(t0 + 36'000'000'000).find("for 36 s") != std::string::npos);
    ww::end(tok);
    CHECK(ww::report(5'000'000'000, 30'000'000'000, t0 + 90'000'000'000).empty());
    CHECK(ww::dump().empty());
}

TEST(scope_host_wait_and_overflow) {
    ww::reset();
    {
        ww::Scope s("io-completion", "the I/O worker thread", "read 4096 bytes");
        const std::string d = ww::dump(ww::wall_now_ns() + 7'000'000'000);
        CHECK(d.find("WAIT io-completion read 4096 bytes by thread host for 7 s") == 0);
    }
    CHECK(ww::dump().empty());
    std::vector<uint64_t> toks;
    for (unsigned i = 0; i < ww::kSlots + 3; ++i) toks.push_back(ww::begin("x", "y", "z", 1, -1, 10));
    CHECK(toks[ww::kSlots] == 0 && toks[ww::kSlots + 2] == 0);
    CHECK(ww::dump().find("3 waits not tracked") != std::string::npos);
    for (uint64_t t : toks) ww::end(t);
    ww::reset();
    CHECK(ww::dump().empty());
}

TEST(type_names_and_sources) {
    CHECK(std::string(ww::type_name(0)) == "NotificationEvent");
    CHECK(std::string(ww::type_name(5)) == "Semaphore");
    CHECK(std::string(ww::type_name(77)) == "Object");
    CHECK(std::string(ww::expected_source(9)).find("timer") != std::string::npos);
    CHECK(std::string(ww::expected_source(6)) == "the thread exiting");
}

