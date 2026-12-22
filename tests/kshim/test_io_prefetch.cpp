// SPDX-License-Identifier: GPL-3.0-or-later
// ADR 0030 (m) building blocks, no zstd needed: the decoded-block cache (two tiers, eviction, prefetch accounting),
// the per-handle sequential detector's state machine, the recorded prefetch list, and the I/O worker (priorities,
// FIFO order, stopping while a task runs). Synthetic data only.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "io_prefetch.hpp"
#include "io_worker.hpp"
#include "kshim_test.hpp"

using namespace ngb::kshim;
using io::BlockCache;
using io::BlockKey;
using io::PatternList;
using io::SeqDetector;

namespace {
std::vector<uint8_t> blk(size_t n, uint8_t v) { return std::vector<uint8_t>(n, v); }
}  // namespace

TEST(cache_evicts_least_recent_within_its_tier) {
    BlockCache c(300, 200);  // general 300 bytes, hot 200
    c.put({1, 0}, blk(100, 1), false, false);
    c.put({1, 1}, blk(100, 2), false, false);
    c.put({1, 2}, blk(100, 3), false, false);
    CHECK(c.blocks(0) == 3);
    CHECK(c.get({1, 0}) != nullptr);          // 0 becomes the most recent
    c.put({1, 3}, blk(100, 4), false, false);  // evicts the least recent: block 1
    CHECK(!c.contains({1, 1}));
    CHECK(c.contains({1, 0}) && c.contains({1, 2}) && c.contains({1, 3}));
    CHECK((c.order(0) == std::vector<BlockKey>{{1, 2}, {1, 0}, {1, 3}}));
    CHECK(c.stats().evictions == 1);
    CHECK(c.stats().bytes[0] == 300);
    // The hot tier is separate: streaming through the general tier never evicts a small file's block.
    c.put({9, 0}, blk(150, 7), true, false);
    for (uint32_t i = 10; i < 20; ++i) c.put({2, i}, blk(100, 5), false, false);
    CHECK(c.contains({9, 0}));
    CHECK((*c.get({9, 0}))[0] == 7);
    c.put({9, 1}, blk(100, 8), true, false);  // hot tier over budget: its own least recent goes
    CHECK(!c.contains({9, 0}) && c.contains({9, 1}));
    // A block bigger than its tier's whole budget is not kept; replacing a key keeps one copy.
    c.put({3, 0}, blk(301, 1), false, false);
    CHECK(!c.contains({3, 0}));
    c.put({2, 19}, blk(50, 6), false, false);
    CHECK((*c.get({2, 19}))[0] == 6);
    CHECK(c.stats().bytes[0] <= 300 && c.stats().bytes[1] <= 200);
}

TEST(cache_counts_used_and_wasted_prefetches) {
    BlockCache c(200, 0);
    c.put({1, 0}, blk(100, 1), false, true);
    c.put({1, 1}, blk(100, 1), false, true);
    CHECK(c.get({1, 0}) != nullptr);
    CHECK(c.get({1, 0}) != nullptr);  // only the first hit counts as a used prefetch
    c.put({1, 2}, blk(100, 1), false, false);  // evicts block 1, never read
    CHECK(c.stats().prefetch_used == 1);
    CHECK(c.stats().prefetch_wasted == 1);
    CHECK(c.get({7, 7}) == nullptr);
    CHECK(c.stats().misses == 1 && c.stats().hits == 2);
    c.erase_file(1);
    CHECK(c.blocks() == 0 && c.stats().bytes[0] == 0);
    c.set_budget(0, 0);
    c.put({1, 0}, blk(1, 1), false, false);
    CHECK(c.blocks() == 0);
}

TEST(sequential_detector_state_machine) {
    const uint32_t B = 1u << 17;
    SeqDetector d(2, 8);
    CHECK(d.state() == SeqDetector::State::Idle);
    CHECK(d.on_read(5000, 100, B) == 0);  // first read, not at 0: only a candidate
    CHECK(d.state() == SeqDetector::State::Candidate);
    CHECK(d.on_read(5100, 4096, B) == 2);  // continues where the last ended: stream, base window
    CHECK(d.state() == SeqDetector::State::Streaming);
    CHECK(d.on_read(9196, 4096, B) == 4);  // doubles
    CHECK(d.on_read(13292 + 100, 4096, B) == 8);  // a short forward skip still counts; capped at max
    CHECK(d.on_read(17488, 4096, B) == 8);
    CHECK(d.on_read(17488 + 4096 - 10, 4096, B) == 8);  // overlapping re-read of the tail: keep, do not grow
    CHECK(d.on_read(0, 64, B) == 0);  // backward seek: back to candidate
    CHECK(d.state() == SeqDetector::State::Candidate && d.window() == 0);
    CHECK(d.on_read(64 + 3 * B, 64, B) == 0);  // far forward jump: still not a stream
    CHECK(d.on_read(128 + 3 * B, 64, B) == 2);
    SeqDetector w(4, 16);
    CHECK(w.on_read(0, B, B) == 4);  // a whole-block read from the start of a file streams at once
    CHECK(w.state() == SeqDetector::State::Streaming);
    SeqDetector small(4, 16);
    CHECK(small.on_read(0, 512, B) == 0);  // a header peek does not
}

TEST(pattern_list_follows_the_recorded_order) {
    PatternList p;
    std::string err;
    CHECK(p.load("# comment\na.bin\t0\na.bin\t1\nsub/b.bin\t4\na.bin\t0\nc.bin\t2\r\n\n", &err) == 5);
    std::vector<PatternList::Item> next;
    CHECK(!p.on_demand("zzz", 0, 3, next));
    CHECK(p.on_demand("a.bin", 0, 2, next));
    CHECK(next.size() == 2 && next[0].path == "a.bin" && next[0].block == 1 && next[1].path == "sub/b.bin");
    next.clear();
    CHECK(p.on_demand("sub/b.bin", 4, 8, next));  // cursor moves to 2
    CHECK(p.cursor() == 2 && next.size() == 2 && next[1].path == "c.bin" && next[1].block == 2);
    next.clear();
    CHECK(p.on_demand("a.bin", 0, 1, next));  // listed twice: the occurrence at or after the cursor (index 3)
    CHECK(p.cursor() == 3 && next.size() == 1 && next[0].path == "c.bin");
    next.clear();
    CHECK(p.on_demand("c.bin", 2, 4, next) && next.empty());  // end of the list
    CHECK(p.load("no-tab-here\n", &err) == -1 && err.find("line 1") != std::string::npos);
    CHECK(p.load("a\tx1\n", &err) == -1);
    CHECK(p.load("a\t99999999999\n", &err) == -1);
    CHECK(p.load("", &err) == 0 && p.size() == 0);
}

TEST(pattern_list_scenes_stay_inside_their_segment) {
    PatternList p;
    // Segment 0: s0 (5 pairs); segment 1: one stray stream block; segment 2: s2 (6 pairs). Trailing mark ignored.
    std::string text = "# header\n";
    for (int b = 0; b < 5; ++b) text += "s0.bin\t" + std::to_string(b) + "\n";
    text += "#scene\nbgm.bin\t9\n#scene gap=1200ms\n";
    for (int b = 0; b < 6; ++b) text += "s2.bin\t" + std::to_string(b) + "\n";
    text += "#scene\n";
    CHECK(p.load(text) == 12);
    CHECK(p.scenes() == 3 && p.scene_begin(1) == 5 && p.scene_end(1) == 6 && p.scene_end(2) == 12);
    CHECK(p.scene_of(0) == 0 && p.scene_of(5) == 1 && p.scene_of(11) == 2);
    std::vector<PatternList::Item> plain, next;
    bool sw = false;
    // A cached re-read past the segment's head never switches the scene; the plain lookahead still runs.
    CHECK(p.on_demand_scene("s0.bin", 3, false, 2, 3, 2, 2, plain, next, sw) && !sw && next.empty());
    CHECK(plain.size() == 2 && plain[0].block == 4 && plain[1].path == "bgm.bin");  // plain crosses marks
    CHECK(p.active_scene() == PatternList::kNone);
    plain.clear();
    // A cached read of the head switches; the window stops at the segment's end (pair 5 is the next segment).
    CHECK(p.on_demand_scene("s0.bin", 1, false, 0, 8, 2, 2, plain, next, sw) && sw && p.active_scene() == 0);
    CHECK(next.size() == 3 && next[0].block == 2 && next[2].block == 4 && plain.empty());
    next.clear();
    // Pairs already asked for are not asked for again.
    CHECK(p.on_demand_scene("s0.bin", 2, false, 0, 8, 2, 2, plain, next, sw) && !sw && next.empty());
    // A segment shorter than min_pairs (a stream that started alone) never becomes the scene.
    CHECK(p.on_demand_scene("bgm.bin", 9, true, 0, 8, 2, 2, plain, next, sw) && !sw && next.empty() && p.active_scene() == 0);
    // A miss deep in the next scene switches too; window 2, then the frontier moves with the guest.
    CHECK(p.on_demand_scene("s2.bin", 2, true, 0, 2, 2, 2, plain, next, sw) && sw && p.active_scene() == 2);
    CHECK(next.size() == 2 && next[0].block == 3 && next[1].block == 4);
    next.clear();
    CHECK(p.on_demand_scene("s2.bin", 4, false, 0, 2, 2, 2, plain, next, sw) && next.size() == 1 && next[0].block == 5);
    next.clear();
    CHECK(!p.on_demand_scene("nope", 0, true, 4, 2, 2, 2, plain, next, sw) && plain.empty());
    // The plain lookahead alone ignores the marks (lists from older builds and NGB_IO_SCENE=0 behave as before).
    CHECK(p.on_demand("s0.bin", 4, 2, next) && next.size() == 2 && next[0].path == "bgm.bin");
    // A list without marks has no segments: scene mode is the plain lookahead.
    CHECK(p.load("a\t0\na\t1\n") == 2 && p.scenes() == 0);
    next.clear();
    CHECK(p.on_demand_scene("a", 0, true, 4, 4, 1, 2, plain, next, sw) && next.empty() && !sw && plain.size() == 1);
    // "#scenery" is a comment, not a mark.
    CHECK(p.load("a\t0\n#scenery\na\t1\n") == 2 && p.scenes() == 0);
}

TEST(worker_runs_urgent_first_and_fifo) {
    IoWorker w;
    std::mutex m;
    std::condition_variable cv;
    bool open = false;
    std::vector<int> order;
    // The first task holds the worker until everything else is queued.
    w.post([&](bool) {
        std::unique_lock<std::mutex> g(m);
        cv.wait(g, [&] { return open; });
    }, false);
    auto rec = [&](int v) { return [&, v](bool) { std::lock_guard<std::mutex> g(m); order.push_back(v); }; };
    w.post(rec(10), false);
    w.post(rec(1), true);
    w.post(rec(11), false);
    w.post(rec(2), true);
    {
        std::lock_guard<std::mutex> g(m);
        open = true;
    }
    cv.notify_all();
    w.wait_idle();
    CHECK((order == std::vector<int>{1, 2, 10, 11}));
    CHECK(w.stats().urgent == 2 && w.stats().background == 3);
}

TEST(worker_stops_cleanly_while_a_task_runs) {
    std::atomic<int> started{0}, finished{0}, cancelled{0}, ran_after{0};
    {
        IoWorker w;
        std::atomic<bool> release{false};
        w.post([&](bool c) {
            if (c) { ++cancelled; return; }
            ++started;
            while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));  // a slow read
            ++finished;
        }, true);
        for (int i = 0; i < 5; ++i) w.post([&](bool c) { c ? ++cancelled : ++ran_after; }, i & 1);
        while (!started.load()) std::this_thread::yield();
        std::thread releaser([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            release = true;
        });
        w.stop();  // waits for the running task, then cancels the five queued ones on this thread
        releaser.join();
        CHECK(finished.load() == 1);
        CHECK(cancelled.load() == 5 && ran_after.load() == 0);
        CHECK(!w.post([&](bool) { ++ran_after; }, true));  // after stop: refused, never run
        w.stop();                                           // idempotent
        CHECK(w.stats().cancelled == 5);
    }
    CHECK(ran_after.load() == 0);
    IoWorker idle;  // never started: stop and destruction are free
    idle.stop();
    CHECK(idle.stopped());
}

TEST(worker_hook_runs_on_the_worker_thread) {
    static std::atomic<int> hooked{0};
    io_thread_start_hook = [] { ++hooked; };
    {
        IoWorker w;
        std::atomic<bool> on{false};
        w.post([&](bool) { on = w.on_worker_thread(); }, false);
        w.wait_idle();
        CHECK(on.load());
        CHECK(!w.on_worker_thread());
    }
    io_thread_start_hook = nullptr;
    CHECK(hooked.load() == 1);
}

