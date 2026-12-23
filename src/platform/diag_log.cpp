// SPDX-License-Identifier: GPL-3.0-or-later
#include "diag_log.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ngb::platform {

constexpr double FrameHistogram::kEdges[];

void FrameHistogram::add(double ms) {
    if (!(ms >= 0)) ms = 0;   // NaN and negatives count as the fastest bucket
    int i = 0;
    while (i < kBuckets - 1 && ms >= kEdges[i]) ++i;
    ++b_[i];
    ++n_;
    sum_ += ms;
    if (ms > max_) max_ = ms;
}

double FrameHistogram::percentile(double p) const {
    if (!n_) return 0.0;
    const double rank = std::min(std::max(p, 0.0), 100.0) / 100.0 * static_cast<double>(n_);
    uint64_t cum = 0;
    for (int i = 0; i < kBuckets; ++i) {
        if (!b_[i]) continue;
        if (static_cast<double>(cum + b_[i]) >= rank) {
            const double lo = i == 0 ? 0.0 : kEdges[i - 1];
            double hi = i == kBuckets - 1 ? std::max(max_, lo) : kEdges[i];
            if (hi > max_) hi = std::max(max_, lo);   // never report more than the slowest frame seen
            const double f = (rank - static_cast<double>(cum)) / static_cast<double>(b_[i]);
            return lo + (hi - lo) * std::min(std::max(f, 0.0), 1.0);
        }
        cum += b_[i];
    }
    return max_;
}

std::string FrameHistogram::format() const {
    char b[320];
    std::snprintf(b, sizeof b,
                  "n=%llu mean=%.2f p95=%.2f p99=%.2f max=%.2f b<16.7=%llu b<20=%llu b<25=%llu b<33.3=%llu b<40=%llu "
                  "b<50=%llu b>=50=%llu",
                  (unsigned long long)n_, mean(), percentile(95), percentile(99), max_, (unsigned long long)b_[0],
                  (unsigned long long)b_[1], (unsigned long long)b_[2], (unsigned long long)b_[3],
                  (unsigned long long)b_[4], (unsigned long long)b_[5], (unsigned long long)b_[6]);
    return b;
}

void FrameStatsTable::add(const char* preset, bool docked, double ms) {
    if (!preset) preset = "?";
    if (last_ < e_.size() && e_[last_].docked == docked && e_[last_].preset == preset) {
        e_[last_].h.add(ms);
        return;
    }
    for (size_t i = 0; i < e_.size(); ++i)
        if (e_[i].docked == docked && e_[i].preset == preset) {
            last_ = i;
            e_[i].h.add(ms);
            return;
        }
    if (e_.size() >= 32) return;   // bounded: a handful of presets x 2 modes in practice
    e_.push_back({preset, docked, {}});
    last_ = e_.size() - 1;
    e_.back().h.add(ms);
}

const FrameHistogram* FrameStatsTable::find(const char* preset, bool docked) const {
    for (const Entry& e : e_)
        if (e.docked == docked && e.preset == preset) return &e.h;
    return nullptr;
}

std::string FrameStatsTable::format() const {
    std::string out;
    for (const Entry& e : e_)
        out += "FRAMES preset=" + e.preset + " mode=" + (e.docked ? "docked" : "handheld") + " " + e.h.format() + "\n";
    return out;
}

std::string format_crash_line(std::string_view reason, std::string_view pc_kind, uint64_t pc, double seconds) {
    std::string r;
    for (char c : reason) r += (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) ? '?' : c;
    char b[128];
    if (pc_kind.empty()) std::snprintf(b, sizeof b, " at unknown pc after %.1fs", seconds);
    else std::snprintf(b, sizeof b, " at %.*s 0x%llx after %.1fs", static_cast<int>(pc_kind.size()), pc_kind.data(),
                       (unsigned long long)pc, seconds);
    return "CRASH " + r + b;
}

std::string format_hit_rate(uint64_t hits, uint64_t misses) {
    const uint64_t n = hits + misses;
    char b[96];
    std::snprintf(b, sizeof b, "hits=%llu misses=%llu hit_rate=%.3f", (unsigned long long)hits, (unsigned long long)misses,
                  n ? static_cast<double>(hits) / static_cast<double>(n) : 0.0);
    return b;
}

std::string format_pipeline_counters(const PipelineCounters& c) {
    if (!c.valid) return "PIPELINES unavailable (CPU renderer or no specialised pipelines)";
    char b[768];
    std::snprintf(b, sizeof b,
                  "PIPELINES recipes=%llu skipped=%llu prewarmed=%llu prewarm_ms=%.1f ondemand=%llu built=%llu spec_draws=%llu "
                  "uber_draws=%llu fallback_frames=%llu uber_built=%llu compile_ms=%.1f compile_max_ms=%.1f "
                  "skipped_draws=%llu sync_compiles=%llu sync_ms=%.1f sync_max_ms=%.1f cache_saves=%llu draw_waits=%llu "
                  "draw_wait_ms=%.1f draw_wait_max_ms=%.1f prewarm_left=%llu cache_loaded=%llu cache_hits=%llu "
                  "cache_misses=%llu recipes_status=%s draw_wait_timeouts=%llu urgent_built=%llu urgent_ms=%.1f",
                  (unsigned long long)c.recipes_loaded, (unsigned long long)c.recipes_skipped, (unsigned long long)c.prewarmed,
                  c.prewarm_ms, (unsigned long long)c.ondemand, (unsigned long long)c.built, (unsigned long long)c.spec_draws,
                  (unsigned long long)c.uber_draws, (unsigned long long)c.fallback_frames, (unsigned long long)c.uber_built,
                  c.compile_ms, c.compile_max_ms, (unsigned long long)c.skipped_draws, (unsigned long long)c.sync_compiles,
                  c.sync_ms, c.sync_max_ms, (unsigned long long)c.saves, (unsigned long long)c.draw_waits, c.draw_wait_ms,
                  c.draw_wait_max_ms, (unsigned long long)c.prewarm_left, (unsigned long long)c.cache_loaded,
                  (unsigned long long)c.cache_hits, (unsigned long long)c.cache_misses,
                  c.recipes_status ? c.recipes_status : "none", (unsigned long long)c.draw_wait_timeouts,
                  (unsigned long long)c.urgent_built, c.urgent_ms);
    std::string out = b;
    char st[160];
    std::snprintf(st, sizeof st, " stage_pipelines=%llu stage_vs=%llu stage_fs=%llu stage_per_pipeline=%.2f stage_cls=",
                  (unsigned long long)c.stage_pipelines, (unsigned long long)c.stage_vs, (unsigned long long)c.stage_fs,
                  c.stage_pipelines ? static_cast<double>(c.stage_vs + c.stage_fs) / static_cast<double>(c.stage_pipelines) : 0.0);
    out += st;
    out += c.stage_classes.empty() ? std::string("none") : c.stage_classes.substr(0, 200);
    return out;
}

AudioCounters audio_counters(const AudioPacer::Stats& s, unsigned target_frames, unsigned device_queue_frames) {
    const double ms = 1000.0 / kOutputRate;
    AudioCounters c;
    c.valid = true;
    c.secs = static_cast<double>(s.played_frames) / kOutputRate;
    c.fill_ms = static_cast<double>(s.fill) * ms;
    c.fill_avg_ms = s.fill_reads ? static_cast<double>(s.fill_sum) / static_cast<double>(s.fill_reads) * ms : 0.0;
    c.fill_min_ms = static_cast<double>(s.fill_min) * ms;
    c.fill_max_ms = static_cast<double>(s.fill_max) * ms;
    c.target_ms = static_cast<double>(target_frames) * ms;
    c.device_ms = static_cast<double>(device_queue_frames) * ms;
    c.concealed_ms = static_cast<double>(s.concealed_frames) * ms;
    c.dropped_ms = static_cast<double>(s.dropped_frames) * ms;
    c.replayed_ms = static_cast<double>(s.replayed_frames) * ms;
    c.synth_ms = static_cast<double>(s.synthesized_frames) * ms;
    c.silence_ms = static_cast<double>(s.silence_frames) * ms;
    c.drift_ppm = s.ratio_ppm;
    c.underruns = s.underruns;
    c.starts = s.starts;
    return c;
}

std::string format_audio_counters(const AudioCounters& c) {
    if (!c.valid) return "AUDIO off (no audio output)";
    char b[512];
    std::snprintf(b, sizeof b,
                  "AUDIO vp_pace=%s secs=%.1f underruns=%llu underruns_per_s=%.2f latency_ms=%.1f fill_ms=%.1f fill_avg_ms=%.1f "
                  "fill_min_ms=%.1f fill_max_ms=%.1f target_ms=%.1f drift_ppm=%lld concealed_ms=%.1f dropped_ms=%.1f "
                  "starts=%llu out_frames=%llu nonsilent=%llu vp_frames=%llu vp_skipped=%llu sink_dropped=%llu clipped=%llu "
                  "clipped_blocks=%llu replayed_ms=%.1f synth_ms=%.1f silence_ms=%.1f",
                  c.paced ? "wall" : "guest", c.secs, (unsigned long long)c.underruns,
                  c.secs > 0 ? static_cast<double>(c.underruns) / c.secs : 0.0, c.fill_avg_ms + c.device_ms, c.fill_ms,
                  c.fill_avg_ms, c.fill_min_ms, c.fill_max_ms, c.target_ms, (long long)c.drift_ppm, c.concealed_ms,
                  c.dropped_ms, (unsigned long long)c.starts, (unsigned long long)c.out_frames,
                  (unsigned long long)c.nonsilent, (unsigned long long)c.vp_frames, (unsigned long long)c.vp_skipped,
                  (unsigned long long)c.sink_dropped, (unsigned long long)c.clipped,
                  (unsigned long long)c.clipped_blocks, c.replayed_ms, c.synth_ms, c.silence_ms);
    return b;
}

std::string format_apu_rt(const ApuRtCounters& c) {
    if (!c.valid) return "APU_RT off (no audio output)";
    char b[320];
    std::snprintf(b, sizeof b,
                  "APU_RT vp_iters=%llu vp_late_max_us=%.0f vp_lock_wait_max_us=%.0f vp_chunk_max_us=%.0f mix_block_avg_us=%.1f "
                  "mix_block_max_us=%.0f sink_dropped=%llu",
                  (unsigned long long)c.vp_iters, static_cast<double>(c.vp_late_max_ns) / 1e3,
                  static_cast<double>(c.vp_lock_wait_max_ns) / 1e3, static_cast<double>(c.vp_chunk_max_ns) / 1e3,
                  c.mix_blocks ? static_cast<double>(c.mix_ns) / 1e3 / static_cast<double>(c.mix_blocks) : 0.0,
                  static_cast<double>(c.mix_max_block_ns) / 1e3, (unsigned long long)c.sink_dropped);
    return b;
}

std::string format_apu_voices(const ApuVoiceCounters& c) {
    if (!c.valid) return "APU_VOICES off (no audio output)";
    char b[320];
    std::snprintf(b, sizeof b,
                  "APU_VOICES list2d=%llu list3d=%llu listmp=%llu effect_only=%llu voices_on=%llu voices_ended=%llu "
                  "max_voices=%llu unsupported=%llu adpcm_rewrites=%llu",
                  (unsigned long long)c.list2d, (unsigned long long)c.list3d, (unsigned long long)c.listmp,
                  (unsigned long long)c.effect_only, (unsigned long long)c.voices_on, (unsigned long long)c.voices_ended,
                  (unsigned long long)c.max_voices, (unsigned long long)c.unsupported,
                  (unsigned long long)c.adpcm_rewrites);
    std::string s = b;
    if (c.feed) {
        std::snprintf(b, sizeof b,
                      " rings=%llu ring_stale=%llu ssl_stale=%llu holds=%llu held_ms=%llu holds_given_up=%llu "
                      "stall_pauses=%llu stall_ms=%llu",
                      (unsigned long long)c.rings, (unsigned long long)c.ring_stale, (unsigned long long)c.ssl_stale,
                      (unsigned long long)c.holds, (unsigned long long)(c.held_frames * 2 / 3),
                      (unsigned long long)c.holds_given_up, (unsigned long long)c.stall_pauses,
                      (unsigned long long)(c.stall_frames * 2 / 3));
        s += b;
        std::snprintf(b, sizeof b, " trap_lost_ms=%llu halt_lost_ms=%llu other_lost_ms=%llu traps=%llu",
                      (unsigned long long)(c.lost_trapped * 2 / 3), (unsigned long long)(c.lost_halted * 2 / 3),
                      (unsigned long long)(c.lost_other * 2 / 3), (unsigned long long)c.traps);
        s += b;
    }
    return s;
}

namespace {
bool parse_session(const std::string& name, int* n) {
    if (name.size() < 9 || name.compare(0, 5, "diag-") != 0) return false;
    size_t i = 5;
    int v = 0, digits = 0;
    while (i < name.size() && name[i] >= '0' && name[i] <= '9' && digits < 6) v = v * 10 + (name[i++] - '0'), ++digits;
    if (!digits) return false;
    const std::string rest = name.substr(i);
    if (rest != ".txt" && rest != ".old.txt") return false;
    *n = v;
    return true;
}
}  // namespace

std::string plan_session(const std::vector<std::string>& existing, int keep, std::vector<std::string>* prune) {
    int top = 0;
    for (const std::string& f : existing) {
        int n;
        if (parse_session(f, &n)) top = std::max(top, n);
    }
    const int next = top + 1;
    if (prune)
        for (const std::string& f : existing) {
            int n;
            if (parse_session(f, &n) && n <= next - keep) prune->push_back(f);
        }
    char b[32];
    std::snprintf(b, sizeof b, "diag-%03d.txt", next);
    return b;
}

std::string session_old_name(const std::string& name) {
    const size_t dot = name.rfind(".txt");
    return dot == std::string::npos ? name + ".old" : name.substr(0, dot) + ".old.txt";
}

bool DiagLog::open(const std::string& path) {
    close();
    path_ = path;
    struct stat sb;
    file_bytes_ = ::stat(path.c_str(), &sb) == 0 ? static_cast<uint64_t>(sb.st_size) : 0;
    FILE* f = std::fopen(path.c_str(), "ab");   // create now so a missing SD or folder shows up at start
    if (!f) {
        path_.clear();
        return false;
    }
    std::fclose(f);
    return true;
}

void DiagLog::close() {
    flush();
    path_.clear();
}

void DiagLog::append(std::string_view text) {
    if (path_.empty() || text.empty()) return;
    while (busy_.test_and_set(std::memory_order_acquire)) {}
    pending_.append(text);
    if (text.back() != '\n') pending_ += '\n';
    if (pending_.size() > max_) {   // never grow without bound if flushing keeps failing: drop the oldest text
        const size_t cut = pending_.size() - max_;
        const size_t nl = pending_.find('\n', cut);
        pending_.erase(0, nl == std::string::npos ? cut : nl + 1);
    }
    busy_.clear(std::memory_order_release);
}

void DiagLog::rotate() {
    const std::string old = session_old_name(path_);
    std::remove(old.c_str());
    std::rename(path_.c_str(), old.c_str());
    file_bytes_ = 0;
    ++rotations_;
}

bool DiagLog::write_out(const std::string& s) {
    if (path_.empty() || s.empty()) return true;
    if (file_bytes_ + s.size() > max_ && file_bytes_ > 0) rotate();
    FILE* f = std::fopen(path_.c_str(), "ab");
    if (!f) return false;
    const size_t w = std::fwrite(s.data(), 1, s.size(), f);
    std::fflush(f);
    std::fclose(f);
    file_bytes_ += w;
    return w == s.size();
}

bool DiagLog::flush() {
    if (busy_.test_and_set(std::memory_order_acquire)) return false;   // someone else is in; the next tick retries
    bool ok = true;
    if (!pending_.empty()) {
        ok = write_out(pending_);
        if (ok) pending_.clear();
    }
    busy_.clear(std::memory_order_release);
    return ok;
}

void DiagLog::crash(std::string_view line) {
    if (path_.empty()) return;
    std::string s(line);
    if (s.empty() || s.back() != '\n') s += '\n';
    if (!busy_.test_and_set(std::memory_order_acquire)) {
        pending_ += s;
        const bool ok = write_out(pending_);
        if (ok) pending_.clear();
        busy_.clear(std::memory_order_release);
        return;
    }
    // The buffer is in use (possibly by the faulting thread itself): write the line alone, straight to the file.
    FILE* f = std::fopen(path_.c_str(), "ab");
    if (!f) return;
    std::fwrite(s.data(), 1, s.size(), f);
    std::fflush(f);
    std::fclose(f);
}

namespace {
std::atomic<DiagLog*> g_crash_log{nullptr};
std::chrono::steady_clock::time_point g_start;
}  // namespace

void diag_crash_register(DiagLog* log) {
    g_start = std::chrono::steady_clock::now();
    g_crash_log.store(log, std::memory_order_release);
}

void diag_crash_at(std::string_view reason, std::string_view pc_kind, uint64_t pc, double seconds) {
    DiagLog* l = g_crash_log.load(std::memory_order_acquire);
    if (l) l->crash(format_crash_line(reason, pc_kind, pc, seconds));
}

void diag_crash(std::string_view reason, std::string_view pc_kind, uint64_t pc) {
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
    diag_crash_at(reason, pc_kind, pc, s);
}

std::vector<std::string> list_dir(const std::string& dir) {
    std::vector<std::string> out;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (const dirent* e = ::readdir(d)) out.emplace_back(e->d_name);
        ::closedir(d);
    }
    return out;
}

std::string diag_open_session(DiagLog& log, const std::string& dir, int keep) {
    ::mkdir(dir.c_str(), 0777);
    std::vector<std::string> prune;
    const std::string name = plan_session(list_dir(dir), keep, &prune);
    for (const std::string& f : prune) std::remove((dir + "/" + f).c_str());
    return log.open(dir + "/" + name) ? name : std::string();
}

}  // namespace ngb::platform
