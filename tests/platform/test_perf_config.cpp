// SPDX-License-Identifier: GPL-3.0-or-later
// Official performance configuration and CPU boost mode: candidate selection per mode, fallback on refusal, boost policy.
#define NGB_TEST_NAME "platform_perf_config"
#include "check.hpp"

#include <string>
#include <vector>

#include "../../src/platform/perf_config.hpp"

using namespace ngb::platform;

namespace {
struct FakePerf : IPerfBackend {
    std::vector<uint32_t> refuse;   // ids apm refuses
    uint32_t boost_rc = 0;
    struct Set { int mode; uint32_t id; };
    std::vector<Set> sets;
    std::vector<CpuBoost> boosts;
    uint32_t set_config(int mode, uint32_t id) override {
        sets.push_back({mode, id});
        for (uint32_t r : refuse)
            if (r == id) return 0x2C0u;   // some module/description
        return 0;
    }
    uint32_t set_cpu_boost(CpuBoost b) override { boosts.push_back(b); return boost_rc; }
};
}  // namespace

TEST(candidates_are_official_and_best_first) {
    const PerfCandidates h = official_perf_candidates(OpMode::Handheld);
    const PerfCandidates d = official_perf_candidates(OpMode::Docked);
    CHECK(h.count == 4 && h.ids[0] == 0x92220007u && h.ids[h.count - 1] == 0x00020003u);
    CHECK(d.count == 2 && d.ids[0] == 0x00010001u && d.ids[1] == 0x00010000u);
    for (const PerfCandidates& c : {h, d}) {
        uint32_t prev_gpu = 0xFFFFFFFFu;
        for (int i = 0; i < c.count; ++i) {
            const PerfConfigInfo* e = perf_config_info(c.ids[i]);
            CHECK(e != nullptr);
            if (!e) continue;
            CHECK(e->cpu_khz == 1020000u);                                  // never a boost row, never SDEV-only
            CHECK(c.ids[i] != 0x00010002u && c.ids[i] != 0x00020002u);
            CHECK(e->gpu_khz <= prev_gpu);                                 // best GPU first
            prev_gpu = e->gpu_khz;
        }
    }
    const PerfConfigInfo* top = perf_config_info(0x92220007u);
    CHECK(top && top->gpu_khz == 460800u && top->emc_khz == 1600000u);
    const PerfConfigInfo* dock = perf_config_info(0x00010001u);
    CHECK(dock && dock->gpu_khz == 768000u && dock->emc_khz == 1600000u);
    CHECK(apm_perf_mode(OpMode::Handheld) == 0 && apm_perf_mode(OpMode::Docked) == 1);
}

TEST(config_text) {
    CHECK(perf_config_text(0x92220007u) == "0x92220007(cpu=1020 gpu=460.8 emc=1600)");
    CHECK(perf_config_text(0x00020003u) == "0x00020003(cpu=1020 gpu=307.2 emc=1331.2)");
    CHECK(perf_config_text(0x12345678u) == "0x12345678(unknown)");
    CHECK(perf_rc_text(0) == "0x0(m0,d0)");
    CHECK(perf_rc_text(0x2C0u) == "0x2C0(m192,d1)");
}

TEST(apply_takes_first_accepted_and_logs_each_try) {
    FakePerf be;
    std::vector<std::string> lines;
    PerfController pc(be, [&](const std::string& s) { lines.push_back(s); });
    CHECK(pc.apply_official(OpMode::Handheld, "boot") == 0x92220007u);
    CHECK(be.sets.size() == 1 && be.sets[0].mode == 0);
    CHECK(lines.size() == 1 && lines[0].find("PERF_CONFIG why=boot mode=handheld") == 0 && lines[0].find("ok=1") != std::string::npos);
    CHECK(pc.official_cpu_khz() == 1020000u);

    be.refuse = {0x00010001u};
    lines.clear();
    CHECK(pc.apply_official(OpMode::Docked, "mode-change") == 0x00010000u);
    CHECK(be.sets.back().mode == 1);
    CHECK(lines.size() == 2 && lines[0].find("ok=0") != std::string::npos && lines[1].find("try=2/2") != std::string::npos);

    be.refuse = {0x92220007u, 0x92220008u, 0x00020004u, 0x00020003u};
    CHECK(pc.apply_official(OpMode::Handheld, "mode-change") == 0 && pc.config() == 0 && pc.official_cpu_khz() == 0);
}

TEST(boost_policy) {
    BoostInputs in;
    in.booting = true;
    const char* why = "";
    CHECK(wanted_cpu_boost(in, &why) == CpuBoost::FastLoad && std::string(why) == "boot");
    BoostInputs oc = in;
    oc.user_overclock = true;   // the user's overclock wins
    CHECK(wanted_cpu_boost(oc, &why) == CpuBoost::Normal && std::string(why) == "user-overclock");
    BoostInputs menu = in;
    menu.menu_open = true;
    CHECK(wanted_cpu_boost(menu) == CpuBoost::Normal);
    BoostInputs failed = in;
    failed.failed = true;
    CHECK(wanted_cpu_boost(failed) == CpuBoost::Normal);
    BoostInputs faster = in;
    faster.official_cpu_khz = 1785000u;
    CHECK(wanted_cpu_boost(faster) == CpuBoost::Normal);
    BoostInputs play;   // gameplay
    CHECK(wanted_cpu_boost(play, &why) == CpuBoost::Normal && std::string(why) == "gameplay");
    play.ingame_load = true;   // in-game loads only with the opt-in flag
    CHECK(wanted_cpu_boost(play) == CpuBoost::Normal);
    play.allow_ingame = true;
    CHECK(wanted_cpu_boost(play, &why) == CpuBoost::FastLoad && std::string(why) == "ingame-load");
}

TEST(boost_calls_only_on_change) {
    FakePerf be;
    std::vector<std::string> lines;
    PerfController pc(be, [&](const std::string& s) { lines.push_back(s); });
    BoostInputs in;
    pc.update_boost(in);   // Normal from the start: nothing to do
    CHECK(be.boosts.empty());
    in.booting = true;
    pc.update_boost(in);
    pc.update_boost(in);
    CHECK(be.boosts.size() == 1 && be.boosts[0] == CpuBoost::FastLoad && pc.boost() == CpuBoost::FastLoad);
    CHECK(lines.size() == 1 && lines[0].find("PERF_BOOST api=appletSetCpuBoostMode mode=fastload reason=boot rc=0x0") == 0);
    in.booting = false;   // first game frame
    pc.update_boost(in);
    CHECK(be.boosts.size() == 2 && be.boosts[1] == CpuBoost::Normal && pc.boost() == CpuBoost::Normal);

    FakePerf refused;
    refused.boost_rc = 0x2C0u;
    PerfController pr(refused, nullptr);
    BoostInputs b;
    b.booting = true;
    pr.update_boost(b);
    pr.update_boost(b);   // refused once: not retried every frame
    CHECK(refused.boosts.size() == 1 && pr.boost() == CpuBoost::Normal && pr.wanted() == CpuBoost::FastLoad);
}

TEST(rc11_dock_cycles_ask_for_the_mode_each_time_and_recover_from_a_refusal) {
    FakePerf be;
    PerfController pc(be, nullptr);
    pc.apply_official(OpMode::Handheld, "boot");
    const uint32_t hh = pc.config();
    for (int i = 0; i < 3; ++i) {
        CHECK(pc.apply_official(OpMode::Docked, "mode-change") != 0 && be.sets.back().mode == 1);
        const uint32_t dk = pc.config();
        CHECK(pc.apply_official(OpMode::Handheld, "mode-change") == hh && be.sets.back().mode == 0);
        CHECK(pc.config() != dk);
    }
    // Everything refused for one change (apm busy): the config reads 0, and the next change or focus return recovers.
    be.refuse = {0x00010001u, 0x00010000u, 0x00020004u, 0x00020003u, 0x92220007u, 0x92220008u};
    CHECK(pc.apply_official(OpMode::Docked, "mode-change") == 0 && pc.config() == 0 && pc.official_cpu_khz() == 0);
    be.refuse.clear();
    CHECK(pc.apply_official(OpMode::Docked, "focus-regain") != 0 && pc.official_cpu_khz() > 0);
}

TEST(rc11_focus_regain_after_sleep_edges_once_even_if_the_pause_was_one_poll) {
    FocusRegain f;
    CHECK(!f.update(true));
    CHECK(!f.update(false) && f.update(true) && !f.update(true));   // out for a single poll still gives the edge
}

TEST(spl_hardware_names) {
    CHECK(std::string(spl_hardware_name(0)) == "Icosa" && std::string(spl_soc_name(0)) == "erista");
    CHECK(std::string(spl_hardware_name(1)) == "Copper" && std::string(spl_soc_name(1)) == "erista");
    CHECK(std::string(spl_hardware_name(2)) == "Hoag" && std::string(spl_soc_name(2)) == "mariko");
    CHECK(std::string(spl_hardware_name(5)) == "Aula" && std::string(spl_soc_name(5)) == "mariko");
    CHECK(std::string(spl_hardware_name(9)) == "unknown" && std::string(spl_soc_name(9)) == "unknown");
}

TEST(focus_regain_fires_once_per_return_to_focus) {
    FocusRegain f;
    CHECK(!f.update(true) && !f.update(true));   // a title starts in focus: no edge
    CHECK(!f.update(false) && !f.update(false)); // HOME, library applet or sleep
    CHECK(f.update(true));                       // back
    CHECK(!f.update(true));
    CHECK(!f.update(false));
    CHECK(f.update(true));                       // and again after the next trip
}
