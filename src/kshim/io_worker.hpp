// SPDX-License-Identifier: GPL-3.0-or-later
// The I/O worker (ADR 0030 items (h) and (m), docs/architecture/IO_PREFETCH.md): one host thread that runs file work
// off the guest thread: the guest's overlapped reads (urgent: a guest thread may be waiting) and zpack read-ahead
// decodes (background). Urgent tasks always run before background ones; each class is FIFO, so overlapped reads run
// in the order the guest issued them. The thread starts on the first post, so a run that never needs it pays nothing.
//
// Core and priority: on the console the game NRO sets `io_thread_start_hook` to pin the thread to the presenter's
// core (core 2 in the #75 layout) at platform::kIoThreadPriority (0x2D, below audio 0x2B and the presenter 0x2C;
// src/platform/thread_cores.hpp). On the host harness it is left to the OS.
//
// stop() is idempotent and safe while a task runs: the running task finishes, the thread is joined, then every task
// still queued is called once with cancelled = true on the stopping thread (so an owner can fail a guest request
// instead of leaving it pending). A post after stop() runs nothing and returns false. Header-only (see io_prefetch.hpp).
#pragma once
#include "../platform/prof_hooks.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace ngb::kshim {

// Set by the platform before the kernel starts (console: core pinning and priority). Called on the worker thread.
inline void (*io_thread_start_hook)() = nullptr;

class IoWorker {
public:
    using Task = std::function<void(bool cancelled)>;
    struct Stats {
        uint64_t urgent = 0, background = 0, cancelled = 0;
        uint64_t busy_ns = 0;  // host time spent running tasks
    };

    IoWorker() = default;
    ~IoWorker() { stop(); }
    IoWorker(const IoWorker&) = delete;
    IoWorker& operator=(const IoWorker&) = delete;

    bool post(Task t, bool urgent) {
        std::lock_guard<std::mutex> g(mu_);
        if (stopped_) return false;
        (urgent ? urgent_ : background_).push_back(std::move(t));
        if (!thread_.joinable()) thread_ = std::thread([this] { run(); });
        cv_.notify_one();
        return true;
    }

    void stop() {
        std::deque<Task> left;
        {
            std::lock_guard<std::mutex> g(mu_);
            if (stopped_ && !thread_.joinable()) return;
            stopped_ = true;
            cv_.notify_all();
        }
        if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
        {
            std::lock_guard<std::mutex> g(mu_);
            left.swap(urgent_);
            for (auto& t : background_) left.push_back(std::move(t));
            background_.clear();
            st_.cancelled += left.size();
            idle_cv_.notify_all();
        }
        for (auto& t : left) t(true);
    }

    // Blocks until both queues are empty and no task runs (tests, shutdown ordering).
    void wait_idle() {
        std::unique_lock<std::mutex> g(mu_);
        idle_cv_.wait(g, [this] { return (urgent_.empty() && background_.empty() && !busy_) || stopped_; });
    }
    // Lock-free and race-free from any thread: the id is published by the worker itself (not read from thread_,
    // which post() assigns while the new thread may already run).
    bool on_worker_thread() const { return std::this_thread::get_id() == worker_id_.load(std::memory_order_acquire); }
    bool stopped() const {
        std::lock_guard<std::mutex> g(mu_);
        return stopped_;
    }
    size_t queued() const {
        std::lock_guard<std::mutex> g(mu_);
        return urgent_.size() + background_.size();
    }
    Stats stats() const {
        std::lock_guard<std::mutex> g(mu_);
        return st_;
    }

private:
    void run() {
        worker_id_.store(std::this_thread::get_id(), std::memory_order_release);
        if (io_thread_start_hook) io_thread_start_hook();
        ngb::prof::mark_thread_not_guest();   // its reads and decodes are not the guest thread's profiler zones
        std::unique_lock<std::mutex> g(mu_);
        for (;;) {
            cv_.wait(g, [this] { return stopped_ || !urgent_.empty() || !background_.empty(); });
            if (stopped_) break;
            const bool urgent = !urgent_.empty();
            std::deque<Task>& q = urgent ? urgent_ : background_;
            Task t = std::move(q.front());
            q.pop_front();
            busy_ = true;
            g.unlock();
            const auto t0 = std::chrono::steady_clock::now();
            ngb::prof::AuxScope aux(urgent ? ngb::prof::kAuxIoWorker : ngb::prof::kAuxPrefetch);
            t(false);
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0);
            g.lock();
            busy_ = false;
            ++(urgent ? st_.urgent : st_.background);
            st_.busy_ns += static_cast<uint64_t>(ns.count());
            if (urgent_.empty() && background_.empty()) idle_cv_.notify_all();
        }
    }

    mutable std::mutex mu_;
    std::condition_variable cv_, idle_cv_;
    std::deque<Task> urgent_, background_;
    std::thread thread_;
    std::atomic<std::thread::id> worker_id_{};
    bool stopped_ = false, busy_ = false;
    Stats st_;
};

}  // namespace ngb::kshim
