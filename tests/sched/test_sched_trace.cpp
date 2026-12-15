// SPDX-License-Identifier: GPL-3.0-or-later
// Trace recorder formats and the replay checker.
#define NGB_TEST_NAME "test_sched_trace"
#include "sched_test.hpp"

using namespace schedtest;

static std::vector<TraceRecord> sample() {
    ScenarioResult r = scenario_inversion(cfg(backends().front()), false, 30);
    std::vector<TraceRecord> v;
    parse_csv(r.csv, &v, nullptr);
    return v;
}

TEST(csv_round_trip) {
    TraceRecorder tr;
    tr.enable(true);
    tr.name_thread(1, "game,main");
    tr.add(5, TraceKind::Switch, 1, 0, 8, 0, Reason::None, 0);
    tr.add(10, TraceKind::Ready, 2, 1, 12, 8, Reason::PreemptSync, 0);
    tr.add(10, TraceKind::Switch, 2, 1, 12, 8, Reason::PreemptSync, 0);
    tr.add(20, TraceKind::Wake, 1, 0, 8, 0, Reason::None, static_cast<int64_t>(0x102));
    const std::string csv = to_csv(tr);
    CHECK(csv.find("# name,1,game_main\n") == 0);  // commas in names are replaced
    std::vector<TraceRecord> back;
    std::string err;
    CHECK(parse_csv(csv, &back, &err));
    CHECK(back == tr.records());
    CHECK(trace_hash(back) == trace_hash(tr.records()));
}

TEST(csv_parse_errors) {
    std::vector<TraceRecord> v;
    std::string err;
    CHECK(!parse_csv("", &v, &err));
    CHECK(!parse_csv("nope\n", &v, &err));
    CHECK(!parse_csv("seq,t_ns,kind,thread,other,prio,prio_other,reason,value\n0,1,bogus,1,0,8,0,-,0\n", &v, &err));
    CHECK(err.find("line 2") != std::string::npos);
    CHECK(!parse_csv("seq,t_ns,kind,thread,other,prio,prio_other,reason,value\n0,1,switch,1,0,8\n", &v, &err));
    CHECK(parse_csv("seq,t_ns,kind,thread,other,prio,prio_other,reason,value\r\n0,1,switch,1,0,8,0,quantum,5\r\n", &v, &err));
    CHECK(v.size() == 1 && v[0].reason == Reason::Quantum && v[0].value == 5);
}

TEST(compare_modes) {
    const std::vector<TraceRecord> a = sample();
    CHECK(a.size() > 10);
    CHECK(compare_traces(a, a, CompareMode::Exact).equal);

    std::vector<TraceRecord> shifted = a;
    for (auto& r : shifted) { r.t_ns += 1000; if (r.kind == TraceKind::Switch) r.value += 7; }
    const CompareResult ex = compare_traces(a, shifted, CompareMode::Exact);
    CHECK(!ex.equal && ex.first_diff == 0);
    CHECK(compare_traces(a, shifted, CompareMode::Order).equal);
    CHECK(compare_traces(a, shifted, CompareMode::Switches).equal);

    std::vector<TraceRecord> other = a;
    std::size_t k = 0;
    for (std::size_t i = 0; i < other.size(); ++i)
        if (other[i].kind == TraceKind::Switch && ++k == 3) { std::swap(other[i].thread, other[i].other); break; }
    const CompareResult sw = compare_traces(a, other, CompareMode::Switches);
    CHECK(!sw.equal);
    CHECK(sw.first_diff == 2);
    CHECK(sw.summary.find("diverge at record 2") != std::string::npos);

    std::vector<TraceRecord> shorter(a.begin(), a.end() - 1);
    const CompareResult sh = compare_traces(a, shorter, CompareMode::Exact);
    CHECK(!sh.equal && sh.b_line == "<end>");
}

TEST(chrome_json_shape) {
    ScenarioResult r = scenario_frame_loop(cfg(backends().front()), 10);
    std::vector<TraceRecord> v;
    CHECK(parse_csv(r.csv, &v, nullptr));
    TraceRecorder names;
    names.enable(true);
    names.name_thread(1, "game");
    names.name_thread(2, "render\"x");
    const std::string js = to_chrome_json(v, names.names(), r.end_ns);
    CHECK(js.rfind("{\"displayTimeUnit\":\"ns\",\"traceEvents\":[", 0) == 0);
    CHECK(js.find("\"name\":\"game\"") != std::string::npos);
    CHECK(js.find("render_x") != std::string::npos);  // quotes are sanitised
    CHECK(js.find("\"ph\":\"X\"") != std::string::npos);
    int depth = 0, min_depth = 0;
    for (char c : js) { depth += (c == '{' || c == '[') - (c == '}' || c == ']'); min_depth = std::min(min_depth, depth); }
    CHECK(depth == 0 && min_depth == 0);
}

TEST(stats_from_trace_match_scheduler_stats) {
    FOR_EACH_BACKEND(b) {
        ScenarioResult r = scenario_mixed(cfg(b), 5);
        std::vector<TraceRecord> v;
        CHECK(parse_csv(r.csv, &v, nullptr));
        const TraceStats ts = trace_stats(v);
        CHECK(ts.switches == r.stats.switches);
        CHECK(ts.max_latency_ns == r.stats.max_ready_latency_ns);
        CHECK(ts.timers == r.stats.timers_fired);
        for (int i = 0; i < static_cast<int>(Reason::Count); ++i)
            CHECK(ts.switches_by_reason[i] == r.stats.switches_by_reason[i]);
    }
}

TEST(trace_disabled_records_nothing) {
    Config c = cfg(backends().front());
    c.trace = false;
    ScenarioResult r = scenario_mixed(c, 2, 4, 20);
    CHECK(r.ok);
    CHECK(r.csv.empty());
}
