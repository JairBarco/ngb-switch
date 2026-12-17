// SPDX-License-Identifier: GPL-3.0-or-later
// Boot progress and stall watchdog of the game NRO (src/switch/boot/boot_progress.h): stage lines, tick rate limit,
// stall detection and re-logging, resume, terminal stages, append-mode log. Fake clock, temporary file, no game data.
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "boot_progress.h"

namespace {
int failures = 0;
#define CHECK(c) \
    do { \
        if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } \
    } while (0)

uint64_t g_now = 1000;
uint64_t fake_clock() { return g_now; }
int g_probes = 0;
std::string probe() {
    ++g_probes;
    return "scheduler: t1 waits on 1 object\nio reads=3\n";
}
std::string slurp(const std::string& p) {
    std::ifstream f(p);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}
size_t count(const std::string& s, const std::string& what) {
    size_t n = 0;
    for (size_t a = s.find(what); a != std::string::npos; a = s.find(what, a + 1)) ++n;
    return n;
}
}  // namespace

int main() {
    char tmpl[] = "/tmp/ngb_boot_progress_XXXXXX";
    CHECK(mkdtemp(tmpl) != nullptr);
    const std::string dir = tmpl;
    const std::string path = dir + "/boot-ui.log";
    {
        std::FILE* f = std::fopen(path.c_str(), "w");
        std::fputs("previous run\n", f);
        std::fclose(f);
    }
    boot_progress_test_reset(&fake_clock);
    // The first path cannot be written (no such folder): the fallback is used and the status says both.
    CHECK(boot_progress_open_log((dir + "/missing/boot-ui.log").c_str(), path.c_str()));
    CHECK(boot_progress_log_status().find("failed path=" + dir + "/missing/boot-ui.log errno=") == 0);
    CHECK(boot_progress_log_status().find("ok path=" + path) != std::string::npos);
    boot_progress_set_stall_probe(&probe);

    boot_progress_set(BootStage::Start, "v0.9.0-test");
    BootProgress p = boot_progress_get();
    CHECK(p.stage == BootStage::Start);
    CHECK(p.boot_start_ms == 1000 && p.stage_start_ms == 1000 && !p.stalled);
    CHECK(std::strcmp(p.detail, "v0.9.0-test") == 0);

    g_now = 1250;
    boot_progress_set(BootStage::Graphics, "opening the display");
    p = boot_progress_get();
    CHECK(p.stage == BootStage::Graphics && p.stage_start_ms == 1250);

    // Ticks: every one updates the detail and the progress time; the log gets at most one a second.
    for (int i = 0; i < 5; ++i) {
        g_now += 100;
        boot_progress_tick(("files opened " + std::to_string(i)).c_str());
    }
    p = boot_progress_get();
    CHECK(std::strcmp(p.detail, "files opened 4") == 0);
    CHECK(p.last_progress_ms == g_now && p.stage == BootStage::Graphics);
    CHECK(slurp(path).find("TICK") == std::string::npos);   // ticks wait for the watchdog thread
    boot_progress_flush_ticks();
    g_now += 1000;
    boot_progress_tick("files opened 5");
    boot_progress_log_line("NGB_HELLO AUDIO ok");   // writes the pending tick first
    p = boot_progress_get();
    CHECK(std::strcmp(p.last_lines[0], "TICK t=350 files opened 0") == 0);
    CHECK(std::strstr(p.last_lines[1], "files opened 5 (+4)") != nullptr);
    CHECK(std::strcmp(p.last_lines[2], "NGB_HELLO AUDIO ok") == 0);
    CHECK(slurp(dir + "/boot-stage.txt") == "Graphics t=250 opening the display\n");

    // Stall: nothing for 9.9 s is not a stall; 10 s is, logged once with the probe, again after 10 s more.
    const uint64_t quiet_from = g_now;
    g_now = quiet_from + 9900;
    boot_progress_watchdog_poll();
    CHECK(!boot_progress_get().stalled && g_probes == 0);
    g_now = quiet_from + 10000;
    CHECK(boot_progress_get().stalled);
    boot_progress_watchdog_poll();
    CHECK(g_probes == 1);
    g_now = quiet_from + 15000;
    boot_progress_watchdog_poll();
    CHECK(g_probes == 1);
    g_now = quiet_from + 20000;
    boot_progress_watchdog_poll();
    CHECK(g_probes == 2);

    // Progress ends the stall (RESUME line); the clock restarts.
    g_now = quiet_from + 21000;
    boot_progress_tick("guest threads 3");
    CHECK(!boot_progress_get().stalled);
    g_now += 9000;
    boot_progress_watchdog_poll();
    CHECK(g_probes == 2);

    // Terminal stages never stall.
    boot_progress_set(BootStage::Done, "renderer flips 300");
    g_now += 60000;
    boot_progress_watchdog_poll();
    CHECK(!boot_progress_get().stalled && g_probes == 2);
    CHECK(std::strcmp(boot_stage_name(BootStage::TitleFrame), "TitleFrame") == 0);
    boot_progress_stop();

    const std::string log = slurp(path);
    CHECK(log.rfind("previous run\n----\nLOG OK path=" + path + "\n", 0) == 0);   // append mode, separator, self-test
    CHECK(log.find("STAGE Start t=0 v0.9.0-test\n") != std::string::npos);
    CHECK(log.find("STAGE Graphics t=250 opening the display\n") != std::string::npos);
    CHECK(count(log, "TICK ") == 3);   // files 0, files 5 (+4 suppressed), guest threads 3
    CHECK(log.find("TICK t=350 files opened 0\n") != std::string::npos);
    CHECK(log.find("files opened 5 (+4)\n") != std::string::npos);
    CHECK(log.find("NGB_HELLO AUDIO ok\n") != std::string::npos);
    CHECK(log.find("STALL Graphics 10 s, last: files opened 5\n") != std::string::npos);
    CHECK(log.find("STALL Graphics 20 s, last: files opened 5\n") != std::string::npos);
    CHECK(count(log, "STALL ") == 2);
    CHECK(count(log, "  scheduler: t1 waits on 1 object\n  io reads=3\n") == 2);
    CHECK(log.find("RESUME Graphics after 21 s: guest threads 3\n") != std::string::npos);
    CHECK(log.find("STAGE Done ") != std::string::npos);
    CHECK(slurp(dir + "/boot-stage.txt").rfind("Done t=", 0) == 0);

    // fsync policy (rc4 boot time): routine lines are only closed (the data is in the file at once), urgent lines are
    // fsynced at once, and the watchdog's poll fsyncs what is waiting, in one batch per file.
    {
        const std::string p2 = dir + "/b2/boot-ui.log";
        CHECK(mkdir((dir + "/b2").c_str(), 0777) == 0);
        boot_progress_test_reset(&fake_clock);
        CHECK(boot_progress_open_log(p2.c_str()));
        uint64_t a0 = 0, s0 = 0, a1 = 0, s1 = 0;
        boot_progress_sync_stats(&a0, &s0);
        for (int i = 0; i < 20; ++i) boot_progress_log_line("DISPLAY_OK backend=test");
        boot_progress_set(BootStage::Graphics, "opening the display");
        boot_progress_sync_stats(&a1, &s1);
        CHECK(a1 - a0 == 22);   // 20 lines, the STAGE line and the boot-stage.txt rewrite
        CHECK(s1 == s0);        // none fsynced yet
        CHECK(count(slurp(p2), "DISPLAY_OK backend=test\n") == 20);   // but all are in the file
        CHECK(slurp(dir + "/b2/boot-stage.txt").rfind("Graphics t=", 0) == 0);
        boot_progress_watchdog_poll();
        boot_progress_sync_stats(&a1, &s1);
        CHECK(s1 == s0 + 2);    // one batch for the log, one for the stage file
        boot_progress_watchdog_poll();
        boot_progress_sync_stats(&a1, &s1);
        CHECK(s1 == s0 + 2);    // nothing pending: no more fsync
        boot_progress_log_line("FAIL display-open");
        boot_progress_sync_stats(&a1, &s1);
        CHECK(s1 == s0 + 3);    // urgent: at once
        boot_progress_log_line("RELAUNCH count=1");
        boot_progress_sync_stats(&a1, &s1);
        CHECK(s1 == s0 + 4);
        boot_progress_log_line("SAVE_PATHS failed=0");
        boot_progress_stop();   // the end of the run syncs the tail
        boot_progress_sync_stats(&a1, &s1);
        CHECK(s1 == s0 + 5);
        CHECK(count(slurp(p2), "\n") == 1 + 1 + 20 + 1 + 1 + 1 + 1);   // separator, LOG OK, lines, STAGE, FAIL, RELAUNCH, SAVE_PATHS
        std::remove(p2.c_str());
        std::remove((dir + "/b2/boot-stage.txt").c_str());
        rmdir((dir + "/b2").c_str());
    }

    // Background stages (BOOT_TIME.md section 11): display, renderer and audio come up while the guest boots, so they may
    // set Graphics and Audio only while the boot is before the kernel; once the guest is further on the text is a tick
    // and the stage never goes back (the first-draw detection reads Kernel and GuestStart).
    {
        boot_progress_test_reset(&fake_clock);
        boot_progress_set(BootStage::Files, "checking the game files");
        boot_progress_set_background(BootStage::Graphics, "opening the display");
        CHECK(boot_progress_get().stage == BootStage::Graphics);
        boot_progress_set(BootStage::Kernel, "kernel services");           // the guest thread got ahead
        boot_progress_set_background(BootStage::Audio, "starting audio");
        CHECK(boot_progress_get().stage == BootStage::Kernel);              // not moved back
        CHECK(std::strcmp(boot_progress_get().detail, "starting audio") == 0);   // but reported
        boot_progress_set(BootStage::GuestStart, "entry thread started");
        boot_progress_set_background(BootStage::Graphics, "late display");
        CHECK(boot_progress_get().stage == BootStage::GuestStart);
    }

    // The real watchdog thread starts and stops cleanly.
    boot_progress_test_reset(nullptr);
    boot_progress_start_watchdog();
    boot_progress_start_watchdog();
    boot_progress_set(BootStage::Kernel, "kernel services");
    boot_progress_stop();

    std::remove(path.c_str());
    std::remove((dir + "/boot-stage.txt").c_str());
    rmdir(dir.c_str());
    if (failures) return 1;
    std::printf("test_boot_progress: ok\n");
    return 0;
}
