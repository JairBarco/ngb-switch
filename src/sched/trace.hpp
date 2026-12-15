// SPDX-License-Identifier: GPL-3.0-or-later
// Scheduler trace: a guest-thread timeline (no game data: thread ids, priorities, times, reasons), written as CSV (the
// replayable form) or Chrome trace-event JSON (open in https://ui.perfetto.dev or chrome://tracing), and a replay
// checker that compares two traces and reports the first divergence.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ngb::sched {

enum class TraceKind : uint8_t {
    Create,   // thread created           thread, prio
    Switch,   // CPU moves to `thread`    thread=to, other=from (0 = idle), prio=to, prio_other=from, reason, value=latency ns
    Ready,    // thread made ready        thread, other=readier (0 = DPC/timer/ISR), reason(sync/async), prio
    Block,    // thread starts a wait     thread, value=object count (0 = delay), reason
    Wake,     // wait completed           thread, value=status
    Timer,    // timer object fired       thread=0, other=timer handle, value=lateness ns
    Dpc,      // DPC ran                  value=DPC sequence number
    Isr,      // ISR ran                  value=vector
    Prio,     // priority changed         thread, prio=new, prio_other=old, reason
    Exit,     // thread terminated        thread, value=exit status
    Suspend,  //                          thread, value=new suspend count
    Resume,   //                          thread, value=new suspend count
    Apc,      // APC delivered            thread, value=user(1)/kernel(0)
    Count
};

enum class Reason : uint8_t {
    None,
    Block,         // running thread entered a wait
    Yield,         // NtYieldExecution / zero delay
    PreemptSync,   // a guest kernel call readied a higher-priority thread: switched inside that call
    PreemptAsync,  // a timer, DPC or interrupt readied a higher-priority thread: switched at the next checkpoint
    Quantum,       // equal-priority time slice ended
    Starve,        // starvation rule: a long-ready thread got one quantum
    Exit,          // running thread terminated
    Suspend,       // running thread suspended itself
    Stop,          // the run ended (time limit / stop request)
    Boost,         // priority boost (wait increment) or its decay
    Set,           // explicit priority change
    Count
};

const char* to_string(TraceKind k);
const char* to_string(Reason r);
bool parse_kind(const std::string& s, TraceKind* out);
bool parse_reason(const std::string& s, Reason* out);

struct TraceRecord {
    uint64_t seq = 0;
    int64_t t_ns = 0;
    TraceKind kind = TraceKind::Create;
    uint32_t thread = 0;
    uint32_t other = 0;
    int8_t prio = 0;
    int8_t prio_other = 0;
    Reason reason = Reason::None;
    int64_t value = 0;
    bool operator==(const TraceRecord& o) const;
};

class TraceRecorder {
public:
    void enable(bool on) { enabled_ = on; }
    bool enabled() const { return enabled_; }
    void clear() { recs_.clear(); names_.clear(); }
    void add(int64_t t, TraceKind k, uint32_t thread, uint32_t other, int prio, int prio_other, Reason r, int64_t value);
    void name_thread(uint32_t id, const std::string& name);
    const std::vector<TraceRecord>& records() const { return recs_; }
    const std::vector<std::pair<uint32_t, std::string>>& names() const { return names_; }

private:
    bool enabled_ = false;
    std::vector<TraceRecord> recs_;
    std::vector<std::pair<uint32_t, std::string>> names_;
};

// CSV: header line, then one line per record:  seq,t_ns,kind,thread,other,prio,prio_other,reason,value
// Thread names, if any, are "# name,<id>,<name>" comment lines before the header.
std::string to_csv(const TraceRecorder& tr);
std::string to_csv(const std::vector<TraceRecord>& recs);
bool parse_csv(const std::string& text, std::vector<TraceRecord>* out, std::string* err);
// Chrome trace-event JSON: one track per guest thread, a complete event ("X") per running interval, instants for
// ready/wake/timer/DPC/ISR. `end_ns` closes the last running interval.
std::string to_chrome_json(const std::vector<TraceRecord>& recs,
                           const std::vector<std::pair<uint32_t, std::string>>& names, int64_t end_ns);

uint64_t trace_hash(const std::vector<TraceRecord>& recs);  // FNV-1a over the CSV form

enum class CompareMode {
    Exact,     // every field
    Order,     // ignore times and latencies (kind, threads, priorities, reasons, values except time-derived ones)
    Switches,  // only the sequence of Switch records (from, to)
};
const char* to_string(CompareMode m);
bool parse_compare_mode(const std::string& s, CompareMode* out);

struct CompareResult {
    bool equal = true;
    std::size_t compared = 0;      // records compared (after filtering)
    std::size_t first_diff = 0;    // index in the filtered sequences
    std::string a_line, b_line;    // the differing records (CSV), or "<end>"
    std::string summary;           // one line for humans
};
CompareResult compare_traces(const std::vector<TraceRecord>& a, const std::vector<TraceRecord>& b, CompareMode m);

// Aggregate numbers from a trace (used by the stats CLI and tests).
struct TraceStats {
    uint64_t switches = 0;
    uint64_t switches_by_reason[static_cast<int>(Reason::Count)] = {};
    int64_t max_latency_ns = 0;            // largest ready->running latency on a Switch record
    int64_t max_async_latency_ns = 0;      // same, for PreemptAsync switches
    uint64_t timers = 0, dpcs = 0, isrs = 0;
};
TraceStats trace_stats(const std::vector<TraceRecord>& recs);

std::string record_to_csv_line(const TraceRecord& r);

}  // namespace ngb::sched
