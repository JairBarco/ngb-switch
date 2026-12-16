// SPDX-License-Identifier: GPL-3.0-or-later
// Deterministic single-threaded ISched for host tests and tools: a settable simulated clock, a "current thread" the
// test picks, waits that poll the shim once (and run an optional hook when they would block), and recorded
// timers/DPCs. It is NOT the scheduler (src/sched/ owns that); it only exercises the shim's side of the contract.
#pragma once
#include <functional>
#include <map>
#include <set>
#include <vector>

#include "sched_iface.h"

namespace ngb::kshim {

class SchedStub final : public ISched {
public:
    uint64_t now = 0;                // interrupt time, 100 ns
    uint32_t tid = 1;                // current thread id
    uint32_t thread_object = 0;      // KeGetCurrentThread result
    std::vector<ThreadStart> created;
    std::vector<uint32_t> abandoned; // threads torn down by abandon_thread
    std::vector<uint32_t> exits;     // statuses passed to exit_thread
    std::map<uint32_t, int32_t> priorities;
    std::map<uint32_t, uint32_t> suspend_counts;
    uint32_t yields = 0, deadlocks = 0;
    std::vector<uint32_t> signalled_keys;
    std::map<uint32_t, int64_t> timers;   // timer -> due
    std::set<uint32_t> dpcs;
    std::vector<uint32_t> interrupt_changes;  // levels passed to interrupt_changed, in order
    // Called when a wait cannot be satisfied and has no timeout; may change state (e.g. switch tid and release).
    std::function<void()> on_block;

    uint64_t interrupt_time() const override { return now; }
    uint32_t current_thread() const override { return tid; }
    uint32_t current_thread_object() const override { return thread_object; }
    NTSTATUS_ create_thread(const ThreadStart& s, uint32_t& id) override;
    void exit_thread(NTSTATUS_ status) override { exits.push_back(status); }
    NTSTATUS_ suspend_thread(uint32_t t, uint32_t& prev) override;
    NTSTATUS_ resume_thread(uint32_t t, uint32_t& prev) override;
    void abandon_thread(uint32_t t) override { abandoned.push_back(t); suspend_counts.erase(t); }
    int32_t set_priority(uint32_t t, int32_t p) override;
    int32_t priority(uint32_t t) const override;
    void yield() override { ++yields; }
    NTSTATUS_ delay(int64_t interval, bool alertable) override;
    void stall_us(uint32_t us) override { now += uint64_t(us) * 10; }
    NTSTATUS_ wait(IWaitTarget& target, const uint32_t* keys, uint32_t count, bool wait_all, bool alertable,
                   const int64_t* timeout) override;
    void signalled(uint32_t key) override { signalled_keys.push_back(key); }
    bool set_timer(uint32_t timer, int64_t due, int32_t period_ms, uint32_t dpc) override;
    bool cancel_timer(uint32_t timer) override { return timers.erase(timer) != 0; }
    bool queue_dpc(uint32_t dpc, uint32_t, uint32_t) override { return dpcs.insert(dpc).second; }
    bool remove_dpc(uint32_t dpc) override { return dpcs.erase(dpc) != 0; }
    void interrupt_changed(uint32_t level) override { interrupt_changes.push_back(level); }
    uint8_t cur_irql = 0;            // KeGetCurrentIrql (no masking: the stub delivers nothing)
    uint8_t irql() const override { return cur_irql; }
    void set_irql(uint8_t v) override { cur_irql = v; }

    // Deferred work and user APCs (off unless a test turns `defer_supported` on). Nothing runs by itself: run_deferred()
    // advances `now` to each due time in order and calls the callbacks; run_apcs() delivers the queued APCs of `tid`.
    bool defer_supported = false, apc_supported = false;
    struct Deferred {
        uint64_t due;
        uint64_t seq;
        void (*fn)(void*);
        void* ctx;
    };
    std::vector<Deferred> deferred;
    struct UserApc {
        uint32_t tid;
        void (*fn)(void*);
        void* ctx;
    };
    std::vector<UserApc> apcs;
    bool supports_defer() const override { return defer_supported; }
    bool defer(int64_t delay_100ns, void (*fn)(void*), void* ctx) override {
        if (!defer_supported) return false;
        deferred.push_back(Deferred{now + uint64_t(delay_100ns < 0 ? 0 : delay_100ns), defer_seq_++, fn, ctx});
        return true;
    }
    bool queue_user_apc(uint32_t t, void (*fn)(void*), void* ctx) override {
        if (!apc_supported) return false;
        apcs.push_back(UserApc{t, fn, ctx});
        return true;
    }
    // Runs every deferred callback (including ones queued by the callbacks), earliest due first, FIFO among equals.
    size_t run_deferred() {
        size_t n = 0;
        while (run_next_deferred()) ++n;
        return n;
    }
    // Runs the earliest deferred callback only; false when none is queued.
    bool run_next_deferred() {
        if (!deferred.empty()) {
            size_t best = 0;
            for (size_t i = 1; i < deferred.size(); ++i)
                if (deferred[i].due < deferred[best].due ||
                    (deferred[i].due == deferred[best].due && deferred[i].seq < deferred[best].seq))
                    best = i;
            const Deferred d = deferred[best];
            deferred.erase(deferred.begin() + static_cast<long>(best));
            if (d.due > now) now = d.due;
            d.fn(d.ctx);
            return true;
        }
        return false;
    }
    size_t run_apcs(uint32_t t) {
        size_t n = 0;
        for (size_t i = 0; i < apcs.size();) {
            if (apcs[i].tid != t) { ++i; continue; }
            const UserApc a = apcs[i];
            apcs.erase(apcs.begin() + static_cast<long>(i));
            a.fn(a.ctx);
            ++n;
        }
        return n;
    }

private:
    NTSTATUS_ poll(IWaitTarget& t, const uint32_t* keys, uint32_t count, bool wait_all, bool& done);
    uint32_t next_tid_ = 0x100;
    uint64_t defer_seq_ = 0;
};

}  // namespace ngb::kshim
