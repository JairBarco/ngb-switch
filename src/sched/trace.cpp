// SPDX-License-Identifier: GPL-3.0-or-later
#include "trace.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <map>

namespace ngb::sched {

static const char* const kKindNames[] = {"create", "switch", "ready", "block", "wake", "timer", "dpc",
                                         "isr",    "prio",   "exit",  "suspend", "resume", "apc"};
static const char* const kReasonNames[] = {"-",       "block", "yield",   "preempt_sync", "preempt_async", "quantum",
                                           "starve",  "exit",  "suspend", "stop",         "boost",         "set"};
static_assert(sizeof(kKindNames) / sizeof(kKindNames[0]) == static_cast<int>(TraceKind::Count), "kind names");
static_assert(sizeof(kReasonNames) / sizeof(kReasonNames[0]) == static_cast<int>(Reason::Count), "reason names");

const char* to_string(TraceKind k) { return kKindNames[static_cast<int>(k)]; }
const char* to_string(Reason r) { return kReasonNames[static_cast<int>(r)]; }

bool parse_kind(const std::string& s, TraceKind* out) {
    for (int i = 0; i < static_cast<int>(TraceKind::Count); ++i)
        if (s == kKindNames[i]) { *out = static_cast<TraceKind>(i); return true; }
    return false;
}
bool parse_reason(const std::string& s, Reason* out) {
    for (int i = 0; i < static_cast<int>(Reason::Count); ++i)
        if (s == kReasonNames[i]) { *out = static_cast<Reason>(i); return true; }
    return false;
}

bool TraceRecord::operator==(const TraceRecord& o) const {
    return seq == o.seq && t_ns == o.t_ns && kind == o.kind && thread == o.thread && other == o.other &&
           prio == o.prio && prio_other == o.prio_other && reason == o.reason && value == o.value;
}

void TraceRecorder::add(int64_t t, TraceKind k, uint32_t thread, uint32_t other, int prio, int prio_other, Reason r,
                        int64_t value) {
    if (!enabled_) return;
    TraceRecord rec;
    rec.seq = recs_.size();
    rec.t_ns = t;
    rec.kind = k;
    rec.thread = thread;
    rec.other = other;
    rec.prio = static_cast<int8_t>(prio);
    rec.prio_other = static_cast<int8_t>(prio_other);
    rec.reason = r;
    rec.value = value;
    recs_.push_back(rec);
}

void TraceRecorder::name_thread(uint32_t id, const std::string& name) {
    if (!enabled_) return;
    names_.emplace_back(id, name);
}

std::string record_to_csv_line(const TraceRecord& r) {
    char buf[160];
    std::snprintf(buf, sizeof buf, "%" PRIu64 ",%" PRId64 ",%s,%u,%u,%d,%d,%s,%" PRId64, r.seq, r.t_ns,
                  to_string(r.kind), r.thread, r.other, r.prio, r.prio_other, to_string(r.reason), r.value);
    return buf;
}

static const char* const kHeader = "seq,t_ns,kind,thread,other,prio,prio_other,reason,value";

std::string to_csv(const std::vector<TraceRecord>& recs) {
    std::string out = kHeader;
    out += '\n';
    for (const auto& r : recs) { out += record_to_csv_line(r); out += '\n'; }
    return out;
}

std::string to_csv(const TraceRecorder& tr) {
    std::string out;
    for (const auto& n : tr.names()) {
        out += "# name," + std::to_string(n.first) + ",";
        for (char c : n.second) out += (c == ',' || c == '\n') ? '_' : c;
        out += '\n';
    }
    return out + to_csv(tr.records());
}

static bool split_fields(const std::string& line, std::vector<std::string>* f) {
    f->clear();
    std::size_t start = 0;
    for (;;) {
        const std::size_t c = line.find(',', start);
        f->push_back(line.substr(start, c == std::string::npos ? std::string::npos : c - start));
        if (c == std::string::npos) break;
        start = c + 1;
    }
    return true;
}

static bool to_i64(const std::string& s, int64_t* v) {
    if (s.empty()) return false;
    char* end = nullptr;
    const long long x = std::strtoll(s.c_str(), &end, 10);
    if (*end != '\0') return false;
    *v = x;
    return true;
}

bool parse_csv(const std::string& text, std::vector<TraceRecord>* out, std::string* err) {
    out->clear();
    std::size_t pos = 0;
    std::size_t lineno = 0;
    bool header = false;
    std::vector<std::string> f;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        std::string line = text.substr(pos, nl - pos);
        pos = nl + 1;
        ++lineno;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (!header) {
            if (line != kHeader) { if (err) *err = "line 1: unexpected header"; return false; }
            header = true;
            continue;
        }
        split_fields(line, &f);
        TraceRecord r;
        int64_t v[7];
        if (f.size() != 9 || !to_i64(f[0], &v[0]) || !to_i64(f[1], &v[1]) || !parse_kind(f[2], &r.kind) ||
            !to_i64(f[3], &v[2]) || !to_i64(f[4], &v[3]) || !to_i64(f[5], &v[4]) || !to_i64(f[6], &v[5]) ||
            !parse_reason(f[7], &r.reason) || !to_i64(f[8], &v[6])) {
            if (err) *err = "line " + std::to_string(lineno) + ": malformed record";
            return false;
        }
        r.seq = static_cast<uint64_t>(v[0]);
        r.t_ns = v[1];
        r.thread = static_cast<uint32_t>(v[2]);
        r.other = static_cast<uint32_t>(v[3]);
        r.prio = static_cast<int8_t>(v[4]);
        r.prio_other = static_cast<int8_t>(v[5]);
        r.value = v[6];
        out->push_back(r);
    }
    if (!header) { if (err) *err = "empty trace (no header)"; return false; }
    return true;
}

std::string to_chrome_json(const std::vector<TraceRecord>& recs,
                           const std::vector<std::pair<uint32_t, std::string>>& names, int64_t end_ns) {
    std::string out = "{\"displayTimeUnit\":\"ns\",\"traceEvents\":[\n";
    bool first = true;
    auto emit = [&](const std::string& ev) {
        if (!first) out += ",\n";
        first = false;
        out += ev;
    };
    char buf[256];
    std::snprintf(buf, sizeof buf, "{\"ph\":\"M\",\"pid\":1,\"tid\":0,\"name\":\"thread_name\",\"args\":{\"name\":\"idle\"}}");
    emit(buf);
    for (const auto& n : names) {
        std::string clean;
        for (char c : n.second) clean += (c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20) ? '_' : c;
        std::snprintf(buf, sizeof buf, "{\"ph\":\"M\",\"pid\":1,\"tid\":%u,\"name\":\"thread_name\",\"args\":{\"name\":\"%s\"}}",
                      n.first, clean.c_str());
        emit(buf);
    }
    uint32_t running = 0;
    int64_t since = 0;
    int run_prio = 0;
    auto close_run = [&](int64_t t) {
        if (running == 0 || t < since) return;
        std::snprintf(buf, sizeof buf,
                      "{\"ph\":\"X\",\"pid\":1,\"tid\":%u,\"name\":\"run p%d\",\"ts\":%.3f,\"dur\":%.3f}", running,
                      run_prio, since / 1000.0, (t - since) / 1000.0);
        emit(buf);
    };
    for (const auto& r : recs) {
        if (r.kind == TraceKind::Switch) {
            close_run(r.t_ns);
            running = r.thread;
            since = r.t_ns;
            run_prio = r.prio;
            continue;
        }
        if (r.kind == TraceKind::Exit && r.thread == running) { close_run(r.t_ns); running = 0; }
        std::snprintf(buf, sizeof buf,
                      "{\"ph\":\"i\",\"s\":\"t\",\"pid\":1,\"tid\":%u,\"name\":\"%s\",\"ts\":%.3f,"
                      "\"args\":{\"other\":%u,\"prio\":%d,\"reason\":\"%s\",\"value\":%" PRId64 "}}",
                      r.thread, to_string(r.kind), r.t_ns / 1000.0, r.other, r.prio, to_string(r.reason), r.value);
        emit(buf);
    }
    close_run(end_ns);
    out += "\n]}\n";
    return out;
}

uint64_t trace_hash(const std::vector<TraceRecord>& recs) {
    uint64_t h = 1469598103934665603ull;
    for (const auto& r : recs) {
        const std::string l = record_to_csv_line(r);
        for (unsigned char c : l) { h ^= c; h *= 1099511628211ull; }
        h ^= '\n';
        h *= 1099511628211ull;
    }
    return h;
}

const char* to_string(CompareMode m) {
    switch (m) {
        case CompareMode::Exact: return "exact";
        case CompareMode::Order: return "order";
        case CompareMode::Switches: return "switches";
    }
    return "?";
}
bool parse_compare_mode(const std::string& s, CompareMode* out) {
    for (CompareMode m : {CompareMode::Exact, CompareMode::Order, CompareMode::Switches})
        if (s == to_string(m)) { *out = m; return true; }
    return false;
}

static bool time_valued(TraceKind k) { return k == TraceKind::Switch || k == TraceKind::Timer; }

static bool same(const TraceRecord& a, const TraceRecord& b, CompareMode m) {
    switch (m) {
        case CompareMode::Exact: return a == b;
        case CompareMode::Order:
            return a.kind == b.kind && a.thread == b.thread && a.other == b.other && a.prio == b.prio &&
                   a.prio_other == b.prio_other && a.reason == b.reason && (time_valued(a.kind) || a.value == b.value);
        case CompareMode::Switches: return a.thread == b.thread && a.other == b.other;
    }
    return false;
}

CompareResult compare_traces(const std::vector<TraceRecord>& a, const std::vector<TraceRecord>& b, CompareMode m) {
    std::vector<const TraceRecord*> fa, fb;
    for (const auto& r : a) if (m != CompareMode::Switches || r.kind == TraceKind::Switch) fa.push_back(&r);
    for (const auto& r : b) if (m != CompareMode::Switches || r.kind == TraceKind::Switch) fb.push_back(&r);
    CompareResult res;
    const std::size_t n = std::min(fa.size(), fb.size());
    std::size_t i = 0;
    while (i < n && same(*fa[i], *fb[i], m)) ++i;
    res.compared = i;
    if (i == n && fa.size() == fb.size()) {
        res.summary = "traces match (" + std::to_string(n) + " records, mode " + to_string(m) + ")";
        return res;
    }
    res.equal = false;
    res.first_diff = i;
    res.a_line = i < fa.size() ? record_to_csv_line(*fa[i]) : "<end>";
    res.b_line = i < fb.size() ? record_to_csv_line(*fb[i]) : "<end>";
    res.summary = "traces diverge at record " + std::to_string(i) + " (mode " + to_string(m) + "; a has " +
                  std::to_string(fa.size()) + ", b has " + std::to_string(fb.size()) + ")";
    return res;
}

TraceStats trace_stats(const std::vector<TraceRecord>& recs) {
    TraceStats s;
    for (const auto& r : recs) {
        switch (r.kind) {
            case TraceKind::Switch:
                ++s.switches;
                ++s.switches_by_reason[static_cast<int>(r.reason)];
                s.max_latency_ns = std::max(s.max_latency_ns, r.value);
                if (r.reason == Reason::PreemptAsync) s.max_async_latency_ns = std::max(s.max_async_latency_ns, r.value);
                break;
            case TraceKind::Timer: ++s.timers; break;
            case TraceKind::Dpc: ++s.dpcs; break;
            case TraceKind::Isr: ++s.isrs; break;
            default: break;
        }
    }
    return s;
}

}  // namespace ngb::sched
