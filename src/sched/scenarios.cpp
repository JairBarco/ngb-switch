// SPDX-License-Identifier: GPL-3.0-or-later
#include "scenarios.hpp"

#include <algorithm>
#include <deque>

namespace ngb::sched {

namespace {

struct Rng {
    uint32_t s;
    explicit Rng(uint32_t seed) : s(seed ? seed : 0x9E3779B9u) {}
    uint32_t next() {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        return s;
    }
    uint32_t below(uint32_t n) { return n ? next() % n : 0; }
};

void finish(ScenarioResult& r, Scheduler& s, RunResult rr) {
    r.run = rr;
    r.end_ns = s.now_ns();
    r.stats = s.stats();
    if (s.trace().enabled()) {
        r.csv = to_csv(s.trace());
        r.hash = trace_hash(s.trace().records());
    }
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
ScenarioResult scenario_inversion(Config cfg, bool use_cs, int64_t spin_ms) {
    struct Ctx {
        Scheduler* s = nullptr;
        ngb_handle mtx = 0;
        ngb_sched_critical_section cs{};
        int64_t h_acq = -1, l_took = -1;
    } c;
    ScenarioResult r;
    Scheduler s(cfg);
    if (!s.ok()) { r.note = "backend unavailable"; return r; }
    c.s = &s;
    s.create_mutant(false, &c.mtx);
    s.cs_init(&c.cs);
    auto lock = [&c, use_cs] {
        if (use_cs) c.s->cs_enter(&c.cs); else c.s->wait(c.mtx, false, nullptr);
    };
    auto unlock = [&c, use_cs] {
        if (use_cs) c.s->cs_leave(&c.cs); else c.s->release_mutant(c.mtx, nullptr);
    };
    ngb_handle hmain = 0;
    s.create_thread([&, lock, unlock] {
        ngb_handle h;
        s.create_thread([&, lock, unlock] {  // L
            lock();
            c.l_took = s.now_ns();
            s.consume(5'000'000);
            unlock();
        }, 4, &h, "L");
        s.close(h);
        s.sleep_ns(1'000'000);  // L runs, takes the lock, loses the CPU when this sleep ends
        s.create_thread([&] { s.consume(spin_ms * 1'000'000); }, 8, &h, "M");
        s.close(h);
        s.create_thread([&, lock, unlock] {  // H
            lock();
            c.h_acq = s.now_ns();
            unlock();
        }, 12, &h, "H");
        s.close(h);
    }, 13, &hmain, "main");
    s.close(hmain);
    const RunResult rr = s.run();
    finish(r, s, rr);
    r.values = {c.h_acq, c.l_took};
    r.ok = rr == RunResult::AllExited && c.h_acq > 0 && c.l_took >= 0;
    return r;
}

// ---------------------------------------------------------------------------------------------------------------------
ScenarioResult scenario_mixed(Config cfg, uint32_t seed, int nthreads, int iterations) {
    struct Ctx {
        Scheduler* s = nullptr;
        ngb_handle ev[3] = {}, sem[2] = {}, mtx[2] = {}, tmr = 0;
        std::vector<uint64_t> sums;
        int done = 0;
    } c;
    ScenarioResult r;
    Scheduler s(cfg);
    if (!s.ok()) { r.note = "backend unavailable"; return r; }
    c.s = &s;
    c.sums.assign(static_cast<std::size_t>(nthreads), 0);
    s.create_event(true, false, &c.ev[0]);
    s.create_event(false, false, &c.ev[1]);
    s.create_event(false, true, &c.ev[2]);
    s.create_semaphore(2, 4, &c.sem[0]);
    s.create_semaphore(0, 4, &c.sem[1]);
    s.create_mutant(false, &c.mtx[0]);
    s.create_mutant(false, &c.mtx[1]);
    s.create_timer(false, &c.tmr);
    s.set_timer_ns(c.tmr, 1'000'000, 1'000'000, nullptr, nullptr);
    Rng prio_rng(seed * 7919u + 1);
    for (int i = 0; i < nthreads; ++i) {
        const int prio = 4 + static_cast<int>(prio_rng.below(9));
        ngb_handle h;
        s.create_thread([&c, i, seed, iterations] {
            Scheduler& S = *c.s;
            Rng rng(seed * 2654435761u ^ static_cast<uint32_t>(i + 1) * 0x85EBCA6Bu);
            const ngb_handle pool[8] = {c.ev[0], c.ev[1], c.ev[2], c.sem[0], c.sem[1], c.mtx[0], c.mtx[1], c.tmr};
            uint64_t sum = 0;
            for (int it = 0; it < iterations; ++it) {
                switch (rng.below(10)) {
                    case 0: case 1: case 2: S.consume(10'000 + rng.below(490'000)); break;
                    case 3: {
                        ngb_handle hs[3];
                        int idx[3];
                        const uint32_t k = 1 + rng.below(3);
                        for (uint32_t j = 0; j < k; ++j) {
                            int pick;
                            bool dup;
                            do {
                                pick = static_cast<int>(rng.below(8));
                                dup = false;
                                for (uint32_t q = 0; q < j; ++q) dup |= idx[q] == pick;
                            } while (dup);
                            idx[j] = pick;
                            hs[j] = pool[pick];
                        }
                        const bool all = k > 1 && rng.below(4) == 0;
                        const int64_t to = -static_cast<int64_t>(rng.below(20'000));
                        const ngb_status st = S.wait_multiple(hs, k, all, false, &to);
                        sum = sum * 31 + static_cast<uint32_t>(st);
                        if (st != NGB_STATUS_TIMEOUT && st >= 0 && st < 0xC0) {
                            const uint32_t first = all ? 0 : static_cast<uint32_t>(st & 0x3F);
                            const uint32_t last = all ? k : first + 1;
                            for (uint32_t j = first; j < last; ++j) {
                                if (idx[j] == 3 || idx[j] == 4) S.release_semaphore(hs[j], 1, 0, nullptr);
                                if (idx[j] == 5 || idx[j] == 6) {
                                    S.consume(1000 + rng.below(50'000));  // hold the mutant a while
                                    S.release_mutant(hs[j], nullptr);
                                }
                            }
                        }
                        break;
                    }
                    case 4: S.set_event(c.ev[rng.below(3)], 0, nullptr); break;
                    case 5:
                        if (rng.below(2)) S.pulse_event(c.ev[rng.below(3)], 0, nullptr);
                        else S.reset_event(c.ev[rng.below(3)], nullptr);
                        break;
                    case 6: S.sleep_ns(rng.below(1'000'000)); break;
                    case 7: S.yield(); break;
                    case 8: S.set_priority(S.current_thread(), 4 + static_cast<int>(rng.below(9)), nullptr); break;
                    default: {
                        const uint32_t n = 10 + rng.below(1000);
                        for (uint32_t j = 0; j < n; ++j) ngb_sched_checkpoint();
                    }
                }
                sum = sum * 1000003u + static_cast<uint64_t>(it);
            }
            c.sums[static_cast<std::size_t>(i)] = sum;
            ++c.done;
        }, prio, &h, ("w" + std::to_string(i)).c_str());
        s.close(h);
    }
    const RunResult rr = s.run();
    finish(r, s, rr);
    r.values.assign(c.sums.begin(), c.sums.end());
    r.ok = rr == RunResult::AllExited && c.done == nthreads;
    return r;
}

// ---------------------------------------------------------------------------------------------------------------------
ScenarioResult scenario_frame_loop(Config cfg, int frames, int64_t game_ns, int64_t render_ns) {
    struct Ctx {
        Scheduler* s = nullptr;
        ngb_handle vblank_ev = 0, frame_ready = 0, tmr = 0;
        int vblanks = 0, frames_done = 0;
        bool done = false;
        int64_t last_end = 0, max_frame = 0;
    } c;
    ScenarioResult r;
    Scheduler s(cfg);
    if (!s.ok()) { r.note = "backend unavailable"; return r; }
    c.s = &s;
    s.create_event(false, false, &c.vblank_ev);
    s.create_event(false, false, &c.frame_ready);
    s.create_timer(false, &c.tmr);
    s.set_timer_ns(c.tmr, 16'666'667, 16'666'667, [](void* p) {
        auto* cc = static_cast<Ctx*>(p);
        ++cc->vblanks;
        cc->s->set_event(cc->vblank_ev, 0, nullptr);
    }, &c);
    ngb_handle h;
    s.create_thread([&] {  // game
        int64_t prev = s.now_ns();
        for (int f = 0; f < frames; ++f) {
            s.consume(game_ns);
            s.set_event(c.frame_ready, 1, nullptr);
            s.reset_event(c.vblank_ev, nullptr);  // wait for the next vblank, not one that passed during the frame
            s.wait(c.vblank_ev, false, nullptr);
            const int64_t now = s.now_ns();
            c.max_frame = std::max(c.max_frame, now - prev);
            prev = now;
            ++c.frames_done;
        }
        c.done = true;
        c.last_end = s.now_ns();
        s.set_event(c.frame_ready, 0, nullptr);
    }, 8, &h, "game");
    s.close(h);
    s.create_thread([&] {  // render
        for (;;) {
            s.wait(c.frame_ready, false, nullptr);
            if (c.done) break;
            s.consume(render_ns);
        }
    }, 10, &h, "render");
    s.close(h);
    s.create_thread([&] {  // audio
        while (!c.done) {
            s.sleep_ns(5'000'000);
            s.consume(200'000);
        }
    }, 15, &h, "audio");
    s.close(h);
    const RunResult rr = s.run();
    finish(r, s, rr);
    r.values = {c.frames_done, c.last_end, c.max_frame};
    r.ok = rr == RunResult::AllExited && c.frames_done == frames;
    return r;
}

// ---------------------------------------------------------------------------------------------------------------------
ScenarioResult scenario_prodcons(Config cfg, int producers, int consumers, int items) {
    struct Ctx {
        Scheduler* s = nullptr;
        ngb_handle empty = 0, full = 0, mtx = 0;
        std::deque<int> q;
        int64_t produced = 0, consumed = 0, sum = 0;
        int max_q = 0;
    } c;
    ScenarioResult r;
    Scheduler s(cfg);
    if (!s.ok()) { r.note = "backend unavailable"; return r; }
    c.s = &s;
    const int cap = 8;
    s.create_semaphore(cap, cap, &c.empty);
    s.create_semaphore(0, cap, &c.full);
    s.create_mutant(false, &c.mtx);
    const int per_p = items / producers, per_c = items / consumers;
    for (int p = 0; p < producers; ++p) {
        ngb_handle h;
        s.create_thread([&c, p, per_p] {
            Scheduler& S = *c.s;
            Rng rng(static_cast<uint32_t>(p) * 977u + 13u);
            for (int k = 0; k < per_p; ++k) {
                S.consume(1000 + rng.below(20'000));
                S.wait(c.empty, false, nullptr);
                S.wait(c.mtx, false, nullptr);
                c.q.push_back(p * 100000 + k);
                c.max_q = std::max(c.max_q, static_cast<int>(c.q.size()));
                ++c.produced;
                S.release_mutant(c.mtx, nullptr);
                S.release_semaphore(c.full, 1, 1, nullptr);
            }
        }, 6 + p % 4, &h, ("prod" + std::to_string(p)).c_str());
        s.close(h);
    }
    for (int q = 0; q < consumers; ++q) {
        ngb_handle h;
        s.create_thread([&c, q, per_c] {
            Scheduler& S = *c.s;
            Rng rng(static_cast<uint32_t>(q) * 7919u + 3u);
            for (int k = 0; k < per_c; ++k) {
                S.wait(c.full, false, nullptr);
                S.wait(c.mtx, false, nullptr);
                c.sum += c.q.front();
                c.q.pop_front();
                ++c.consumed;
                S.release_mutant(c.mtx, nullptr);
                S.release_semaphore(c.empty, 1, 1, nullptr);
                S.consume(1000 + rng.below(25'000));
            }
        }, 7 + q % 4, &h, ("cons" + std::to_string(q)).c_str());
        s.close(h);
    }
    const RunResult rr = s.run();
    finish(r, s, rr);
    int64_t expect = 0;
    for (int p = 0; p < producers; ++p)
        for (int k = 0; k < per_p; ++k) expect += p * 100000 + k;
    r.values = {c.produced, c.consumed, c.sum};
    r.ok = rr == RunResult::AllExited && c.produced == c.consumed && c.sum == expect && c.max_q <= cap && c.q.empty();
    return r;
}

std::vector<std::string> scenario_names() { return {"inversion", "inversion_cs", "mixed", "frame_loop", "prodcons"}; }

uint64_t scenario_golden_hash(const std::string& name) {
    if (name == "inversion") return 0xc15f80861cefd16bull;
    if (name == "inversion_cs") return 0xc15f80861cefd16bull;  // same schedule: the CS hand-off is an event
    if (name == "mixed") return 0x4cf08af3dcb4d603ull;
    if (name == "frame_loop") return 0xc88366d2dde89336ull;
    if (name == "prodcons") return 0xf929637f3c5317ceull;
    return 0;
}

ScenarioResult run_scenario(const std::string& name, Config cfg, uint32_t seed) {
    if (name == "inversion") return scenario_inversion(cfg, false);
    if (name == "inversion_cs") return scenario_inversion(cfg, true);
    if (name == "mixed") return scenario_mixed(cfg, seed);
    if (name == "frame_loop") return scenario_frame_loop(cfg);
    if (name == "prodcons") return scenario_prodcons(cfg);
    ScenarioResult r;
    r.note = "unknown scenario";
    return r;
}

}  // namespace ngb::sched
