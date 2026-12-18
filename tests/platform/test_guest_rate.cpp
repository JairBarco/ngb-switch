// SPDX-License-Identifier: GPL-3.0-or-later
// GuestRateTimeline: the game's own flips per second and the 10 s window timeline (synthetic counters).
#include <cmath>
#include <cstdio>
#include <string>

#include "guest_rate.hpp"

static int fails = 0;
#define CHECK(c)                                                         \
    do {                                                                 \
        if (!(c)) {                                                      \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);     \
            ++fails;                                                     \
        }                                                                \
    } while (0)

using ngb::platform::GuestRateTimeline;

int main() {
    {
        // 30 s at 60, 20 s at 5, 10 s idle (loading), 10 s at 24: one sample a second, as the presenter feeds it.
        GuestRateTimeline g;
        std::uint64_t t = 1000, f = 0;
        g.sample(t, f);
        CHECK(g.rate_fps() == 0);
        auto run = [&](int secs, int per_s) {
            for (int i = 0; i < secs; ++i) {
                t += 1000;
                f += per_s;
                g.sample(t, f);
            }
        };
        run(30, 60);
        CHECK(std::fabs(g.rate_fps() - 60) < 1e-9);
        run(20, 5);
        CHECK(std::fabs(g.rate_fps() - 5) < 1e-9);
        run(10, 0);
        run(10, 24);
        CHECK(g.windows() == 6);
        CHECK(g.idle_windows() == 1);
        CHECK(g.bucket(0) == 2);   // the two 5 fps windows
        CHECK(g.bucket(2) == 1);   // 24 fps: 20..30
        CHECK(g.bucket(5) == 3);   // 60 fps
        CHECK(g.worst().size() == 6);
        CHECK(std::fabs(g.worst()[0].fps - 5) < 1e-9);
        CHECK(std::fabs(g.worst()[0].start_s - 31) < 1e-9);
        CHECK(std::fabs(g.worst()[2].fps - 24) < 1e-9);
        // mean over busy windows only: (1800 + 100 + 240) flips in 60 s
        CHECK(std::fabs(g.mean_fps() - 2140.0 / 60.0) < 1e-9);
        const std::string s = g.format();
        CHECK(s.find("GUEST_FPS windows=6 ") == 0);
        CHECK(s.find("b<10=2 ") != std::string::npos);
        CHECK(s.find("idle=1 ") != std::string::npos);
        CHECK(s.find("worst=t31:5.0,t41:5.0,t61:24.0") != std::string::npos);
    }
    {
        // The worst list keeps the kWorst lowest windows; a counter reset does not produce a huge delta.
        GuestRateTimeline g;
        std::uint64_t t = 0, f = 1000;
        g.sample(t, f);
        for (int w = 0; w < 10; ++w)
            for (int i = 0; i < 10; ++i) {
                t += 1000;
                f += 10 + w;
                g.sample(t, f);
            }
        CHECK(g.worst().size() == GuestRateTimeline::kWorst);
        CHECK(std::fabs(g.worst()[0].fps - 10) < 1e-9);
        CHECK(std::fabs(g.worst().back().fps - 15) < 1e-9);
        t += 1000;
        g.sample(t, 3);   // counter restarted
        CHECK(g.rate_fps() == 0);
        t += 1000;
        g.sample(t, 63);
        CHECK(std::fabs(g.rate_fps() - 60) < 1e-9);
        // non-increasing time is ignored
        g.sample(t, 100);
        CHECK(std::fabs(g.rate_fps() - 60) < 1e-9);
    }
    {
        GuestRateTimeline g;
        CHECK(g.format() == "GUEST_FPS windows=0 mean_fps=0.0 b<10=0 b<20=0 b<30=0 b<45=0 b<55=0 b>=55=0 idle=0 worst=none");
    }
    {
        ngb::platform::GuestRateTimeline g("GAME_SPEED");
        CHECK(g.format().find("GAME_SPEED windows=0 ") == 0);
    }
    std::printf("%s (%d failures)\n", fails ? "FAILED" : "guest_rate ok", fails);
    return fails ? 1 : 0;
}
