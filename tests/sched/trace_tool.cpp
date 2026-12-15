// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-sched-trace: run synthetic scenarios, and the replay checker for scheduler traces.
//   ngb-sched-trace run <scenario> [--backend asm|threads] [--seed N] [--poll N] [--clock sim|host] [-o out.csv]
//                                  [--json out.json]
//   ngb-sched-trace diff <a.csv> <b.csv> [--mode exact|order|switches]     exit 0 = same, 1 = diverge, 2 = error
//   ngb-sched-trace stats <a.csv>
//   ngb-sched-trace json <a.csv> <out.json>
// Traces hold thread ids, priorities, times and reasons only: no game data.
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "scenarios.hpp"

using namespace ngb::sched;

static int usage() {
    std::fprintf(stderr,
                 "usage: ngb-sched-trace run <scenario> [--backend asm|threads] [--seed N] [--poll N] [--clock sim|host]"
                 " [-o out.csv] [--json out.json]\n"
                 "       ngb-sched-trace diff <a.csv> <b.csv> [--mode exact|order|switches]\n"
                 "       ngb-sched-trace stats <a.csv>\n"
                 "       ngb-sched-trace json <a.csv> <out.json>\n"
                 "scenarios:");
    for (const auto& n : scenario_names()) std::fprintf(stderr, " %s", n.c_str());
    std::fprintf(stderr, "\n");
    return 2;
}

static bool read_file(const char* path, std::string* out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    *out = ss.str();
    return true;
}

static bool write_file(const char* path, const std::string& s) {
    std::ofstream f(path, std::ios::binary);
    f << s;
    return static_cast<bool>(f);
}

static bool load(const char* path, std::vector<TraceRecord>* v, std::string* text = nullptr) {
    std::string t, err;
    if (!read_file(path, &t)) { std::fprintf(stderr, "cannot read %s\n", path); return false; }
    if (!parse_csv(t, v, &err)) { std::fprintf(stderr, "%s: %s\n", path, err.c_str()); return false; }
    if (text) *text = t;
    return true;
}

static std::vector<std::pair<uint32_t, std::string>> names_from_csv(const std::string& text) {
    std::vector<std::pair<uint32_t, std::string>> out;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("# name,", 0) != 0) continue;
        const std::size_t c = line.find(',', 7);
        if (c == std::string::npos) continue;
        out.emplace_back(static_cast<uint32_t>(std::strtoul(line.substr(7, c - 7).c_str(), nullptr, 10)),
                         line.substr(c + 1));
    }
    return out;
}

static void print_stats(const std::vector<TraceRecord>& v) {
    const TraceStats s = trace_stats(v);
    std::printf("records %zu, switches %" PRIu64 " (", v.size(), s.switches);
    bool first = true;
    for (int i = 0; i < static_cast<int>(Reason::Count); ++i) {
        if (!s.switches_by_reason[i]) continue;
        std::printf("%s%s %" PRIu64, first ? "" : ", ", to_string(static_cast<Reason>(i)), s.switches_by_reason[i]);
        first = false;
    }
    std::printf("), timers %" PRIu64 ", dpcs %" PRIu64 ", isrs %" PRIu64 ", max ready latency %" PRId64
                " ns, max async latency %" PRId64 " ns\n",
                s.timers, s.dpcs, s.isrs, s.max_latency_ns, s.max_async_latency_ns);
}

int main(int argc, char** argv) {
    if (argc < 3) return usage();
    const std::string cmd = argv[1];
    if (cmd == "run") {
        Config cfg;
        cfg.trace = true;
        uint32_t seed = 1;
        const char* out = nullptr;
        const char* json = nullptr;
        for (int i = 3; i < argc; i += 2) {
            const std::string a = argv[i];
            const char* v = i + 1 < argc ? argv[i + 1] : nullptr;
            if (!v) return usage();
            if (a == "--backend") {
                if (!std::strcmp(v, "asm")) cfg.backend = BackendKind::Asm;
                else if (!std::strcmp(v, "threads")) cfg.backend = BackendKind::Threads;
                else return usage();
            } else if (a == "--seed") seed = static_cast<uint32_t>(std::strtoul(v, nullptr, 10));
            else if (a == "--poll") cfg.poll_interval = static_cast<int32_t>(std::strtol(v, nullptr, 10));
            else if (a == "--clock") cfg.clock = !std::strcmp(v, "host") ? ClockMode::Host : ClockMode::Simulated;
            else if (a == "-o") out = v;
            else if (a == "--json") json = v;
            else return usage();
        }
        if (!backend_available(cfg.backend)) {
            std::fprintf(stderr, "backend %s not available on this host\n", to_string(cfg.backend));
            return 2;
        }
        ScenarioResult r = run_scenario(argv[2], cfg, seed);
        if (r.run == RunResult::Error) { std::fprintf(stderr, "%s\n", r.note.c_str()); return usage(); }
        std::printf("%s backend=%s seed=%u result=%s ok=%d end=%" PRId64 " ns hash=%016" PRIx64 "\n", argv[2],
                    to_string(cfg.backend), seed, to_string(r.run), r.ok ? 1 : 0, r.end_ns, r.hash);
        std::vector<TraceRecord> v;
        parse_csv(r.csv, &v, nullptr);
        print_stats(v);
        if (out && !write_file(out, r.csv)) { std::fprintf(stderr, "cannot write %s\n", out); return 2; }
        if (json && !write_file(json, to_chrome_json(v, names_from_csv(r.csv), r.end_ns))) {
            std::fprintf(stderr, "cannot write %s\n", json);
            return 2;
        }
        return r.ok ? 0 : 1;
    }
    if (cmd == "diff") {
        if (argc < 4) return usage();
        CompareMode m = CompareMode::Exact;
        if (argc >= 6 && !std::strcmp(argv[4], "--mode") && !parse_compare_mode(argv[5], &m)) return usage();
        std::vector<TraceRecord> a, b;
        if (!load(argv[2], &a) || !load(argv[3], &b)) return 2;
        const CompareResult c = compare_traces(a, b, m);
        std::printf("%s\n", c.summary.c_str());
        if (!c.equal) {
            std::printf("  a: %s\n  b: %s\n", c.a_line.c_str(), c.b_line.c_str());
            return 1;
        }
        return 0;
    }
    if (cmd == "stats") {
        std::vector<TraceRecord> v;
        if (!load(argv[2], &v)) return 2;
        print_stats(v);
        std::printf("hash %016" PRIx64 "\n", trace_hash(v));
        return 0;
    }
    if (cmd == "json") {
        if (argc < 4) return usage();
        std::vector<TraceRecord> v;
        std::string text;
        if (!load(argv[2], &v, &text)) return 2;
        const int64_t end = v.empty() ? 0 : v.back().t_ns;
        if (!write_file(argv[3], to_chrome_json(v, names_from_csv(text), end))) return 2;
        return 0;
    }
    return usage();
}
