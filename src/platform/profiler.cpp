// SPDX-License-Identifier: GPL-3.0-or-later
#include "profiler.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace ngb::prof {

namespace {
constexpr std::size_t kReserve = 6144;   // kept for the run total, PROF_CLASS, HOTR and PROF_END
constexpr unsigned kRunSlots = 14;       // 16384 keys for the whole run

void put(std::string& o, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void put(std::string& o, const char* fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) o.append(b, std::min<std::size_t>(static_cast<std::size_t>(n), sizeof b - 1));
}

double share(const std::uint64_t* v, int n, std::initializer_list<int> keys) {
    std::uint64_t tot = 0, part = 0;
    for (int i = 0; i < n; ++i) tot += v[i];
    for (int k : keys) part += v[k];
    return tot ? static_cast<double>(part) / static_cast<double>(tot) : 0.0;
}

std::string clean_label(std::string_view l) {
    std::string o;
    for (char c : l.substr(0, 24))
        o += (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.') ? c : '_';
    return o;
}
}  // namespace

const char* frame_metric_name(int i) {
    static const char* const n[kFrameMetrics] = {"guest_cpu", "pusher", "render", "gpu_wait", "vblank"};
    return i >= 0 && i < kFrameMetrics ? n[i] : "?";
}

const char* frame_cause(const FrameTimes& f) {
    const double v[kFrameMetrics] = {f.guest_cpu, f.pusher, f.render, f.gpu_wait, f.vblank_wait};
    int best = 0;
    for (int m = 1; m < kFrameMetrics; ++m)
        if (v[m] > v[best]) best = m;
    return v[best] * 4 >= f.frame && v[best] > 0 ? frame_metric_name(best) : "unattributed";
}

const char* scene_class_name(int c) {
    static const char* const n[kSceneClasses] = {"menu", "movie", "loading", "gameplay"};
    return c >= 0 && c < kSceneClasses ? n[c] : "?";
}

Config Config::clamped(Config c) {
    c.hz = std::min(2000u, std::max(20u, c.hz));
    c.scene_ms = std::min(120000u, std::max(1000u, c.scene_ms));
    c.top_n = std::min(40u, std::max(1u, c.top_n));
    c.max_bytes = std::max<std::size_t>(8192, c.max_bytes);
    if (!c.source) c.source = "pc";
    return c;
}

// ---- MsHistogram ----
void MsHistogram::add(double ms) {
    if (!(ms >= 0)) return;
    int i = ms >= kBins * kBinMs ? kBins : static_cast<int>(ms / kBinMs);
    ++b_[i];
    ++n_;
    max_ = std::max(max_, ms);
}
double MsHistogram::percentile(double p) const {
    if (!n_) return 0;
    std::uint64_t rank = static_cast<std::uint64_t>(std::ceil(p / 100.0 * static_cast<double>(n_)));
    rank = std::min<std::uint64_t>(std::max<std::uint64_t>(rank, 1), n_);
    std::uint64_t seen = 0;
    for (int i = 0; i <= kBins; ++i) {
        seen += b_[i];
        if (seen >= rank) return i == kBins ? max_ : std::min((i + 1) * kBinMs, max_);
    }
    return max_;
}
void MsHistogram::merge(const MsHistogram& o) {
    for (int i = 0; i <= kBins; ++i) b_[i] += o.b_[i];
    n_ += o.n_;
    max_ = std::max(max_, o.max_);
}

// ---- KeyCounts ----
KeyCounts::KeyCounts(unsigned pow2) : key_(1u << pow2, 0), count_(1u << pow2, 0), mask_((1u << pow2) - 1) {}
void KeyCounts::add(std::uint32_t key, std::uint32_t n) {
    std::uint32_t i = ((key * 2654435761u) >> 7) & mask_;
    for (unsigned probe = 0; probe <= mask_; ++probe, i = (i + 1) & mask_) {
        if (key_[i] == key + 1) { count_[i] += n; return; }
        if (key_[i] == 0) {
            if (used_ * 10 >= (static_cast<std::size_t>(mask_) + 1) * 9) break;   // 90 % full at most
            key_[i] = key + 1;
            count_[i] = n;
            ++used_;
            return;
        }
    }
    lost_ += n;
}
std::vector<std::pair<std::uint32_t, std::uint64_t>> KeyCounts::top(std::size_t n) const {
    std::vector<std::pair<std::uint32_t, std::uint64_t>> v;
    v.reserve(used_);
    for (std::size_t i = 0; i < key_.size(); ++i)
        if (key_[i]) v.emplace_back(key_[i] - 1, count_[i]);
    auto cmp = [](const std::pair<std::uint32_t, std::uint64_t>& a, const std::pair<std::uint32_t, std::uint64_t>& b) {
        return a.second != b.second ? a.second > b.second : a.first < b.first;
    };
    n = std::min(n, v.size());
    std::partial_sort(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(n), v.end(), cmp);
    v.resize(n);
    return v;
}
void KeyCounts::reset() {
    std::fill(key_.begin(), key_.end(), 0u);
    std::fill(count_.begin(), count_.end(), 0u);
    used_ = 0;
    lost_ = 0;
}

// ---- Profiler ----
void Profiler::Scene::reset(std::uint64_t t, std::string l) {
    t0 = t;
    samples = nopc = frames = 0;
    std::fill(guest, guest + kGuestStates, 0ull);
    std::fill(render, render + kRenderPhases, 0ull);
    std::fill(record, record + kRenderPhases, 0ull);
    for (auto& x : h) x.reset();
    hframe.reset();
    hgframe.reset();
    nworst = 0;
    over30 = 0;
    rpcs.reset();
    rsamples = 0;
    pcs.reset();
    label = std::move(l);
}
void Profiler::Scene::note_worst(const FrameTimes& f) {
    unsigned at = nworst;
    if (nworst < kWorst) ++nworst;
    else if (f.frame <= worst[kWorst - 1].frame) return;
    else at = kWorst - 1;
    worst[at] = f;
    while (at > 0 && worst[at].frame > worst[at - 1].frame) { std::swap(worst[at], worst[at - 1]); --at; }
}

Profiler::Profiler(const Config& c) : cfg_(Config::clamped(c)) {
    run_.pcs = KeyCounts(kRunSlots);
    run_.rpcs = KeyCounts(kRunSlots);
    char b[200];
    std::snprintf(b, sizeof b, "PROF_CFG v=1 hz=%u scene_ms=%u top=%u key=pc64 src=%s max_bytes=%zu\n", cfg_.hz, cfg_.scene_ms,
                  cfg_.top_n, cfg_.source, cfg_.max_bytes);
    push(b);
    g_prof_active.store(true, std::memory_order_release);
}

Profiler::~Profiler() { g_prof_active.store(false, std::memory_order_release); }

void Profiler::push(const std::string& s) {
    out_ += s;
    emitted_ += s.size();
}

void Profiler::set_symbols(std::vector<std::uint32_t> starts, std::uint32_t end) {
    std::lock_guard<std::mutex> lk(mu_);
    std::sort(starts.begin(), starts.end());
    syms_ = std::move(starts);
    sym_end_ = end;
    push("PROF_KEY key=fn\n");   // the header already written said pc64
}

std::uint32_t Profiler::key_of(std::uint32_t pc) const {
    if (!syms_.empty() && pc >= syms_.front() && pc < sym_end_) {
        auto it = std::upper_bound(syms_.begin(), syms_.end(), pc);
        return *(it - 1);
    }
    return pc & ~63u;
}

void Profiler::roll(std::uint64_t t) {
    if (!started_) {
        started_ = true;
        run_t0_ = last_t_ = t;
        cur_.reset(t, pending_label_);
        pending_label_.clear();
        run_.t0 = t;
        return;
    }
    if (t < last_t_) t = last_t_;   // never go back
    last_t_ = t;
    if (t >= cur_.t0 + cfg_.scene_ms) {
        close_scene(cur_.t0 + cfg_.scene_ms, false);
        const std::uint64_t skip = (t - cur_.t0) / cfg_.scene_ms;
        cur_.reset(cur_.t0 + skip * cfg_.scene_ms, std::string());
    }
}

// level 2 = everything, 1 = top 10 + frames, 0 = the PROF line only.
std::string Profiler::block(const char* sid, const Scene& s, std::uint64_t t_start_ms, std::uint64_t len_ms, int level) const {
    std::string o;
    put(o, "PROF s=%s t=%llu ms=%llu samples=%llu nopc=%llu", sid, (unsigned long long)((t_start_ms - run_t0_) / 1000),
        (unsigned long long)len_ms, (unsigned long long)s.samples, (unsigned long long)s.nopc);
    if (!s.label.empty()) put(o, " label=%s", s.label.c_str());
    put(o, " cls=%s", scene_class_name(classify(s)));
    o += " guest=";
    bool first = true;
    for (int i = 0; i < kGuestStates; ++i)
        if (s.guest[i]) { put(o, "%s%s:%llu", first ? "" : ",", guest_name(i), (unsigned long long)s.guest[i]); first = false; }
    if (first) o += "-";
    o += " render=";
    first = true;
    for (int i = 0; i < kRenderPhases; ++i)
        if (s.render[i]) { put(o, "%s%s:%llu", first ? "" : ",", render_name(i), (unsigned long long)s.render[i]); first = false; }
    if (first) o += "-";
    // Render split (NGB_RENDER_SPLIT=1): the record thread's phases, only when it ran in this scene.
    if (s.samples > s.record[kRenderIdle]) {
        o += " record=";
        first = true;
        for (int i = 0; i < kRenderPhases; ++i)
            if (s.record[i]) { put(o, "%s%s:%llu", first ? "" : ",", render_name(i), (unsigned long long)s.record[i]); first = false; }
    }
    // The frame breakdown is kept at every level: it is what says whether the scene held 30 fps (rc8 item 5).
    if (s.hframe.count() || s.hgframe.count()) {
        put(o, " frames=%llu frame=%.1f/%.1f/%.1f gframe=%.1f/%.1f/%.1f over30=%llu", (unsigned long long)s.hframe.count(),
            s.hframe.percentile(50), s.hframe.percentile(95), s.hframe.percentile(99), s.hgframe.percentile(50),
            s.hgframe.percentile(95), s.hgframe.percentile(99), (unsigned long long)s.over30);
        for (int m = 0; m < kFrameMetrics; ++m)
            put(o, " %s=%.1f/%.1f/%.1f", frame_metric_name(m), s.h[m].percentile(50), s.h[m].percentile(95), s.h[m].percentile(99));
    }
    o += "\n";
    // Level 1 keeps the three slowest frames with their cause ahead of the hot functions (top 10).
    if (level >= 1) {
        const unsigned nw = level >= 2 ? s.nworst : std::min(s.nworst, 3u);
        for (unsigned i = 0; i < nw; ++i) {
            const FrameTimes& f = s.worst[i];
            put(o, "WORST s=%s r=%u frame=%.1f guest_cpu=%.1f pusher=%.1f render=%.1f gpu_wait=%.1f vblank=%.1f why=%s\n", sid,
                i + 1, f.frame, f.guest_cpu, f.pusher, f.render, f.gpu_wait, f.vblank_wait, frame_cause(f));
        }
        const std::size_t n = level >= 2 ? cfg_.top_n : std::min<std::size_t>(cfg_.top_n, 10);
        int r = 0;
        for (const auto& kv : s.pcs.top(n)) put(o, "HOT s=%s r=%d id=0x%x n=%llu\n", sid, ++r, kv.first, (unsigned long long)kv.second);
    }
    if (level >= 2 && s.rsamples) {
        int r = 0;
        const std::size_t n = std::strcmp(sid, "T") == 0 ? 30 : 5;
        for (const auto& kv : s.rpcs.top(n))
            put(o, "HOTR s=%s r=%d id=0x%x n=%llu of=%llu\n", sid, ++r, kv.first, (unsigned long long)kv.second,
                (unsigned long long)s.rsamples);
    }
    return o;
}

// menu: little render work at the display rate; movie: the guest mostly in the kernel shim (the native movie kernels);
// loading: the guest waiting on objects or a full ring, or game frames of 120 ms and more; gameplay: the rest.
SceneClass Profiler::classify(const Scene& s) const {
    const double gp50 = s.hgframe.count() ? s.hgframe.percentile(50) : 0.0;
    if (!s.hgframe.count() || share(s.guest, kGuestStates, {kWaitObject}) >= 0.5 ||
        share(s.guest, kGuestStates, {kWaitRing}) >= 0.3 || gp50 >= 120)
        return kClsLoading;
    if (share(s.guest, kGuestStates, {kShim, kIo, kZpack}) >= 0.35) return kClsMovie;   // kIo/kZpack: shim time before rc11
    if (share(s.render, kRenderPhases, {kParse, kState, kVertex, kTexture, kRecord, kSubmit, kTexDecode}) < 0.15 && gp50 <= 17.5)
        return kClsMenu;
    return kClsGameplay;
}

void Profiler::add_to_class(const Scene& s, std::uint64_t scene_no) {
    ClassAgg& c = cls_[classify(s)];
    ++c.scenes;
    c.over30 += s.over30;
    c.hg.merge(s.hgframe);
    c.rsamples += s.rsamples;
    for (const auto& kv : s.rpcs.top(s.rpcs.distinct())) c.rpcs.add(kv.first, static_cast<std::uint32_t>(kv.second));
    if (s.nworst && s.worst[0].frame > c.worst.frame) {
        c.worst = s.worst[0];
        c.worst_scene = scene_no;
    }
}

void Profiler::close_scene(std::uint64_t t_end, bool is_total) {
    if (is_total) {
        push(block("T", run_, run_t0_, t_end - run_t0_, 2));
        for (int k = 0; k < kSceneClasses; ++k) {
            const ClassAgg& c = cls_[k];
            if (!c.scenes) continue;
            const std::uint64_t g = c.hg.count();
            std::string o;
            put(o, "PROF_CLASS cls=%s scenes=%llu gframes=%llu gframe=%.1f/%.1f/%.1f over30=%llu over30_pct=%.1f worst=%.1f why=%s s=%llu\n",
                scene_class_name(k), (unsigned long long)c.scenes, (unsigned long long)g, c.hg.percentile(50), c.hg.percentile(95),
                c.hg.percentile(99), (unsigned long long)c.over30, g ? 100.0 * static_cast<double>(c.over30) / static_cast<double>(g) : 0.0,
                c.worst.frame, c.worst.frame > 0 ? frame_cause(c.worst) : "-", (unsigned long long)c.worst_scene);
            int r = 0;
            for (const auto& kv : c.rpcs.top(8))
                put(o, "HOTR s=%s r=%d id=0x%x n=%llu of=%llu\n", scene_class_name(k), ++r, kv.first, (unsigned long long)kv.second,
                    (unsigned long long)c.rsamples);
            push(o);
        }
        return;
    }
    if (cur_.empty()) return;
    const std::size_t limit = cfg_.max_bytes - kReserve;
    // Full scenes for the first quarter of the budget, then the frame line with three slowest frames and ten functions,
    // then the frame line alone (about 450 bytes): a 64 KiB log keeps about 80 scenes (13 minutes) instead of about 40.
    const int want = emitted_ < limit / 4 ? 2 : emitted_ < limit / 100 * 60 ? 1 : 0;
    const std::uint64_t n = ++scene_no_;
    add_to_class(cur_, n);   // a dropped scene still counts in its class
    g_scene_closed.store(static_cast<std::uint32_t>(n << 4) | static_cast<std::uint32_t>(classify(cur_)), std::memory_order_release);
    char sid[24];
    std::snprintf(sid, sizeof sid, "%llu", (unsigned long long)n);
    for (int lv = want; lv >= 0; --lv) {
        std::string b = block(sid, cur_, cur_.t0, t_end - cur_.t0, lv);
        if (emitted_ + b.size() <= limit) {
            push(b);
            return;
        }
    }
    ++dropped_;
}

void Profiler::sample(std::uint64_t t, std::uint32_t pc, std::uint8_t g, std::uint8_t r, std::uint8_t rec) {
    std::lock_guard<std::mutex> lk(mu_);
    if (finished_) return;
    roll(t);
    if (g >= kGuestStates) g = kGuestIdle;
    if (r >= kRenderPhases) r = kRenderIdle;
    if (rec >= kRenderPhases) rec = kRenderIdle;
    Scene* both[2] = {&cur_, &run_};
    const std::uint32_t key = pc ? key_of(pc) : 0;
    for (Scene* s : both) {
        ++s->samples;
        ++s->guest[g];
        ++s->render[r];
        ++s->record[rec];
        if (pc) s->pcs.add(key);
        else ++s->nopc;
    }
}

void Profiler::render_sample(std::uint64_t t, std::uint32_t pc) {
    std::lock_guard<std::mutex> lk(mu_);
    if (finished_) return;
    roll(t);
    if (!pc) return;
    const std::uint32_t key = key_of(pc);
    Scene* both[2] = {&cur_, &run_};
    for (Scene* s : both) {
        ++s->rsamples;
        s->rpcs.add(key);
    }
}

void Profiler::frame(std::uint64_t t, const FrameTimes& f) {
    std::lock_guard<std::mutex> lk(mu_);
    if (finished_) return;
    roll(t);
    const double v[kFrameMetrics] = {f.guest_cpu, f.pusher, f.render, f.gpu_wait, f.vblank_wait};
    Scene* both[2] = {&cur_, &run_};
    for (Scene* s : both) {
        ++s->frames;
        s->hframe.add(f.frame);
        for (int m = 0; m < kFrameMetrics; ++m) s->h[m].add(v[m]);
        s->note_worst(f);
    }
}

void Profiler::guest_flip(std::uint64_t t, double interval_ms) {
    std::lock_guard<std::mutex> lk(mu_);
    if (finished_) return;
    roll(t);
    cur_.hgframe.add(interval_ms);
    run_.hgframe.add(interval_ms);
    if (interval_ms > kBudget30Ms) { ++cur_.over30; ++run_.over30; }
}

void Profiler::marker(std::uint64_t t, std::string_view label) {
    std::lock_guard<std::mutex> lk(mu_);
    if (finished_) return;
    if (!started_) { pending_label_ = clean_label(label); return; }
    roll(t);
    const std::uint64_t at = std::max(t, cur_.t0);
    close_scene(at, false);
    cur_.reset(at, clean_label(label));
}

void Profiler::finish(std::uint64_t t) {
    std::lock_guard<std::mutex> lk(mu_);
    if (finished_) return;
    if (started_) {
        roll(t);
        close_scene(std::max(t, cur_.t0), false);
        close_scene(std::max(t, run_t0_), true);
    }
    finished_ = true;
    char b[160];
    std::snprintf(b, sizeof b, "PROF_END scenes=%llu dropped=%llu lost=%llu bytes=%zu\n", (unsigned long long)(scene_no_ - dropped_),
                  (unsigned long long)dropped_, (unsigned long long)run_.pcs.lost(), emitted_ + 100);
    push(b);
}

std::string Profiler::take_output() {
    std::lock_guard<std::mutex> lk(mu_);
    std::string s;
    s.swap(out_);
    return s;
}
std::size_t Profiler::emitted_bytes() const { std::lock_guard<std::mutex> lk(mu_); return emitted_; }
std::uint64_t Profiler::scenes_written() const { std::lock_guard<std::mutex> lk(mu_); return scene_no_ - dropped_; }
std::uint64_t Profiler::scenes_dropped() const { std::lock_guard<std::mutex> lk(mu_); return dropped_; }

}  // namespace ngb::prof
