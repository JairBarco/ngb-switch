// SPDX-License-Identifier: GPL-3.0-or-later
// One self-test launch after another (src/platform/selftest_session.hpp) on an in-memory SD card: mode env, route
// input, checkpoints into SELFTEST lines, the M0 fallback verdict, the watchdog, a crash in the middle of a mode, and
// the chain ending. Synthetic frames and a synthetic route only.
#define NGB_TEST_NAME "platform_selftest_session"
#include "check.hpp"

#include <map>
#include <string>

#include "../../src/platform/selftest_session.hpp"

using namespace ngb::platform;
using namespace ngb::platform::selftest;

namespace {
struct Sd final : SessionIo {
    std::map<std::string, std::string> files, env;
    bool read(const std::string& p, std::string* out) override {
        auto it = files.find(p);
        if (it == files.end()) return false;
        *out = it->second;
        return true;
    }
    bool write(const std::string& p, const std::string& t) override { return files[p] = t, true; }
    bool append(const std::string& p, const std::string& l) override { return files[p] += l + "\n", true; }
    void set_env(const std::string& n, const std::string& v) override { env[n] = v; }
    int count(const std::string& what) const {
        const std::string& l = files.count("/sd/selftest/selftest.log") ? files.at("/sd/selftest/selftest.log") : std::string();
        int n = 0;
        for (std::size_t p = l.find(what); p != std::string::npos; p = l.find(what, p + 1)) ++n;
        return n;
    }
};
struct Built final : SelfTestHost {
    bool mode_available(const ModeSpec&) const override { return true; }
};
Config config(std::vector<std::string> modes) {
    Config c;
    c.enabled = true;
    c.modes = std::move(modes);
    c.checkpoints = {2, 4};
    c.watchdog_ms = 1000;
    c.mode_ms = 100000;
    return c;
}
bool frame(std::vector<std::uint8_t>* px, int* w, int* h) {
    *w = 32, *h = 16;
    px->assign(32 * 16 * 4, 128);
    return true;
}
const std::string kDir = "/sd/selftest";
}  // namespace

TEST(off_or_unconfigured_does_nothing) {
    Sd sd;
    Built b;
    Config c;
    Session s(c, default_modes(), b, sd, kDir);
    CHECK(!s.begin(0) && !s.active() && sd.files.empty() && sd.env.empty());
}

// The package's own route (romfs) is used when the card has none; a card route overrides it; neither: no route.
TEST(route_comes_from_the_fallback_when_the_card_has_none) {
    const std::string fb = "romfs:/ngb/test/route.txt";
    Built b;
    {
        Sd sd;
        sd.files[fb] = "1000 200 start\n";
        Session s(config({"M1"}), default_modes(), b, sd, kDir);
        s.set_route_fallback(fb);
        CHECK(s.begin(0) && s.has_route() && s.pad(0, 1100).buttons != 0);
    }
    {
        Sd sd;
        sd.files[fb] = "1000 200 start\n";
        sd.files[kDir + "/route.txt"] = "5000 200 start\n";   // the card wins
        Session s(config({"M1"}), default_modes(), b, sd, kDir);
        s.set_route_fallback(fb);
        CHECK(s.begin(0) && s.pad(0, 1100).buttons == 0 && s.pad(0, 5100).buttons != 0);
    }
    {
        Sd sd;
        Session s(config({"M1"}), default_modes(), b, sd, kDir);
        s.set_route_fallback(fb);
        CHECK(s.begin(0) && !s.has_route() && !s.chain_done());
    }
    {   // off: not done, not active
        Sd sd;
        Config off;
        Session s(off, default_modes(), b, sd, kDir);
        CHECK(!s.begin(0) && !s.chain_done());
    }
}

TEST(chain_of_three_launches) {
    Sd sd;
    Built b;
    sd.files[kDir + "/route.txt"] = "1000 200 start\n";
    const Config c = config({"M0", "M1", "M2"});
    {   // launch 1: M0, the forced failure; the switch reports the fallback
        Session s(c, default_modes(), b, sd, kDir);
        CHECK(s.begin(0) && s.mode_id() == "M0");
        CHECK(sd.env["NGB_GFX_BACKEND"] == "deko3d" && sd.env["NGB_GFX_DEKO3D_FAIL"] == "1");
        CHECK(sd.env["NGB_GAME_SPEED"] == "measure" && sd.env["NGB_PUSHER"] == "sync");   // fixed speed, deterministic
        CHECK(s.pad(0, 1100).buttons != 0 && s.pad(0, 2000).buttons == 0 && s.has_route());
        s.on_backend("requested=deko3d open=fail error=\"forced by NGB_GFX_DEKO3D_FAIL\" fallback=vulkan active=vulkan");
        for (std::uint64_t f = 1; f <= 4; ++f) s.on_flip(f, 100 * std::int64_t(f), frame);
        const std::string why = s.should_end(500);
        CHECK(why == "checkpoints" && s.verdict(why) == "pass");
        CHECK(s.end(s.verdict(why)));   // more modes: relaunch
    }
    {   // launch 2: M1 crashes after its first checkpoint (no end())
        Session s(c, default_modes(), b, sd, kDir);
        CHECK(s.begin(0) && s.mode_id() == "M1" && sd.env["NGB_GFX_BACKEND"] == "vulkan");
        s.on_flip(2, 100, frame);
    }
    {   // launch 3: the chain goes on with M2; M2 hangs (watchdog)
        Session s(c, default_modes(), b, sd, kDir);
        CHECK(s.begin(0) && s.mode_id() == "M2");
        s.on_flip(1, 100, frame);
        CHECK(s.should_end(1000).empty() && s.should_end(1101) == "watchdog");
        CHECK(s.verdict("watchdog") == "fail:watchdog");
        CHECK(!s.end("fail:watchdog"));   // the last mode
    }
    {   // launch 4: done; the summary line names every result
        Session s(c, default_modes(), b, sd, kDir);
        CHECK(!s.begin(0) && s.chain_done());
    }
    CHECK(sd.count("SELFTEST mode=M0 flip=2 size=32x16") == 1 && sd.count("SELFTEST mode=M0 flip=4") == 1);
    CHECK(sd.count("SELFTEST mode=M1 flip=2") == 1 && sd.count("SELFTEST_TILES mode=M0 flip=2 tile=32 tiles=1x1 means=128") == 1);
    CHECK(sd.count("chain=done results=M0=pass,M1=fail:crash-or-hang,M2=fail:watchdog") == 1);
}

TEST(m0_without_fallback_fails_and_reads_count) {
    Sd sd;
    Built b;
    Session s(config({"M0", "M3"}), default_modes(), b, sd, kDir);
    CHECK(s.begin(0));
    s.on_backend("requested=deko3d active=deko3d");
    CHECK(s.verdict("time") == "fail:no-fallback");
    Sd sd2;
    Session t(config({"M3"}), default_modes(), b, sd2, kDir);
    CHECK(t.begin(0) && t.mode_id() == "M3");
    t.on_flip(2, 10, [](std::vector<std::uint8_t>*, int*, int*) { return false; });
    CHECK(t.verdict("time") == "fail:read");
    CHECK(sd2.files[kDir + "/selftest.log"].find("flip=2 read=fail") != std::string::npos);
}

TEST(unreadable_state_restarts_the_chain) {
    Sd sd;
    Built b;
    sd.files[kDir + "/state.txt"] = "garbage";
    Session s(config({"M1"}), default_modes(), b, sd, kDir);
    CHECK(s.begin(0) && s.mode_id() == "M1" && sd.count("state=reset") == 1);
}

#include <unistd.h>

#include "../../src/platform/selftest_stdio.hpp"

TEST(stdio_io_round_trip) {
    char tmpl[] = "/tmp/ngb-selftest-XXXXXX";
    const char* d = mkdtemp(tmpl);
    CHECK(d != nullptr);
    if (!d) return;
    StdioSessionIo io;
    const std::string f = std::string(d) + "/state.txt", l = std::string(d) + "/selftest.log";
    std::string got;
    CHECK(!io.read(f, &got));
    CHECK(io.write(f, "a\n") && io.write(f, "ngb-selftest 1\nnext=0\n") && io.read(f, &got) && got == "ngb-selftest 1\nnext=0\n");
    CHECK(io.append(l, "one") && io.append(l, "two") && io.read(l, &got) && got == "one\ntwo\n");
    io.set_env("NGB_SELFTEST_UNIT", "x");
    CHECK(std::getenv("NGB_SELFTEST_UNIT") && std::string(std::getenv("NGB_SELFTEST_UNIT")) == "x");
    BuildHost no_dk(false), dk(true);
    CHECK(!no_dk.mode_available(default_modes()[3]) && no_dk.mode_available(default_modes()[1]) && dk.mode_available(default_modes()[3]));
    std::remove(f.c_str());
    std::remove(l.c_str());
    rmdir(d);
}
